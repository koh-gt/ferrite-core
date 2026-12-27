// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_RPC_OPRETURN_H
#define BITCOIN_RPC_OPRETURN_H

#include <opreturn/cursor.h>
#include <sync.h>
#include <uint256.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class CChain;
class CRPCTable;
class UniValue;

extern RecursiveMutex cs_main;

namespace interfaces {
class OpReturnRecord;
} // namespace interfaces

namespace opreturn {
enum class State : uint8_t;
struct MempoolEntry;
struct MempoolOutput;
struct OutputFilter;
struct RowView;
struct TxBrief;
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

//! The most rows an answer holds (the largest `count`), and the default `count`. The exception is the answer of
//! getmempoolopreturns to `since` 0, which holds the whole list (MempoolAnswer).
static constexpr int MAX_COUNT{1000};
static constexpr int DEFAULT_COUNT{100};
//! The most gap ranges an answer lists. getopreturninfo lists the newest ones and says when there are more.
static constexpr size_t MAX_ANSWER_GAPS{100};
//! The highest block height an argument may name: the largest height the index's keys can hold.
static constexpr int64_t MAX_HEIGHT_ARG{2147483647};
//! The default verbosity, and the highest.
static constexpr int DEFAULT_VERBOSITY{1};
static constexpr int MAX_VERBOSITY{2};
//! The longest paying script that `paid_by` gives. Each output of a transaction repeats it, so this limit keeps the
//! answers about a block in proportion to the block. The scripts of ordinary coins are far shorter; of a longer one
//! `paid_by` gives the size.
static constexpr size_t MAX_PAID_BY_SCRIPT{520};
//! The most bytes of scripts an answer holds, counted before hex: each row's paying script (`paid_by.script`), from
//! verbosity 1 on its whole output script, which is read and held to find the data, and at verbosity 2 its data once
//! more (`data` and `script` are both written). An answer always holds at least one row, so its first row can be
//! larger. The exception is the answer of getmempoolopreturns to `since` 0, which holds the whole list (MempoolAnswer).
static constexpr size_t MAX_ANSWER_BYTES{1048576};
//! The longest a call waits for the index in all: for the index to reach the node's best block before it reads, and
//! once more when the chain changed while it read. A client sees in `tip` and `waiting` how far an answer goes.
static constexpr std::chrono::milliseconds WAIT_BUDGET{2000};
//! A call reads rows in ranges of at most this many, so that it never holds more than one range of rows it may not
//! return: beyond what it returns, a page reads the rest of the range it ends in, and for a range that begins inside
//! a transaction that transaction's first row (which holds the transaction's facts). The index reads newest first in
//! ranges of the same size.
static constexpr size_t READ_RANGE_ROWS{64};
//! The most inputs whose spent coins gettxopreturns lists (`prevouts`).
static constexpr size_t MAX_PREVOUTS{1000};
//! The most calls that may run at once for something slow (searches, and gettxopreturns while it waits for the
//! mempool): so that they never hold more than two of the rpc server's threads. Another call fails at once with
//! Failure::SLOW_CALLS.
static constexpr int MAX_SLOW_CALLS{2};
//! The longest gettxopreturns waits for the mempool's answer, after its waits for the index.
static constexpr std::chrono::milliseconds MEMPOOL_WAIT{2000};
//! The most removals an answer of getmempoolopreturns holds; it ends there, with `more` true. The list remembers
//! MEMPOOL_REMOVALS_KEPT of them, so a client that is far behind needs a few calls, each of a bounded size.
static constexpr size_t MAX_ANSWER_REMOVALS{1000};
//! The highest `since` getmempoolopreturns takes: 2^53 - 1, the largest whole number a JSON number keeps exactly in
//! every client (many parse numbers as IEEE 754 doubles), so that any client can pass back the `next` it was given.
//! The list's sequence numbers stay far below it: it counts at most a few changes per transaction the mempool takes.
static constexpr int64_t MAX_SINCE{9007199254740991};
//! The default `maxscan` of searchopreturns, and the largest: the outputs a build of its answer may examine.
static constexpr int DEFAULT_MAXSCAN{100000};
static constexpr int MAX_MAXSCAN{1000000};
//! The longest searchopreturns searches, both builds of its answer together (AnswerFromOneChain), besides its waits
//! for the index: so that a search holds a slot of the slow calls for a few seconds at most.
static constexpr std::chrono::milliseconds SEARCH_BUDGET{2000};
//! How often a search calls the node's interruption point, in outputs examined, so that it ends when the node shuts
//! down: as often as dumptxoutset calls it in its walk over the coins.
static constexpr size_t INTERRUPTION_INTERVAL{5000};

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
    CURSOR,        //!< -8: `cursor` is not "", null, a cursor (opreturn/cursor.h) or a block hash
    ORDER_CURSOR,  //!< -8: the cursor was made for the other order
    CURSOR_BLOCK,  //!< -5: the cursor's block is not on the active chain (RPC_INVALID_ADDRESS_OR_KEY, as
                   //!< getblockfilter uses for a block that is not)
    CHAIN_CHANGED, //!< -1: the chain changed while the call read, twice
    UNREADABLE,    //!< -20: a read of the index's files failed (RPC_DATABASE_ERROR)
    BLOCK_HASH,       //!< -8: `blockhash` is not a string of 64 hex digits
    BLOCK_NOT_FOUND,  //!< -5: the node does not know the block
    BLOCK_NOT_ACTIVE, //!< -5: the block is not on the active chain
    TXID,             //!< -8: `txid` is not a string of 64 hex digits
    TX_NOT_FOUND,     //!< -5: neither the index nor the mempool holds the transaction, and the index had read every
                      //!< block of the active chain
    TX_NOT_FOUND_YET, //!< -5: the same, but the index had not read every block yet
    SLOW_CALLS,       //!< -1: MAX_SLOW_CALLS slow calls are running
    MEMPOOL_TIMEOUT,  //!< -1: the mempool did not answer within MEMPOOL_WAIT
    TX_DAMAGED,       //!< -32603: a transaction rebuilt from the index does not hash to its txid (RPC_INTERNAL_ERROR,
                      //!< as getblockfilter uses for a damaged index)
    SINCE,            //!< -8: `since` is not a whole number from 0 to MAX_SINCE
    MEMPOOL_OFF,      //!< -1: the list of unconfirmed outputs is not kept (switched off, not started yet, or stopped)
    MAXSCAN,          //!< -8: `maxscan` is not a whole number from 1 to MAX_MAXSCAN
    FILTER,           //!< -8: `filter` is not an object with at least one key
    FILTER_KEY,       //!< -8: `filter` has a key that is not one of its keys, or a key twice
    FILTER_BYTES,     //!< -8: `contains` or `prefix` is not 1 to MAX_NEEDLE_SIZE bytes in hex, or `text` is not a
                      //!< string of 1 to MAX_NEEDLE_SIZE bytes
    FILTER_SIZES,     //!< -8: `min_data_size` or `max_data_size` is not a whole number from 0 to MAX_DATA_SIZE_ARG,
                      //!< or the first is above the second
    FILTER_FLAGS,     //!< -8: `flags` or `not_flags` is not an array of flag names
    PAID_BY,          //!< -5: `paid_by` is neither an address of this chain nor a script in hex (as the tree's calls
                      //!< answer an address that is not valid)
    PAID_BY_MWEB,     //!< -5: `paid_by` is an MWEB address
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
//! `since`: 0 to MAX_SINCE; 0 when null.
uint64_t ParseSince(const UniValue& value);
//! `maxscan`: 1 to MAX_MAXSCAN; DEFAULT_MAXSCAN when null.
int ParseMaxScan(const UniValue& value);
/**
 * `filter`: an object with at least one key, each a key of the filter and given once; then each value, in the order
 * of the keys in the help: `contains` and `prefix` 1 to MAX_NEEDLE_SIZE bytes in hex, `text` a string of 1 to
 * MAX_NEEDLE_SIZE bytes, `paid_by` as ParsePayer reads it, `min_data_size` and `max_data_size` whole numbers from 0
 * to MAX_DATA_SIZE_ARG and the first not above the second, `flags` and `not_flags` arrays of flag names. A key given
 * the value null is refused as any other wrong value of that key. Required: null throws Failure::FILTER.
 */
OutputFilter ParseFilter(const UniValue& value);

//! The heights a call is asked to deal with: `from_height` and, when given, `to_height`.
struct HeightBounds {
    int32_t from{0};
    bool to_given{false};
    int32_t to{0}; //!< when to_given
};
//! `from_height` (0 when null) and `to_height` (not given when null): each 0 to MAX_HEIGHT_ARG, and from not above to.
HeightBounds ParseHeights(const UniValue& from, const UniValue& to);

//! A hash argument (`blockhash`, `txid`): a string of exactly 64 hex digits, in either case, as rpc calls print hashes.
//! Required: anything else, null included, throws `failure`.
uint256 ParseHash(const UniValue& value, Failure failure);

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

//! `cursor` as a call takes it: none, a cursor, or the hash of a block whose whole block is done.
struct CursorArg {
    enum class Kind : uint8_t { NONE, CURSOR, BLOCK_HASH };
    Kind kind{Kind::NONE};
    Cursor cursor;     //!< for CURSOR
    uint256 block_hash; //!< for BLOCK_HASH
};
//! `cursor`: null or "" for none, CURSOR_HEX_SIZE hex digits of a valid cursor, or BLOCK_HASH_HEX_SIZE hex digits.
//! Throws Failure::CURSOR for anything else, and Failure::ORDER_CURSOR when a cursor's order is not `desc`'s.
CursorArg ParseCursor(const UniValue& value, bool desc);

/**
 * The parts of a row as answers write it, for listopreturns and the calls after it. Each writes a script or data
 * only as hex, and nothing else of the index's bytes. RowToUniv takes the row, the hash of its block, and, at
 * verbosity 1 and 2, its whole script (the row holds only its head): it writes `data` at verbosity 1 and 2 and
 * `script` at 2.
 */
UniValue FlagsToUniv(uint16_t flags);
UniValue PaidByToUniv(const TxBrief& tx);
UniValue RowToUniv(const RowView& row, const uint256& block_hash, int verbosity, const std::vector<unsigned char>& script);
/**
 * An output of an unconfirmed transaction as getmempoolopreturns writes it: the facts of the output and of its
 * transaction as the list of unconfirmed outputs keeps them, and, at verbosity 1 and 2, the data taken from the kept
 * script head (the whole script when it is no longer), at verbosity 2 that head too. Writes a script or data only
 * as hex, and nothing else of the list's bytes.
 */
UniValue MempoolRowToUniv(const MempoolEntry& entry, const MempoolOutput& output, int verbosity);

/**
 * What a call does in one build of its answer under the one-chain rule (AnswerFromOneChain). A build calls Start,
 * then Read and LookUp unless Start answered without reading, then Answer. A dropped build is begun again at Start,
 * which forgets what the dropped one found.
 */
class OneChainSteps
{
public:
    virtual ~OneChainSteps() = default;
    //! In the first hold of cs_main, before the first tip check: checks what the call names (a cursor, a block)
    //! against the active chain, with constant-time lookups. False when the call answers without reading the index:
    //! then no tip check is made, as the answer holds nothing of the index, and Answer follows at once.
    virtual bool Start(const CChain& chain, const Visibility& v) EXCLUSIVE_LOCKS_REQUIRED(cs_main) = 0;
    //! With no node lock: reads the index with the snapshot `v` only. False when a read of the index failed.
    virtual bool Read(const std::shared_ptr<const Visibility>& v) = 0;
    //! In the second hold of cs_main, after the second tip check: takes from the active chain the hashes of the blocks
    //! the answer names, one lookup per block. False when the chain lacks one of them, which drops the build.
    virtual bool LookUp(const CChain& chain, const Visibility& v) EXCLUSIVE_LOCKS_REQUIRED(cs_main) = 0;
    //! With no node lock: the answer, from what this build found.
    virtual UniValue Answer(const Visibility& v) = 0;
};

/**
 * The one-chain rule, which every call that answers with rows of the index follows: an answer is true of the active
 * chain at one instant, whatever the node and the index do while the call reads. One build of an answer:
 *  1. it takes one snapshot of the index, for every read of the build;
 *  2. in the first hold of cs_main, `steps.Start` checks what the call names against the active chain, and the first
 *     tip check finds the snapshot's tip block on the active chain at its height, so that what the call names and
 *     what it reads are of one chain (no check when Start answers without reading);
 *  3. with no node lock, `steps.Read` reads the index with the snapshot;
 *  4. the index's removal counter must not have moved: no row the snapshot shows was erased while it was read (a
 *     removal can make a read fail, or find nothing where the snapshot shows a row);
 *  5. in the second hold of cs_main, the second tip check (the same as the first) makes every row and every "no rows
 *     here" of the answer true of the active chain at that instant, and `steps.LookUp` takes the hashes of the blocks
 *     the answer names in that same hold;
 *  6. with no node lock, `steps.Answer`.
 * A failed check, or a LookUp that misses a block, drops the build. A call first waits for the index to reach the
 * node's best block, since a client woken by a new block may ask before the index has written it; after a dropped
 * build it waits once more, checks that the index can still be read, and builds once more. A second dropped build
 * fails with Failure::CHAIN_CHANGED; a read that failed with no removal to explain it, with Failure::UNREADABLE.
 *
 * Cost: at most two builds, each with two holds of cs_main that hold a constant-time tip check and what Start and
 * LookUp do; all waits for the index end by `deadline`. Throws the call's errors (Failure).
 */
UniValue AnswerFromOneChain(interfaces::OpReturnRecord& record, OneChainSteps& steps,
                            std::chrono::steady_clock::time_point deadline);

/**
 * The answer of listopreturns with `params` (the call's arguments, in order) for `record`, waiting at most
 * `wait_budget` for the index in all, by the one-chain rule (AnswerFromOneChain). Throws the call's errors (Failure).
 *
 * Cost, whatever the index holds: at most MAX_COUNT rows and MAX_ANSWER_BYTES of scripts (plus one row),
 * read in ranges of at most READ_RANGE_ROWS rows (see there for what else is read), and the scripts of the rows
 * returned only; at most MAX_ANSWER_GAPS gaps; waits of at most `wait_budget` in all; cs_main in two holds (four when
 * the answer is built again), each for constant-time lookups in the block index (one per block of the rows, at most
 * MAX_COUNT), never while the index is read.
 */
UniValue ListAnswer(interfaces::OpReturnRecord& record, const UniValue& params,
                    std::chrono::milliseconds wait_budget = WAIT_BUDGET);

/**
 * The answer of getblockopreturns with `params` (the call's arguments, in order) for `record`, waiting at most
 * `wait_budget` for the index in all, by the one-chain rule (AnswerFromOneChain); its second hold of cs_main also
 * finds the block asked for still on the active chain. Throws the call's errors (Failure).
 *
 * Cost, whatever the block holds: the rows of one height, read as listopreturns reads them (at most MAX_COUNT rows
 * and MAX_ANSWER_BYTES of scripts, plus one row); one read of the block's entry, whose proof holds at most a hash of
 * 32 bytes and two bits for each transaction of the block, besides the block's header; waits of at most
 * `wait_budget` in all; cs_main in two holds (four when the answer is built again), each for a few constant-time
 * lookups in the block index, never while the index is read.
 */
UniValue BlockAnswer(interfaces::OpReturnRecord& record, const UniValue& params,
                     std::chrono::milliseconds wait_budget = WAIT_BUDGET);

/**
 * The answer of gettxopreturns with `params` (the call's arguments, in order) for `record`: from the index, by the
 * one-chain rule (AnswerFromOneChain), waiting at most `wait_budget` for it; or, when the index does not hold the
 * transaction and the list of unconfirmed outputs is kept, from the mempool, in one of the MAX_SLOW_CALLS slots,
 * waiting at most `mempool_wait` for the answer and withdrawing the request when the wait runs out. Throws the call's
 * errors (Failure).
 *
 * Cost, whatever the transaction holds: one lookup of its txid; the whole transaction is read, which consensus
 * bounds to 1,000,000 bytes without witnesses, with every script of its outputs and one entry per input and output;
 * of the scripts of the coins its inputs spend, those longer than SPENT_SCRIPT_INLINE_SIZE are read in input order
 * while they come to at most MAX_ANSWER_BYTES (at verbosity 2) or MAX_SCRIPT_SIZE (below). The answer holds at most
 * MAX_COUNT rows and MAX_ANSWER_BYTES of their scripts (plus one row), the transaction in hex, and the coins of at most
 * MAX_PREVOUTS inputs. Waits of at most `wait_budget` and then `mempool_wait`; cs_main in two holds (four when the
 * answer is built again), each for a few constant-time lookups, never while the index is read, and one more hold for a
 * constant-time check when the transaction is found nowhere.
 */
UniValue TxAnswer(interfaces::OpReturnRecord& record, const UniValue& params,
                  std::chrono::milliseconds wait_budget = WAIT_BUDGET,
                  std::chrono::milliseconds mempool_wait = MEMPOOL_WAIT);

//! The slow calls running now, of at most MAX_SLOW_CALLS.
int SlowCallsRunning();

//! The clock of a search's time limit: steady_clock's, or a test's.
using SearchClock = std::function<std::chrono::steady_clock::time_point()>;

/**
 * The answer of searchopreturns with `params` (the call's arguments, in order) for `record`: a page of listopreturns
 * that holds only the outputs the filter matches (opreturn/filter.h), by the one-chain rule (AnswerFromOneChain), in
 * one of the MAX_SLOW_CALLS slots from its argument checks to its answer. A build examines the outputs in the page's
 * order until `count` of them match, `maxscan` are examined, `search_budget` is spent by both builds together (as
 * `now` measures it; each build examines at least one output), or the page ends where a page of listopreturns ends;
 * `next` then names the last output examined, matching or not: an answer with `more` has examined an output or passed
 * a gap, so its `next` is past the cursor given, and a client that calls again with it always gets further.
 * `interruption_point` is called every INTERRUPTION_INTERVAL outputs examined, and what it throws ends the call.
 * Throws the call's errors (Failure).
 *
 * Cost, whatever the index holds: waits of at most `wait_budget` for the index; then, in each of at most two builds,
 * at most `maxscan` rows, read in ranges of at most READ_RANGE_ROWS with their script heads only when the filter
 * tests the data, and for each row at most one read of the first SEARCHED_SCRIPT_BYTES of its script and a test
 * linear in the bytes it reads (opreturn/filter.h); for the rows returned, what listopreturns reads (at most `count`
 * rows and MAX_ANSWER_BYTES of scripts, plus one row); at most MAX_ANSWER_GAPS gaps; cs_main as listopreturns takes
 * it, never while the index is read.
 */
UniValue SearchAnswer(interfaces::OpReturnRecord& record, const UniValue& params,
                      const std::function<void()>& interruption_point,
                      std::chrono::milliseconds wait_budget = WAIT_BUDGET,
                      std::chrono::milliseconds search_budget = SEARCH_BUDGET,
                      const SearchClock& now = std::chrono::steady_clock::now);

/**
 * The answer of getopreturninfo for `record`: a copy of its status, of its newest MAX_ANSWER_GAPS gaps and of the
 * counters of its list of unconfirmed outputs. Cheap members only: it reads no file, takes no node lock and waits
 * for nothing (a few tries for a status and a snapshot of the same generation). Its own answer stays under 100 KB.
 */
UniValue InfoAnswer(interfaces::OpReturnRecord& record);

/**
 * The answer of getmempoolopreturns with `params` (the call's arguments, in order) for `record`: the changes of its
 * list of unconfirmed outputs after `since`, from one snapshot of the list (getMempoolSnapshot). For `since` 0 it is
 * the whole list, every entry in sequence order and no removal, whatever `count` says: a read from 0 is never cut, so
 * that a client that starts again after `resync` is up to date after one answer. After a `since` above 0 the entries
 * and the removals with a higher sequence number are taken in sequence order, an entry with all its outputs, until
 * the next entry would take the answer above `count` outputs or MAX_ANSWER_BYTES of scripts, or MAX_ANSWER_REMOVALS
 * removals are taken; the first entry is taken whatever its size. A `since` older than the removals the snapshot
 * remembers, or newer than its last change, cannot be brought up to date: the answer then says `resync` and holds no
 * change. Throws the call's errors (Failure): Failure::MEMPOOL_OFF while the list is not kept, whatever the state of
 * the index.
 *
 * Cost, whatever the list holds: the cheap members only (no node lock, no file, no wait; the snapshot is a shared
 * copy); the entries changed after `since` sorted by sequence, at most MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW +
 * MEMPOOL_MAX_OWN pointers; one search among at most MEMPOOL_REMOVALS_KEPT removals. The answer to `since` 0 holds the
 * whole list: at most MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS outputs and MEMPOOL_MAX_BYTES +
 * MEMPOOL_MAX_NEW_BYTES of kept scripts, and with each row its transaction's paying script of at most
 * MAX_PAID_BY_SCRIPT bytes. Any other answer holds at most `count` outputs, or the outputs of its first entry when
 * they are more, at most MAX_ANSWER_BYTES of scripts or the first entry's, and at most MAX_ANSWER_REMOVALS removals.
 */
UniValue MempoolAnswer(interfaces::OpReturnRecord& record, const UniValue& params);

} // namespace rpc
} // namespace opreturn

#endif // BITCOIN_RPC_OPRETURN_H
