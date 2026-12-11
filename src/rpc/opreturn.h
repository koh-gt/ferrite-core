// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_RPC_OPRETURN_H
#define BITCOIN_RPC_OPRETURN_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

class CRPCTable;
class UniValue;

namespace interfaces {
class OpReturnRecord;
} // namespace interfaces

namespace opreturn {
enum class State : uint8_t;
struct Visibility;
} // namespace opreturn

/**
 * The rpc calls that read the OP_RETURN index (src/opreturn/, read through src/interfaces/opreturn.h), and what they
 * share: their registration, the checks of their arguments, the one table of their error messages, and the
 * functions that turn what the index holds into JSON.
 *
 * Who calls what. The index's chain client (src/opreturn/node.cpp) registers the calls from registerRpcs(), so they
 * exist exactly while the node keeps the index. Each call takes the index with opreturn::GetRecord() and reads it
 * through interfaces::OpReturnRecord only: the calls change nothing (no switch of the index is called here), read no
 * wallet, take no path or command from an argument, and never stop the node.
 *
 * Threads and locks. A call runs on an rpc worker thread (or the GUI console's). It takes no lock of its own. The
 * index's cheap members take its own mutex for a copy; its reads take no node lock and may wait for the disk; cs_main
 * is taken only for a few constant-time lookups in the block index, never around a read of the index.
 *
 * What may leave the node. Bytes that anyone can write into an output (scripts, data) leave only as hex, and only
 * through the few functions of opreturn.cpp that turn a row into JSON; every answer and every error is 7-bit ASCII.
 * Errors are constants of the table below: no answer or error repeats what the caller sent, so that a service that
 * passes a visitor's input to the node and shows the node's error shows nothing the visitor wrote.
 */
void RegisterOpReturnRPCCommands(CRPCTable& table);

namespace opreturn {
namespace rpc {

//! The most rows an answer holds (the largest `count`), and the default `count`.
static constexpr int MAX_COUNT{1000};
static constexpr int DEFAULT_COUNT{100};
//! The most gap ranges an answer lists. getopreturninfo lists the newest ones and says when there are more.
static constexpr size_t MAX_ANSWER_GAPS{100};
//! The highest block height an argument may name: the largest height the index's keys can hold.
static constexpr int64_t MAX_HEIGHT_ARG{2147483647};
//! The default verbosity, and the highest.
static constexpr int DEFAULT_VERBOSITY{1};
static constexpr int MAX_VERBOSITY{2};

/**
 * Every error the calls make besides the server's own (a wrong number of arguments, the warm-up, an unknown
 * method), each with one code and one constant message (Describe). Codes follow the tree: -8 for an argument
 * (RPC_INVALID_PARAMETER), -1 for an index that cannot answer now (RPC_MISC_ERROR, as getblockfilter uses for an
 * index that is not ready).
 */
enum class Failure : uint8_t {
    ORDER,     //!< -8: `order` is not "asc" or "desc"
    COUNT,     //!< -8: `count` is not a whole number from 1 to MAX_COUNT
    HEIGHTS,   //!< -8: `from_height` or `to_height` is not a whole number from 0 to MAX_HEIGHT_ARG, or from is above to
    VERBOSITY, //!< -8: `verbosity` is not 0, 1 or 2
    OFF,       //!< -1: the index is switched off or stopped (only ferrite-qt-fext can switch it off while it runs)
    STARTING,  //!< -1: the index is being switched on
    FAILED,    //!< -1: the index has failed; getopreturninfo says why
};

//! The code and the message of a failure: constants, which never hold anything a caller sent.
struct FailureText {
    int code;
    std::string message;
};
const FailureText& Describe(Failure failure);

//! Throws the failure as the rpc server's error object (JSONRPCError).
[[noreturn]] void Throw(Failure failure);

// The checks of the arguments the calls share. Each throws one Failure for anything it does not accept, whatever
// the type or content of the value, and never copies the value into an error. A null value is an argument not
// given (a call with named arguments passes null for those it skips) and gets the default. Numbers are read from
// the text of the JSON number, so that a value out of range gets the argument's message, and a fraction or an
// exponent is refused.

//! `order`: true for "desc", false for "asc". Required: null throws Failure::ORDER.
bool ParseOrder(const UniValue& value);
//! `count`: 1 to MAX_COUNT; DEFAULT_COUNT when null.
int ParseCount(const UniValue& value);
//! `verbosity`: 0, 1 or 2; DEFAULT_VERBOSITY when null.
int ParseVerbosity(const UniValue& value);

//! The heights a call is asked to deal with: `from_height` and, when given, `to_height`.
struct HeightBounds {
    int32_t from{0};
    bool to_given{false};
    int32_t to{0}; //!< when to_given
};
//! `from_height` (0 when null) and `to_height` (not given when null): each 0 to MAX_HEIGHT_ARG, and from not above to.
HeightBounds ParseHeights(const UniValue& from, const UniValue& to);

/**
 * The check every call that reads confirmed rows makes first: throws Failure::OFF, STARTING or FAILED unless the
 * index is in a state in which it answers (running, reading older blocks, or paused for lack of disk space, when it
 * answers from what it wrote).
 */
void CheckReadable(State state);

//! Why the outputs of a stretch of heights are not in an answer: the index's gap reasons, and the heights below its
//! floor, which it removed to stay under its size limit.
enum class GapKind : uint8_t { PENDING, PRUNED, UNREADABLE, SKIPPED, TRIMMED };
//! A stretch of heights, both ends included, that an answer reports as not in the index.
struct AnswerGap {
    int32_t lo{0};
    int32_t hi{0};
    GapKind kind{GapKind::PENDING};
};
//! The name of a gap's reason in answers and help texts.
const char* GapKindName(GapKind kind);
//! The gaps as answers list them: an array of {"from", "to", "reason"}.
UniValue GapsToUniv(const std::vector<AnswerGap>& gaps);
/**
 * Every height from 0 up to the snapshot's tip that the snapshot does not show, in height order: the stretch below
 * its floor (TRIMMED), then its gaps with their reasons. Empty while it has no tip. At most MAX_GAP_RANGES + 1
 * ranges; one pass over the snapshot's gaps.
 */
std::vector<AnswerGap> SnapshotGaps(const Visibility& visibility);

/**
 * The answer of getopreturninfo for `record`: a copy of its status, of its newest MAX_ANSWER_GAPS gaps and of the
 * counters of its list of unconfirmed outputs. Cheap members only: it reads no file, takes no node lock and waits
 * for nothing (a few tries for a status and a snapshot of the same generation). Its own answer stays under 100 KB.
 */
UniValue InfoAnswer(interfaces::OpReturnRecord& record);

} // namespace rpc
} // namespace opreturn

#endif // BITCOIN_RPC_OPRETURN_H
