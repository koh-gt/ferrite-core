// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The OP_RETURN index's rpc calls. What the file is for, and its thread, lock and safety rules: rpc/opreturn.h.

#include <rpc/opreturn.h>

#include <chain.h>
#include <core_io.h>
#include <interfaces/handler.h>
#include <interfaces/opreturn.h>
#include <key_io.h>
#include <merkleblock.h>
#include <node/context.h>
#include <opreturn/coverage.h>
#include <opreturn/cursor.h>
#include <opreturn/filter.h>
#include <opreturn/format.h>
#include <opreturn/names.h>
#include <opreturn/registry.h>
#include <opreturn/script.h>
#include <optional.h>
#include <policy/feerate.h>
#include <rpc/protocol.h>
#include <rpc/server.h>
#include <rpc/util.h>
#include <script/standard.h>
#include <streams.h>
#include <sync.h>
#include <tinyformat.h>
#include <txmempool.h>
#include <univalue.h>
#include <util/ref.h>
#include <util/strencodings.h>
#include <util/time.h>
#include <validation.h>
#include <version.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <memory>
#include <utility>

namespace opreturn {
namespace rpc {
namespace {

//! The noun of the index at the start of a sentence ("The OP_RETURN index").
std::string NounAtStart()
{
    std::string noun{RECORD_NOUN};
    if (!noun.empty()) noun[0] = ToUpper(noun[0]);
    return noun;
}

//! The first line of each call's description: the one scantxoutset uses. The calls' shapes may still change once
//! their first users have tried them.
const std::string EXPERIMENTAL{"\nEXPERIMENTAL warning: this call may be removed or changed in future releases.\n"};

//! The reasons of gaps, as the help texts explain them.
std::string GapReasonsHelp()
{
    return strprintf("\"pruned\" (the blocks were deleted before %s read them; -reindex downloads them again), "
                     "\"trimmed\" (removed to stay under %s), "
                     "\"unreadable\" (a block could not be read from disk; tried again at the next start), "
                     "\"skipped\" (left unread because %s tracks too many separate ranges; read after a restart) or "
                     "\"pending\" (%s has not read these blocks yet)",
                     RECORD_NOUN, OptionName(Option::MAX_SIZE), RECORD_NOUN, RECORD_NOUN);
}

//! The name of a state in answers and help texts.
const char* StateName(State state)
{
    switch (state) {
    case State::OFF: return "off";
    case State::OPENING: return "opening";
    case State::RUNNING: return "running";
    case State::BACKFILLING: return "backfilling";
    case State::PAUSED_LOW_DISK: return "paused_low_disk";
    case State::STOPPING: return "stopping";
    case State::STOPPED: return "stopped";
    case State::FAILED: return "failed";
    }
    // The index publishes no other value. Should one come, the cautious name: the index does not answer.
    return "failed";
}

//! The name of a fail reason in answers. NONE does not occur in a failed index; it reads as an unexpected error.
const char* FailReasonName(FailReason reason)
{
    switch (reason) {
    case FailReason::OPEN_FAILED: return "open_failed";
    case FailReason::NEWER_FORMAT: return "newer_format";
    case FailReason::OTHER_CHAIN: return "other_chain";
    case FailReason::WRITE_FAILED: return "write_failed";
    case FailReason::READ_FAILED: return "read_failed";
    case FailReason::NONE:
    case FailReason::INTERNAL: return "internal";
    }
    return "internal";
}

//! The names of the row flags in answers, filters and texts, in the order of their bits. A bit this program does not
//! know has no name.
const std::array<std::pair<uint16_t, const char*>, 7> FLAG_NAMES{{
    {ROW_PUSH_ONLY, "push_only"}, {ROW_PARSE_ERROR, "parse_error"}, {ROW_EMPTY, "empty"}, {ROW_UTF8, "utf8"},
    {ROW_MULTI_PUSH, "multi_push"}, {ROW_NUMBER_PUSH, "number_push"}, {ROW_OVER_83, "over_83"},
}};

//! The flag names, as a list for a text: "push_only, parse_error, ...".
std::string FlagNamesList()
{
    std::string list;
    for (const auto& flag : FLAG_NAMES) list += (list.empty() ? "" : ", ") + std::string{flag.second};
    return list;
}

/**
 * Reads a whole number from the text of a JSON number: digits with an optional minus sign, as ParseInt64 takes
 * them, from `min` to `max`. False for any other value: a JSON number with a fraction or an exponent, a number out
 * of range, a string, a boolean, an array, an object.
 */
bool ReadWholeNumber(const UniValue& value, int64_t min, int64_t max, int64_t& out)
{
    int64_t number;
    if (!value.isNum() || !ParseInt64(value.getValStr(), &number) || number < min || number > max) return false;
    out = number;
    return true;
}

//! A block as answers name it: its height and hash.
UniValue BlockToUniv(int32_t height, const uint256& hash)
{
    UniValue block(UniValue::VOBJ);
    block.pushKV("height", height);
    block.pushKV("hash", hash.GetHex());
    return block;
}

//! The object "mempool" of getopreturninfo: the counters of the list of unconfirmed outputs; null: the list is off.
UniValue MempoolToUniv(const MempoolSnapshotRef& snapshot)
{
    UniValue mempool(UniValue::VOBJ);
    mempool.pushKV("enabled", snapshot != nullptr);
    if (!snapshot) return mempool;
    mempool.pushKV("epoch", strprintf("%016x", snapshot->epoch));
    mempool.pushKV("transactions", uint64_t(snapshot->entries.size()));
    mempool.pushKV("rows", uint64_t(snapshot->outputs));
    mempool.pushKV("dropped", snapshot->dropped);
    mempool.pushKV("sequence", snapshot->sequence);
    return mempool;
}

/**
 * The index's status and a snapshot of the same generation, so that the tip and the gaps of an answer describe one
 * state. The two are taken one after the other; a snapshot published in between makes them differ, and the pair is
 * taken again, at most three times in all (each try costs two copies under the index's mutex). After that the last
 * pair is used: its gaps are then one generation newer than its other fields.
 */
std::pair<RecordStatus, VisibilityRef> StatusAndSnapshot(interfaces::OpReturnRecord& record)
{
    RecordStatus status;
    VisibilityRef visibility;
    for (int attempt = 0; attempt < 3; ++attempt) {
        status = record.getStatus();
        visibility = record.getVisibility();
        if (visibility->generation == status.generation) break;
    }
    return {std::move(status), std::move(visibility)};
}

RPCHelpMan getopreturninfo()
{
    const std::string noun{RECORD_NOUN};
    return RPCHelpMan{"getopreturninfo",
        EXPERIMENTAL +
        strprintf("\nReturns the state of %s (%s).\n", noun, OptionName(Option::INDEX)) +
        "Later releases may add fields and values: ignore fields you do not know, and read a value you do not know "
        "as the cautious case, for example an unknown reason of a gap as \"these outputs are not in the index\".\n",
        {},
        RPCResult{RPCResult::Type::OBJ, "", "",
            {
                {RPCResult::Type::STR, "state", "\"running\", \"backfilling\" (reading older blocks), \"paused_low_disk\" "
                    "(nothing is written until disk space returns), \"failed\", and only in ferrite-qt-fext, whose tab can "
                    "switch it off while it runs, \"opening\", \"off\", \"stopping\" or \"stopped\""},
                {RPCResult::Type::STR, "error", /* optional */ true, "Only when the state is \"failed\": \"open_failed\", "
                    "\"newer_format\", \"other_chain\", \"write_failed\", \"read_failed\" or \"internal\""},
                {RPCResult::Type::BOOL, "synced", strprintf("true only while the state is \"running\" and %s has recorded "
                    "the node's best block, with no older block left to read; false in any other state, also when it is "
                    "paused at the node's best block. It says nothing about the node's own download: see "
                    "\"initialblockdownload\"", noun)},
                {RPCResult::Type::BOOL, "initialblockdownload", "Whether the node is in its initial block download, as in "
                    "getblockchaininfo. For a moment after a start it can still be true where getblockchaininfo already "
                    "says false"},
                {RPCResult::Type::BOOL, "pruned", strprintf("true when this node prunes blocks; %s then keeps what it "
                    "recorded, and blocks deleted before it read them stay gaps", noun)},
                {RPCResult::Type::OBJ, "tip", /* optional */ true, strprintf("The newest block %s has recorded. Omitted "
                    "while it holds no block", noun),
                    {
                        {RPCResult::Type::NUM, "height", "The block height"},
                        {RPCResult::Type::STR_HEX, "hash", "The block hash"},
                    }},
                {RPCResult::Type::OBJ, "node_tip", /* optional */ true, strprintf("The node's best block as %s last saw it. "
                    "Omitted until the node has one", noun),
                    {
                        {RPCResult::Type::NUM, "height", "The block height"},
                        {RPCResult::Type::STR_HEX, "hash", "The block hash"},
                    }},
                {RPCResult::Type::NUM, "lowest_height", /* optional */ true, strprintf("The lowest block height %s covers; "
                    "omitted while it covers none", noun)},
                {RPCResult::Type::NUM, "floor", /* optional */ true, strprintf("Outputs below this height were removed to "
                    "stay under %s; omitted when nothing was removed", OptionName(Option::MAX_SIZE))},
                {RPCResult::Type::NUM, "backfill_height", /* optional */ true, strprintf("The next height %s will read from "
                    "the blocks on disk; omitted when nothing is left to read. On a node that does not prune it stands "
                    "still while \"initialblockdownload\" is true: the older blocks are read once the node's initial "
                    "block download is over", noun)},
                {RPCResult::Type::ARR, "gaps", strprintf("The newest height ranges, at most %d, in height order, from "
                    "height 0 up to the tip, that %s does not cover", MAX_ANSWER_GAPS, noun),
                    {
                        {RPCResult::Type::OBJ, "", "",
                            {
                                {RPCResult::Type::NUM, "from", "The first height of the range"},
                                {RPCResult::Type::NUM, "to", "The last height of the range"},
                                {RPCResult::Type::STR, "reason", GapReasonsHelp()},
                            }},
                    }},
                {RPCResult::Type::BOOL, "gaps_truncated", strprintf("true when there are more than %d such ranges",
                    MAX_ANSWER_GAPS)},
                {RPCResult::Type::NUM, "rows", strprintf("The number of OP_RETURN outputs in %s", noun)},
                {RPCResult::Type::NUM, "transactions", "The number of transactions they belong to"},
                {RPCResult::Type::NUM, "blocks", "The number of blocks they belong to"},
                {RPCResult::Type::NUM, "size_on_disk", strprintf("The size of %s's files in bytes", noun)},
                {RPCResult::Type::NUM, "max_size", strprintf("The size limit in bytes (%s); 0 for no limit",
                    OptionName(Option::MAX_SIZE))},
                {RPCResult::Type::NUM, "read_errors", strprintf("The number of reads from %s's files that have "
                    "failed since the node started", noun)},
                {RPCResult::Type::NUM, "sequence", strprintf("A number that grows whenever %s or its tip changes; it "
                    "starts again when the node restarts", noun)},
                {RPCResult::Type::OBJ, "mempool", strprintf("The list of unconfirmed OP_RETURN outputs (%s)",
                    OptionName(Option::MEMPOOL)),
                    {
                        {RPCResult::Type::BOOL, "enabled", "Whether the list is kept"},
                        {RPCResult::Type::STR_HEX, "epoch", /* optional */ true, "16 hex digits, chosen anew whenever the "
                            "list starts again (only while \"enabled\" is true, as the fields below)"},
                        {RPCResult::Type::NUM, "transactions", /* optional */ true, "The number of transactions in the list"},
                        {RPCResult::Type::NUM, "rows", /* optional */ true, "The number of OP_RETURN outputs in the list"},
                        {RPCResult::Type::NUM, "dropped", /* optional */ true, "The number of transactions left out since "
                            "the list started because it was full"},
                        {RPCResult::Type::NUM, "sequence", /* optional */ true, "The sequence number of the newest change "
                            "of the list"},
                    }},
            }},
        RPCExamples{
            HelpExampleCli("getopreturninfo", "") +
            HelpExampleRpc("getopreturninfo", "")
        },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
        {
            const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
            // The calls exist only while the node keeps the index, which lives until after the rpc server has
            // stopped; without one (a test, or a node shutting down) the call answers as for an index that is off.
            if (!record) Throw(Failure::OFF);
            return InfoAnswer(*record);
        },
    };
}

} // namespace

const FailureText& Describe(Failure failure)
{
    // Each text is made once, from the index's noun (opreturn/names.h), and kept: callers hold references to it.
    switch (failure) {
    case Failure::ORDER: {
        static const FailureText text{RPC_INVALID_PARAMETER, "order must be \"asc\" or \"desc\""};
        return text;
    }
    case Failure::COUNT: {
        static const FailureText text{RPC_INVALID_PARAMETER,
                                      strprintf("count must be a whole number from 1 to %d", MAX_COUNT)};
        return text;
    }
    case Failure::HEIGHTS: {
        static const FailureText text{RPC_INVALID_PARAMETER, strprintf("from_height and to_height must be whole numbers "
            "from 0 to %d, and from_height must not be above to_height", MAX_HEIGHT_ARG)};
        return text;
    }
    case Failure::VERBOSITY: {
        static const FailureText text{RPC_INVALID_PARAMETER, "verbosity must be 0, 1 or 2"};
        return text;
    }
    case Failure::OFF: {
        static const FailureText text{RPC_MISC_ERROR, strprintf("%s is off", NounAtStart())};
        return text;
    }
    case Failure::STARTING: {
        static const FailureText text{RPC_MISC_ERROR, strprintf("%s is starting, try again", NounAtStart())};
        return text;
    }
    case Failure::FAILED: {
        static const FailureText text{RPC_MISC_ERROR, strprintf("%s has failed, see getopreturninfo", NounAtStart())};
        return text;
    }
    case Failure::CURSOR: {
        static const FailureText text{RPC_INVALID_PARAMETER, "cursor is not valid"};
        return text;
    }
    case Failure::ORDER_CURSOR: {
        static const FailureText text{RPC_INVALID_PARAMETER, "order does not match the cursor"};
        return text;
    }
    case Failure::CURSOR_BLOCK: {
        static const FailureText text{RPC_INVALID_ADDRESS_OR_KEY, "Cursor block is not in the active chain"};
        return text;
    }
    case Failure::CHAIN_CHANGED: {
        static const FailureText text{RPC_MISC_ERROR, "The chain changed while reading, try again"};
        return text;
    }
    case Failure::UNREADABLE: {
        static const FailureText text{RPC_DATABASE_ERROR, strprintf("%s could not be read", NounAtStart())};
        return text;
    }
    case Failure::BLOCK_HASH: {
        static const FailureText text{RPC_INVALID_PARAMETER, "blockhash must be 64 hex digits"};
        return text;
    }
    // The texts of getblockfilter for the same two cases.
    case Failure::BLOCK_NOT_FOUND: {
        static const FailureText text{RPC_INVALID_ADDRESS_OR_KEY, "Block not found"};
        return text;
    }
    case Failure::BLOCK_NOT_ACTIVE: {
        static const FailureText text{RPC_INVALID_ADDRESS_OR_KEY, "Block is not in the active chain"};
        return text;
    }
    case Failure::TXID: {
        static const FailureText text{RPC_INVALID_PARAMETER, "txid must be 64 hex digits"};
        return text;
    }
    case Failure::TX_NOT_FOUND: {
        static const FailureText text{RPC_INVALID_ADDRESS_OR_KEY,
                                      strprintf("No such transaction with OP_RETURN outputs in %s or the mempool", RECORD_NOUN)};
        return text;
    }
    case Failure::TX_NOT_FOUND_YET: {
        static const FailureText text{RPC_INVALID_ADDRESS_OR_KEY, strprintf("No such transaction with OP_RETURN outputs "
            "in %s or the mempool; %s has not read every block yet, see getopreturninfo", RECORD_NOUN, RECORD_NOUN)};
        return text;
    }
    case Failure::SLOW_CALLS: {
        static const FailureText text{RPC_MISC_ERROR, "Too many slow OP_RETURN calls are running, try again"};
        return text;
    }
    case Failure::MEMPOOL_TIMEOUT: {
        static const FailureText text{RPC_MISC_ERROR, "Timed out reading the transaction from the mempool, try again"};
        return text;
    }
    case Failure::TX_DAMAGED: {
        static const FailureText text{RPC_INTERNAL_ERROR, strprintf("Transaction does not hash to its txid. This error is "
            "unexpected and indicates that %s is damaged.", RECORD_NOUN)};
        return text;
    }
    case Failure::SINCE: {
        static const FailureText text{RPC_INVALID_PARAMETER, strprintf("since must be a whole number from 0 to %d", MAX_SINCE)};
        return text;
    }
    case Failure::MEMPOOL_OFF: {
        static const FailureText text{RPC_MISC_ERROR, "The list of unconfirmed OP_RETURN outputs is off"};
        return text;
    }
    case Failure::MAXSCAN: {
        static const FailureText text{RPC_INVALID_PARAMETER,
                                      strprintf("maxscan must be a whole number from 1 to %d", MAX_MAXSCAN)};
        return text;
    }
    case Failure::FILTER: {
        static const FailureText text{RPC_INVALID_PARAMETER, "filter must be an object with at least one key"};
        return text;
    }
    case Failure::FILTER_KEY: {
        static const FailureText text{RPC_INVALID_PARAMETER, "filter has an unknown or repeated key"};
        return text;
    }
    case Failure::FILTER_BYTES: {
        static const FailureText text{RPC_INVALID_PARAMETER, strprintf("contains and prefix must be hex strings of 1 to "
            "%d bytes, and text a string of 1 to %d bytes", MAX_NEEDLE_SIZE, MAX_NEEDLE_SIZE)};
        return text;
    }
    case Failure::FILTER_SIZES: {
        static const FailureText text{RPC_INVALID_PARAMETER, strprintf("min_data_size and max_data_size must be whole "
            "numbers from 0 to %d, and min_data_size must not be above max_data_size", MAX_DATA_SIZE_ARG)};
        return text;
    }
    case Failure::FILTER_FLAGS: {
        static const FailureText text{RPC_INVALID_PARAMETER,
                                      "flags and not_flags must be non-empty arrays holding only: " + FlagNamesList()};
        return text;
    }
    case Failure::PAID_BY: {
        static const FailureText text{RPC_INVALID_ADDRESS_OR_KEY, "paid_by is not a valid address or hex script"};
        return text;
    }
    case Failure::PAID_BY_MWEB: {
        static const FailureText text{RPC_INVALID_ADDRESS_OR_KEY,
                                      "paid_by is an MWEB address, which no transparent input spends"};
        return text;
    }
    } // no default case, so the compiler can warn about missing cases
    assert(false);
}

void Throw(Failure failure)
{
    const FailureText& text = Describe(failure);
    throw JSONRPCError(text.code, text.message);
}

bool ParseOrder(const UniValue& value)
{
    if (value.isStr() && value.get_str() == "asc") return false;
    if (value.isStr() && value.get_str() == "desc") return true;
    Throw(Failure::ORDER);
}

int ParseCount(const UniValue& value)
{
    if (value.isNull()) return DEFAULT_COUNT;
    int64_t count;
    if (!ReadWholeNumber(value, 1, MAX_COUNT, count)) Throw(Failure::COUNT);
    return int(count);
}

int ParseVerbosity(const UniValue& value)
{
    if (value.isNull()) return DEFAULT_VERBOSITY;
    int64_t verbosity;
    if (!ReadWholeNumber(value, 0, MAX_VERBOSITY, verbosity)) Throw(Failure::VERBOSITY);
    return int(verbosity);
}

uint64_t ParseSince(const UniValue& value)
{
    if (value.isNull()) return 0;
    int64_t since;
    if (!ReadWholeNumber(value, 0, MAX_SINCE, since)) Throw(Failure::SINCE);
    return uint64_t(since);
}

int ParseMaxScan(const UniValue& value)
{
    if (value.isNull()) return DEFAULT_MAXSCAN;
    int64_t maxscan;
    if (!ReadWholeNumber(value, 1, MAX_MAXSCAN, maxscan)) Throw(Failure::MAXSCAN);
    return int(maxscan);
}

namespace {

//! The keys of a filter, in the order of the help, in which their values are checked.
const std::array<const char*, 8> FILTER_KEYS{{"contains", "prefix", "text", "paid_by", "min_data_size", "max_data_size",
                                              "flags", "not_flags"}};

//! `contains` and `prefix` (`hex`): 1 to MAX_NEEDLE_SIZE bytes in hex; `text`: a string of 1 to MAX_NEEDLE_SIZE bytes,
//! searched for as its UTF-8 bytes.
std::vector<unsigned char> ParseNeedle(const UniValue& value, bool hex)
{
    if (!value.isStr()) Throw(Failure::FILTER_BYTES);
    const std::string& text = value.get_str();
    if (hex) {
        if (!IsHex(text) || text.size() > 2 * MAX_NEEDLE_SIZE) Throw(Failure::FILTER_BYTES);
        return ParseHex(text);
    }
    if (text.empty() || text.size() > MAX_NEEDLE_SIZE) Throw(Failure::FILTER_BYTES);
    return {text.begin(), text.end()};
}

//! `min_data_size` or `max_data_size`: 0 to MAX_DATA_SIZE_ARG.
uint32_t ParseDataSize(const UniValue& value)
{
    int64_t size;
    if (!ReadWholeNumber(value, 0, MAX_DATA_SIZE_ARG, size)) Throw(Failure::FILTER_SIZES);
    return uint32_t(size);
}

//! `flags` or `not_flags`: an array of one or more flag names, each any number of times. An empty array is refused:
//! it tests nothing, and alone it would make the search a listopreturns that holds a slot of the slow calls.
uint16_t ParseFlagNames(const UniValue& value)
{
    if (!value.isArray() || value.empty()) Throw(Failure::FILTER_FLAGS);
    uint16_t flags{0};
    for (const UniValue& name : value.getValues()) {
        const auto flag = std::find_if(FLAG_NAMES.begin(), FLAG_NAMES.end(), [&](const std::pair<uint16_t, const char*>& known) {
            return name.isStr() && name.get_str() == known.second;
        });
        if (flag == FLAG_NAMES.end()) Throw(Failure::FILTER_FLAGS);
        flags |= flag->first;
    }
    return flags;
}

} // namespace

OutputFilter ParseFilter(const UniValue& value)
{
    if (!value.isObject() || value.empty()) Throw(Failure::FILTER);
    // The keys first, whatever their values. A key given twice is refused: a client could not know which value counts.
    uint32_t given{0};
    for (const std::string& key : value.getKeys()) {
        const auto known = std::find(FILTER_KEYS.begin(), FILTER_KEYS.end(), key);
        const uint32_t bit = uint32_t{1} << (known - FILTER_KEYS.begin());
        if (known == FILTER_KEYS.end() || (given & bit)) Throw(Failure::FILTER_KEY);
        given |= bit;
    }
    OutputFilter filter;
    if (value.exists("contains")) filter.contains.emplace_back(ParseNeedle(value["contains"], /* hex */ true));
    if (value.exists("prefix")) filter.prefix = ParseNeedle(value["prefix"], /* hex */ true);
    if (value.exists("text")) filter.contains.emplace_back(ParseNeedle(value["text"], /* hex */ false));
    if (value.exists("paid_by")) {
        const UniValue& payer = value["paid_by"];
        CScript script;
        const PayerText read = payer.isStr() ? ParsePayer(payer.get_str(), script) : PayerText::INVALID;
        if (read == PayerText::MWEB) Throw(Failure::PAID_BY_MWEB);
        if (read != PayerText::SCRIPT) Throw(Failure::PAID_BY);
        filter.paid_by = std::move(script);
    }
    if (value.exists("min_data_size")) filter.min_data_size = ParseDataSize(value["min_data_size"]);
    if (value.exists("max_data_size")) filter.max_data_size = ParseDataSize(value["max_data_size"]);
    if (filter.min_data_size > filter.max_data_size) Throw(Failure::FILTER_SIZES);
    if (value.exists("flags")) filter.flags = ParseFlagNames(value["flags"]);
    if (value.exists("not_flags")) filter.not_flags = ParseFlagNames(value["not_flags"]);
    return filter;
}

HeightBounds ParseHeights(const UniValue& from, const UniValue& to)
{
    HeightBounds bounds;
    int64_t height;
    if (!from.isNull()) {
        if (!ReadWholeNumber(from, 0, MAX_HEIGHT_ARG, height)) Throw(Failure::HEIGHTS);
        bounds.from = int32_t(height);
    }
    if (!to.isNull()) {
        if (!ReadWholeNumber(to, 0, MAX_HEIGHT_ARG, height) || height < bounds.from) Throw(Failure::HEIGHTS);
        bounds.to_given = true;
        bounds.to = int32_t(height);
    }
    return bounds;
}

uint256 ParseHash(const UniValue& value, Failure failure)
{
    uint256 hash;
    // A txid is written as a block hash is: the same digits in the same byte order.
    if (!value.isStr() || !DecodeBlockHash(value.get_str(), hash)) Throw(failure);
    return hash;
}

void CheckReadable(State state)
{
    switch (state) {
    case State::RUNNING:
    case State::BACKFILLING:
    case State::PAUSED_LOW_DISK:
        return;
    case State::OPENING:
        Throw(Failure::STARTING);
    case State::FAILED:
        Throw(Failure::FAILED);
    case State::OFF:
    case State::STOPPING:
    case State::STOPPED:
        Throw(Failure::OFF);
    }
    // A value the index does not publish: it cannot answer.
    Throw(Failure::FAILED);
}

const char* GapKindName(GapKind kind)
{
    switch (kind) {
    case GapKind::PENDING: return "pending";
    case GapKind::PRUNED: return "pruned";
    case GapKind::UNREADABLE: return "unreadable";
    case GapKind::SKIPPED: return "skipped";
    case GapKind::TRIMMED: return "trimmed";
    }
    // Not reached; "pending" is the reason a client reads as "not in the index yet".
    return "pending";
}

UniValue GapsToUniv(const std::vector<AnswerGap>& gaps)
{
    UniValue list(UniValue::VARR);
    for (const AnswerGap& gap : gaps) {
        UniValue entry(UniValue::VOBJ);
        entry.pushKV("from", gap.lo);
        entry.pushKV("to", gap.hi);
        entry.pushKV("reason", GapKindName(gap.kind));
        list.push_back(std::move(entry));
    }
    return list;
}

namespace {
//! What a reason the index gave a gap is in an answer. One that this program does not know reads as the cautious
//! one: not read yet.
GapKind GapKindOf(GapReason reason)
{
    return reason == GapReason::PRUNED     ? GapKind::PRUNED :
           reason == GapReason::UNREADABLE ? GapKind::UNREADABLE :
           reason == GapReason::SKIPPED    ? GapKind::SKIPPED :
                                             GapKind::PENDING;
}
} // namespace

std::vector<AnswerGap> SnapshotGaps(const Visibility& visibility)
{
    std::vector<AnswerGap> gaps;
    if (visibility.live_tip < 0) return gaps;
    // The index's own gaps leave out the heights below its floor, which it removed for the size limit.
    if (visibility.floor > 0) gaps.push_back({0, std::min(visibility.floor - 1, visibility.live_tip), GapKind::TRIMMED});
    if (!visibility.gaps) return gaps;
    for (const GapRange& gap : *visibility.gaps) gaps.push_back({gap.lo, gap.hi, GapKindOf(gap.reason)});
    return gaps;
}

UniValue InfoAnswer(interfaces::OpReturnRecord& record)
{
    const auto status_and_snapshot = StatusAndSnapshot(record);
    const RecordStatus& status = status_and_snapshot.first;
    const MempoolSnapshotRef mempool = record.getMempoolSnapshot();

    UniValue result(UniValue::VOBJ);
    result.pushKV("state", StateName(status.state));
    if (status.state == State::FAILED) result.pushKV("error", FailReasonName(status.reason));
    const bool at_node_tip = status.node_known && status.live_tip >= 0 && status.live_tip_hash == status.node_tip_hash;
    result.pushKV("synced", status.state == State::RUNNING && at_node_tip);
    // Until the node has told the index its state, the cautious answer: still downloading.
    result.pushKV("initialblockdownload", !status.node_known || status.initial_download);
    result.pushKV("pruned", status.pruned);
    if (status.live_tip >= 0) result.pushKV("tip", BlockToUniv(status.live_tip, status.live_tip_hash));
    if (status.node_known && status.node_tip >= 0) result.pushKV("node_tip", BlockToUniv(status.node_tip, status.node_tip_hash));
    if (status.oldest_visible >= 0) result.pushKV("lowest_height", status.oldest_visible);
    // A floor of 0 removed nothing.
    if (status.floor > 0) result.pushKV("floor", status.floor);
    if (status.backfill_height >= 0) result.pushKV("backfill_height", status.backfill_height);

    // The newest MAX_ANSWER_GAPS gaps. A snapshot holds at most MAX_GAP_RANGES of them (about 12,000), so the copy
    // made here is bounded, and the answer is cut.
    std::vector<AnswerGap> gaps = SnapshotGaps(*status_and_snapshot.second);
    const bool truncated = gaps.size() > MAX_ANSWER_GAPS;
    if (truncated) gaps.erase(gaps.begin(), gaps.end() - MAX_ANSWER_GAPS);
    result.pushKV("gaps", GapsToUniv(gaps));
    result.pushKV("gaps_truncated", truncated);

    result.pushKV("rows", status.rows);
    result.pushKV("transactions", status.txs);
    result.pushKV("blocks", status.blocks);
    result.pushKV("size_on_disk", status.size_bytes);
    result.pushKV("max_size", status.cap_bytes);
    result.pushKV("read_errors", status.read_errors);
    result.pushKV("sequence", status.generation);
    result.pushKV("mempool", MempoolToUniv(mempool));
    return result;
}

CursorArg ParseCursor(const UniValue& value, bool desc)
{
    CursorArg arg;
    if (value.isNull() || (value.isStr() && value.get_str().empty())) return arg;
    if (!value.isStr()) Throw(Failure::CURSOR);
    const std::string& text = value.get_str();
    if (DecodeCursor(text, arg.cursor)) {
        if (arg.cursor.desc != desc) Throw(Failure::ORDER_CURSOR);
        arg.kind = CursorArg::Kind::CURSOR;
        return arg;
    }
    if (DecodeBlockHash(text, arg.block_hash)) {
        arg.kind = CursorArg::Kind::BLOCK_HASH;
        return arg;
    }
    Throw(Failure::CURSOR);
}

UniValue FlagsToUniv(uint16_t flags)
{
    UniValue names(UniValue::VARR);
    for (const auto& name : FLAG_NAMES) {
        if (flags & name.first) names.push_back(name.second);
    }
    return names;
}

namespace {
//! Adds "address" to an object for a script that has one, as the tree's other calls find addresses: none for a script
//! of MWEB (a peg-in or the HogEx output), of several keys, or that is not standard. The node encodes the address
//! itself, so it holds only base58 or bech32 characters.
void PushAddress(UniValue& object, const CScript& script)
{
    CTxDestination destination;
    if (ExtractDestination(script, destination)) object.pushKV("address", EncodeDestination(destination));
}

//! The bytes of script that PaidByToUniv writes, counted before hex.
size_t PaidByBytes(const TxBrief& tx)
{
    return tx.paid_by_kind == PaidByKind::SCRIPT && tx.paid_by.size() <= MAX_PAID_BY_SCRIPT ? tx.paid_by.size() : 0;
}
} // namespace

UniValue PaidByToUniv(const TxBrief& tx)
{
    UniValue paid_by(UniValue::VOBJ);
    switch (tx.paid_by_kind) {
    case PaidByKind::SCRIPT: {
        paid_by.pushKV("type", "script");
        PushAddress(paid_by, tx.paid_by);
        if (tx.paid_by.size() <= MAX_PAID_BY_SCRIPT) {
            paid_by.pushKV("script", HexStr(tx.paid_by));
        } else {
            paid_by.pushKV("script_size", uint64_t(tx.paid_by.size()));
        }
        return paid_by;
    }
    case PaidByKind::COINBASE: paid_by.pushKV("type", "coinbase"); return paid_by;
    case PaidByKind::HOGEX: paid_by.pushKV("type", "hogex"); return paid_by;
    case PaidByKind::UNAVAILABLE: paid_by.pushKV("type", "unavailable"); return paid_by;
    case PaidByKind::PENDING: break;
    }
    paid_by.pushKV("type", "pending");
    return paid_by;
}

UniValue RowToUniv(const RowView& row, const uint256& block_hash, int verbosity, const std::vector<unsigned char>& script)
{
    const TxBrief& tx = row.tx;
    UniValue entry(UniValue::VOBJ);
    entry.pushKV("txid", tx.txid.GetHex());
    entry.pushKV("vout", uint64_t(row.vout));
    entry.pushKV("height", row.key.height);
    entry.pushKV("blockhash", block_hash.GetHex());
    entry.pushKV("blocktime", uint64_t(tx.block_time));
    entry.pushKV("blockindex", uint64_t(row.txpos));
    entry.pushKV("value", ValueFromAmount(row.value));
    entry.pushKV("script_size", uint64_t(row.script_size));
    entry.pushKV("data_size", uint64_t(row.data_size));
    entry.pushKV("flags", FlagsToUniv(row.flags));
    entry.pushKV("inputs", uint64_t(tx.n_in));
    entry.pushKV("outputs", uint64_t(tx.n_out));
    entry.pushKV("opreturns", uint64_t(tx.n_rows));
    entry.pushKV("vsize", uint64_t(tx.vsize));
    // A transaction that moves coins into MWEB pays part of its fee there: the part seen here would mislead.
    if (tx.fee >= 0 && !(tx.tx_flags & TX_HAS_PEGIN)) entry.pushKV("fee", ValueFromAmount(tx.fee));
    entry.pushKV("paid_by", PaidByToUniv(tx));
    if (verbosity >= 1) entry.pushKV("data", HexStr(ParseOpReturn(script).data));
    if (verbosity >= 2) entry.pushKV("script", HexStr(script));
    return entry;
}

UniValue MempoolRowToUniv(const MempoolEntry& entry, const MempoolOutput& output, int verbosity)
{
    const TxBrief& tx = entry.tx;
    UniValue row(UniValue::VOBJ);
    row.pushKV("txid", tx.txid.GetHex());
    row.pushKV("vout", uint64_t(output.vout));
    row.pushKV("sequence", entry.sequence);
    row.pushKV("time", entry.first_seen);
    row.pushKV("state", entry.confirming ? "confirming" : "unconfirmed");
    if (entry.confirming) {
        row.pushKV("height", entry.confirming_height);
        row.pushKV("blockhash", entry.confirming_hash.GetHex());
    }
    const bool pegin = tx.tx_flags & TX_HAS_PEGIN;
    row.pushKV("pegin", pegin);
    // The list keeps the head of a longer script only; its facts (sizes, flags) are of the whole script.
    row.pushKV("truncated", output.script_size > output.script_prefix.size());
    row.pushKV("value", ValueFromAmount(output.value));
    row.pushKV("script_size", uint64_t(output.script_size));
    row.pushKV("data_size", uint64_t(output.data_size));
    row.pushKV("flags", FlagsToUniv(output.flags));
    row.pushKV("inputs", uint64_t(tx.n_in));
    row.pushKV("outputs", uint64_t(tx.n_out));
    row.pushKV("opreturns", uint64_t(tx.n_rows));
    row.pushKV("vsize", uint64_t(tx.vsize));
    // As in RowToUniv: a peg-in pays part of its fee in MWEB.
    if (tx.fee >= 0 && !pegin) row.pushKV("fee", ValueFromAmount(tx.fee));
    row.pushKV("paid_by", PaidByToUniv(tx));
    // The data of the head, read with the flags of the whole script: the whole script's data when the head is the
    // whole script, its beginning otherwise (a push the head cuts gives the bytes the head holds).
    if (verbosity >= 1) row.pushKV("data", HexStr(ParseOpReturnPrefix(output.script_prefix, output.flags).data));
    if (verbosity >= 2) row.pushKV("script", HexStr(output.script_prefix));
    return row;
}

namespace {

//! The arguments of listopreturns, checked.
struct ListArgs {
    bool desc{false};
    CursorArg cursor;
    int count{DEFAULT_COUNT};
    HeightBounds heights;
    int verbosity{DEFAULT_VERBOSITY};
    //! Order "asc" ends a page before a row that may still change (PageReader::Take). False for getblockopreturns,
    //! which shows a block's rows as they are now.
    bool final_rows_only{true};
};

//! Checks the arguments in the order of their positions, so that a request with several wrong ones gets the error
//! of the first.
ListArgs ParseListArgs(const UniValue& params)
{
    ListArgs args;
    args.desc = ParseOrder(params[0]);
    args.cursor = ParseCursor(params[1], args.desc);
    args.count = ParseCount(params[2]);
    args.heights = ParseHeights(params[3], params[4]);
    args.verbosity = ParseVerbosity(params[5]);
    return args;
}

/**
 * Positions. A page's position is a RowKey read as a cursor's row number is (opreturn/cursor.h): in order "asc"
 * every row up to and including it is done, and the row number CURSOR_ROW_ASC_DONE means the whole block; in order
 * "desc" every row from it upward is done, and CURSOR_ROW_DESC_DONE means the whole block. Read so, a position is
 * exactly the exclusive `from` of the index's RowRequest in either direction.
 */
RowKey WholeBlockDone(int32_t height, bool desc)
{
    return {height, desc ? CURSOR_ROW_DESC_DONE : CURSOR_ROW_ASC_DONE};
}

//! The first height a page that starts after `position` deals with; int64, since asc can pass 2147483647.
int64_t FirstHeight(const RowKey& position, bool desc)
{
    if (desc) return position.n == CURSOR_ROW_DESC_DONE ? int64_t{position.height} - 1 : position.height;
    return position.n == CURSOR_ROW_ASC_DONE ? int64_t{position.height} + 1 : position.height;
}

//! What a cursor's check found: the cursor is valid, or the node has not connected its block yet.
struct CursorCheck {
    bool behind{false};
    //! The height of the node's active chain when the cursor was checked.
    int32_t node_height{-1};
    //! The cursor passed, as answers write cursors: a block hash becomes the cursor of its whole block. None
    //! without a cursor, and for a block hash the node does not know (only while it reindexes).
    Optional<Cursor> passed;
};

/**
 * Checks a cursor against the active chain, as rpc/opreturn.h's callers are promised: valid when the active chain's
 * block at its height is its block, whatever happened above it; "behind" while the node reindexes or imports blocks,
 * when its block is a known, not invalid descendant of the active tip (the node is starting, syncing or rebuilding
 * its chain state), or when its block is unknown and above the tip (the node lost its newest blocks); otherwise its
 * block has left the active chain, is invalid, or is unknown although the chain has passed its height:
 * Failure::CURSOR_BLOCK. Constant-time lookups and one GetAncestor, under cs_main.
 */
CursorCheck CheckCursor(const CursorArg& arg, bool desc) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    const CChain& chain = ::ChainActive();
    CursorCheck check;
    check.node_height = chain.Height();
    if (arg.kind == CursorArg::Kind::NONE) return check;
    const bool is_cursor = arg.kind == CursorArg::Kind::CURSOR;
    const uint256& hash = is_cursor ? arg.cursor.block_hash : arg.block_hash;
    const CBlockIndex* const index = LookupBlockIndex(hash);
    Optional<int32_t> height;
    if (is_cursor) {
        height = arg.cursor.height;
        check.passed = arg.cursor;
    } else if (index) {
        height = index->nHeight;
        check.passed = Cursor{desc, index->nHeight, WholeBlockDone(index->nHeight, desc).n, hash};
    }
    if (height && chain[*height] && chain[*height]->GetBlockHash() == hash) return check;
    check.behind = true;
    if (fReindex || fImporting) return check;
    if (index && height && index->nHeight == *height && !(index->nStatus & BLOCK_FAILED_MASK) &&
        index->GetAncestor(chain.Height()) == chain.Tip()) {
        return check;
    }
    if (is_cursor && !index && *height > chain.Height()) return check;
    Throw(Failure::CURSOR_BLOCK);
}

//! Whether the snapshot's tip block is the active chain's block at its height: what the one-chain rule checks. A
//! snapshot without a tip holds nothing to check.
bool TipOnActiveChain(const Visibility& v) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (v.live_tip < 0) return true;
    const CBlockIndex* const index = ::ChainActive()[v.live_tip];
    return index && index->GetBlockHash() == v.live_tip_hash;
}

//! What kind of stretch of heights a page meets in a snapshot.
enum class Stretch : uint8_t { COVERED, GAP };
struct StretchAt {
    Stretch kind{Stretch::COVERED};
    GapKind gap{GapKind::PENDING}; //!< for GAP
    int32_t end{0};                //!< its last height in the page's direction, not beyond the page's bound
};

/**
 * The stretch of the snapshot that holds `height`, from it towards `bound` (the page's last height: the highest in
 * order "asc", the lowest in "desc"). A height below the floor is TRIMMED down to height 0; a covered one is read; an
 * uncovered one has the reason the index gave its gap, and one it has not given a reason yet counts as pending, up
 * to the next stretch it has. Two binary searches.
 */
StretchAt FindStretch(const Visibility& v, int32_t height, bool desc, int32_t bound)
{
    static const std::vector<HeightRange> NO_RANGES;
    static const std::vector<GapRange> NO_GAPS;
    const std::vector<HeightRange>& coverage = v.coverage ? *v.coverage : NO_RANGES;
    const std::vector<GapRange>& gaps = v.gaps ? *v.gaps : NO_GAPS;
    if (height < v.floor) return {Stretch::GAP, GapKind::TRIMMED, desc ? bound : std::min(v.floor - 1, bound)};
    const auto range = std::lower_bound(coverage.begin(), coverage.end(), height,
                                        [](const HeightRange& r, int32_t h) { return r.hi < h; });
    if (range != coverage.end() && range->lo <= height) {
        return {Stretch::COVERED, GapKind::PENDING, desc ? std::max({range->lo, v.floor, bound}) : std::min({range->hi, v.live_tip, bound})};
    }
    const auto gap = std::lower_bound(gaps.begin(), gaps.end(), height,
                                      [](const GapRange& g, int32_t h) { return g.hi < h; });
    if (gap != gaps.end() && gap->lo <= height) {
        return {Stretch::GAP, GapKindOf(gap->reason), desc ? std::max(gap->lo, bound) : std::min(gap->hi, bound)};
    }
    int32_t end = bound;
    if (desc) {
        end = std::max(end, v.floor);
        if (range != coverage.begin()) end = std::max(end, std::prev(range)->hi + 1);
        if (gap != gaps.begin()) end = std::max(end, std::prev(gap)->hi + 1);
    } else {
        if (range != coverage.end()) end = std::min(end, range->lo - 1);
        if (gap != gaps.end()) end = std::min(end, gap->lo - 1);
    }
    return {Stretch::GAP, GapKind::PENDING, end};
}

//! A row a page returns, with its whole script when the page shows data or scripts.
struct PageRow {
    RowView view;
    std::vector<unsigned char> script;
};

//! What a page found, before the hashes of its blocks are looked up.
struct Page {
    std::vector<PageRow> rows;
    std::vector<AnswerGap> gaps;
    int64_t first{0};         //!< the first height the page deals with
    bool dealt{false};        //!< it dealt with a height: returned a row of it, found it without rows, passed it as a gap
    int32_t dealt_end{0};     //!< while dealt: the last height it dealt with, in its direction
    RowKey position;          //!< everything up to it (asc) or from it upward (desc) is done
    bool more{false};         //!< it ended at `count`, at the byte budget or at MAX_ANSWER_GAPS gaps
    Optional<int32_t> waiting; //!< asc: it ended before this height, which is not read yet or has a coin to look up
    bool read_failed{false};  //!< a read of the index failed, or found nothing where the snapshot shows a row
    size_t scanned{0};        //!< a search: the outputs it is done with, matching or not (all up to `position`)
    size_t partial{0};        //!< a search: those of them that it could not test whole (Match::UNKNOWN)
};

/**
 * What a search (searchopreturns) adds to a page: its filter and its limits. A page then ends also after `maxscan`
 * outputs examined, or once it has searched for `time_left`, which it lowers by the time it took: what the builds of
 * an answer may still spend together.
 */
struct Search {
    const OutputFilter& filter;
    const size_t maxscan;
    std::chrono::steady_clock::duration time_left;
    const SearchClock& now;
    const std::function<void()>& interruption_point;
};

/**
 * Reads one page: walks the heights from its start towards its bound through the snapshot, passes gaps, and reads
 * the covered stretches in ranges of at most READ_RANGE_ROWS rows. Takes no lock; every read uses the one snapshot.
 * With a search, it examines each row with the search's filter and keeps only the rows that match.
 */
class PageReader
{
public:
    PageReader(interfaces::OpReturnRecord& record, VisibilityRef snapshot, const ListArgs& args, RowKey start, int32_t lo,
               int32_t hi, Search* search = nullptr)
        : m_record(record), m_snapshot(std::move(snapshot)), m_args(args), m_lo(lo), m_hi(hi), m_search(search)
    {
        m_page.position = start;
        m_page.first = FirstHeight(start, args.desc);
    }

    Page Read()
    {
        if (m_search) m_search_start = m_search->now();
        int64_t height = m_page.first;
        while (InBounds(height)) {
            const StretchAt stretch = FindStretch(*m_snapshot, int32_t(height), m_args.desc, m_args.desc ? m_lo : m_hi);
            const bool go_on = stretch.kind == Stretch::COVERED ? ReadCovered(int32_t(height), stretch.end) :
                                                                  PassGap(int32_t(height), stretch.end, stretch.gap);
            if (!go_on) break;
            height = m_args.desc ? int64_t{stretch.end} - 1 : int64_t{stretch.end} + 1;
        }
        // The time this build searched is gone for a build after it too.
        if (m_search) m_search->time_left -= std::min(m_search->time_left, m_search->now() - m_search_start);
        return std::move(m_page);
    }

private:
    bool InBounds(int64_t height) const { return m_args.desc ? height >= m_lo : height <= m_hi; }

    //! Notes that the page dealt with every height from its first up to `height`.
    void Deal(int32_t height)
    {
        m_page.dealt_end = m_page.dealt ? (m_args.desc ? std::min(m_page.dealt_end, height) : std::max(m_page.dealt_end, height)) : height;
        m_page.dealt = true;
    }

    //! A stretch the index does not cover, from `from` to `to` in the page's direction. False when the page ends.
    bool PassGap(int32_t from, int32_t to, GapKind kind)
    {
        // Order "asc" never passes a height the index will still read: everything after it would reach a follower
        // before it, and its rows never. The page ends before it, and says why.
        if (kind == GapKind::PENDING && !m_args.desc) {
            m_page.waiting = from;
            return false;
        }
        m_page.gaps.push_back({std::min(from, to), std::max(from, to), kind});
        Deal(to);
        m_page.position = WholeBlockDone(to, m_args.desc);
        // Below the floor there is nothing more in order "desc".
        if (kind == GapKind::TRIMMED && m_args.desc) return false;
        if (m_page.gaps.size() >= MAX_ANSWER_GAPS) {
            m_page.more = true;
            return false;
        }
        return true;
    }

    //! A covered stretch from `from` to `to`, read after the page's position. False when the page ends.
    bool ReadCovered(int32_t from, int32_t to)
    {
        while (true) {
            RowRequest request;
            request.from = m_page.position;
            request.older = m_args.desc;
            request.heights = {std::min(from, to), std::max(from, to)};
            request.max_rows = m_search ? std::min(READ_RANGE_ROWS, m_search->maxscan - m_page.scanned) :
                                          std::min<size_t>(READ_RANGE_ROWS, size_t(m_args.count) - m_page.rows.size());
            // At verbosity 0 the page shows no script of an output: none is read. A search reads the heads only to
            // test the data; the scripts of the rows it returns are read whole when it takes them.
            request.max_script = (m_search ? m_search->filter.SearchesData() : m_args.verbosity > 0) ? SCRIPT_HEAD_SIZE : 0;
            request.max_bytes = std::numeric_limits<size_t>::max();
            request.visibility = m_snapshot;
            RowBatch batch = m_record.readRows(request);
            if (batch.failed) return Fail();
            for (RowView& row : batch.rows) {
                if (!Take(std::move(row))) return false;
            }
            if (batch.end) break;
            // A batch that is neither at its end nor holds a row would be read again for ever.
            if (batch.rows.empty()) return Fail();
        }
        Deal(to);
        m_page.position = WholeBlockDone(to, m_args.desc);
        return true;
    }

    //! Adds a row to the page, unless the page ends before it. False when the page ends.
    bool Take(RowView row)
    {
        // Order "asc" returns only rows that will not change: a row whose transaction still has a coin to look up
        // would show its payer as pending, and a follower would keep it so. The page ends before it.
        if (!m_args.desc && m_args.final_rows_only &&
            ((row.tx.tx_flags & TX_SPENT_PENDING) || row.tx.paid_by_kind == PaidByKind::PENDING)) {
            m_page.waiting = row.key.height;
            if (row.key.n > 0) {
                m_page.position = {row.key.height, row.key.n - 1};
            } else {
                m_page.position = WholeBlockDone(row.key.height - 1, false);
                if (row.key.height - 1 >= m_page.first) Deal(row.key.height - 1);
            }
            return false;
        }
        if (m_search) {
            const Match match = Examine(m_search->filter, row, [&](std::vector<unsigned char>& piece) { return ReadPiece(row, piece); });
            if (match == Match::FAILED) return Fail();
            if (match != Match::YES) {
                if (match == Match::UNKNOWN) ++m_page.partial;
                Done(row.key);
                return SearchGoesOn();
            }
        }
        // The bytes the row adds are known from the row itself, before its script is read. From verbosity 1 on the
        // whole script counts, not only its data: it is read and held to find the data, and a script of pushes of no
        // bytes holds no data at all. Verbosity 2 adds the data once more, as it writes both.
        const size_t bytes = (m_args.verbosity >= 1 ? size_t(row.script_size) : 0) + (m_args.verbosity >= 2 ? size_t(row.data_size) : 0) +
                             PaidByBytes(row.tx);
        if (!m_page.rows.empty() && m_bytes + bytes > MAX_ANSWER_BYTES) {
            m_page.more = true;
            return false;
        }
        PageRow taken;
        if (m_args.verbosity >= 1 && !ReadWholeScript(row, taken.script)) return Fail();
        taken.view = std::move(row);
        m_bytes += bytes;
        Done(taken.view.key);
        m_page.rows.push_back(std::move(taken));
        if (m_page.rows.size() >= size_t(m_args.count)) {
            m_page.more = true;
            return false;
        }
        return !m_search || SearchGoesOn();
    }

    //! Notes that the page is done with the row at `key`: it returns the row, or a search examined it and does not.
    void Done(const RowKey& key)
    {
        Deal(key.height);
        m_page.position = key;
        if (m_search) ++m_page.scanned;
    }

    //! Whether a search goes on after an output it examined: not once it has examined `maxscan` outputs or spent its
    //! time. Every INTERRUPTION_INTERVAL outputs it calls the node's interruption point, which throws at a shutdown.
    bool SearchGoesOn()
    {
        if (m_page.scanned % INTERRUPTION_INTERVAL == 0) m_search->interruption_point();
        if (m_page.scanned >= m_search->maxscan || m_search->now() - m_search_start >= m_search->time_left) {
            m_page.more = true;
            return false;
        }
        return true;
    }

    //! The first piece of a row's script, which a search examines: its first SEARCHED_SCRIPT_BYTES bytes, or the whole
    //! of a shorter script.
    bool ReadPiece(const RowView& row, std::vector<unsigned char>& piece)
    {
        const size_t size = std::min<size_t>(row.script_size, SEARCHED_SCRIPT_BYTES);
        return m_record.readScript(row.key, 0, size, piece, m_snapshot) == ReadResult::FOUND && piece.size() == size;
    }

    //! A row's whole script: its head, or for a longer script its pieces.
    bool ReadWholeScript(RowView& row, std::vector<unsigned char>& script)
    {
        if (row.script_prefix.size() >= row.script_size) {
            script = std::move(row.script_prefix);
            return true;
        }
        row.script_prefix.clear();
        return m_record.readScript(row.key, 0, row.script_size, script, m_snapshot) == ReadResult::FOUND &&
               script.size() == row.script_size;
    }

    bool Fail()
    {
        m_page.read_failed = true;
        return false;
    }

    interfaces::OpReturnRecord& m_record;
    const VisibilityRef m_snapshot;
    const ListArgs& m_args;
    const int32_t m_lo; //!< the lowest height of the page's bounds
    const int32_t m_hi; //!< the highest; below m_lo when the bounds are empty
    Search* const m_search; //!< null for a page that is no search
    std::chrono::steady_clock::time_point m_search_start; //!< when the search of this page began
    Page m_page;
    size_t m_bytes{0};
};

//! The bounds of a page, from `from_height` to the lower of `to_height` and the snapshot's tip, and its start.
struct PagePlan {
    int32_t lo{0};
    int32_t hi{-1}; //!< below lo when the bounds are empty (the snapshot has no tip, or from_height lies above it)
    RowKey start;
};

//! The start is the position of a valid cursor clamped into the bounds: in order "asc" the later of it and the
//! position before from_height, in order "desc" the earlier of it and the position after the bounds' top.
PagePlan PlanPage(const ListArgs& args, const Visibility& v, const CursorCheck& check)
{
    PagePlan plan;
    plan.lo = args.heights.from;
    plan.hi = std::min(args.heights.to_given ? args.heights.to : std::numeric_limits<int32_t>::max(), v.live_tip);
    if (args.desc) {
        plan.start = {plan.hi, std::numeric_limits<uint32_t>::max()};
        if (check.passed) plan.start = std::min(plan.start, RowKey{check.passed->height, check.passed->row});
    } else {
        plan.start = WholeBlockDone(plan.lo - 1, false);
        if (check.passed) plan.start = std::max(plan.start, RowKey{check.passed->height, check.passed->row});
    }
    return plan;
}

//! Adds the counts of a search to its answer: `scanned` and `partial`.
void PushSearchCounts(UniValue& answer, const Page& page)
{
    answer.pushKV("scanned", uint64_t{page.scanned});
    answer.pushKV("partial", uint64_t{page.partial});
}

//! The answer for a cursor whose block the node has not connected yet: an empty page that says so, and the cursor.
UniValue BehindAnswer(const Visibility& v, const CursorCheck& check, bool search)
{
    UniValue answer(UniValue::VOBJ);
    if (v.live_tip >= 0) answer.pushKV("tip", BlockToUniv(v.live_tip, v.live_tip_hash));
    answer.pushKV("rows", UniValue(UniValue::VARR));
    answer.pushKV("gaps", UniValue(UniValue::VARR));
    UniValue waiting(UniValue::VOBJ);
    waiting.pushKV("reason", "node_behind");
    waiting.pushKV("height", int64_t{check.node_height} + 1);
    answer.pushKV("waiting", waiting);
    if (search) PushSearchCounts(answer, Page{});
    answer.pushKV("more", false);
    if (check.passed) answer.pushKV("next", EncodeCursor(*check.passed));
    return answer;
}

/**
 * The cursor an answer hands back (`next`), by the rules of the help. Order "desc": the page's position when it
 * ended at count, at the byte budget or at MAX_ANSWER_GAPS gaps; none when it reached its bounds or the floor, for
 * there is nothing further down. Order "asc": the page's position when it dealt with a height; otherwise the cursor
 * that was passed (so that a cursor inside a block that is pending again is handed back as it was, and the block's
 * first rows are not delivered twice), or without one the position before from_height, at most the snapshot's tip;
 * none when that would be height -1. False when the active chain lacks the block it names. For a position at or
 * below the snapshot's tip the tip check made in the same hold rules that out; a cursor that is handed back can
 * stand above that tip, and is checked here.
 */
bool NextCursor(const ListArgs& args, const CursorCheck& check, const Page& page, const Visibility& v,
                const CChain& chain, Optional<Cursor>& next) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    Optional<RowKey> position;
    if (args.desc) {
        if (page.more) position = page.position;
    } else if (page.dealt) {
        position = page.position;
    } else if (check.passed) {
        // The cursor was checked in the call's first hold of cs_main. Its block can lie above the snapshot's tip (a
        // block that left the chain and is back, which the index has not written again yet), where the tip check of
        // this hold says nothing about it. If it has left the chain since, the answer would hand back a cursor that
        // is not of the active chain, with "more" false and no "waiting": a follower would read that as "nothing is
        // left up to the tip" while it holds a part of that block. The build is dropped instead, and the next one
        // finds the cursor's block off the chain.
        const CBlockIndex* const passed = chain[check.passed->height];
        if (!passed || passed->GetBlockHash() != check.passed->block_hash) return false;
        next = check.passed;
        return true;
    } else {
        position = WholeBlockDone(int32_t(std::min<int64_t>(int64_t{args.heights.from} - 1, v.live_tip)), false);
    }
    if (!position || position->height < 0) return true;
    const CBlockIndex* const index = chain[position->height];
    if (!index) return false;
    next = Cursor{args.desc, position->height, position->n, index->GetBlockHash()};
    return true;
}

/**
 * The height an "asc" answer waits for: the one it stopped before (not read yet, or with a coin to look up), or,
 * when it reached the end of bounds that ended at the snapshot's tip, the next block the node has already
 * connected and the index has not written yet. A client then asks again soon instead of sleeping until the next
 * block. None in order "desc", and when the page ended at count, the byte budget or MAX_ANSWER_GAPS gaps.
 */
Optional<int32_t> WaitingHeight(const ListArgs& args, const Page& page, const Visibility& v, int32_t node_height)
{
    if (args.desc || page.more) return nullopt;
    if (page.waiting) return page.waiting;
    if (args.heights.to_given && args.heights.to <= v.live_tip) return nullopt;
    const int64_t height = std::max<int64_t>(page.first, int64_t{v.live_tip} + 1);
    if (height > node_height || (args.heights.to_given && height > args.heights.to)) return nullopt;
    return int32_t(height);
}

//! The answer of a page. Each row's script is let go of once the row is written, so that the bytes and their hex
//! are not all held twice.
UniValue PageToUniv(const Visibility& v, const ListArgs& args, Page& page, const std::vector<uint256>& block_hashes,
                    const Optional<Cursor>& next, const Optional<int32_t>& waiting, bool search)
{
    UniValue answer(UniValue::VOBJ);
    if (v.live_tip >= 0) answer.pushKV("tip", BlockToUniv(v.live_tip, v.live_tip_hash));
    if (page.dealt) {
        UniValue range(UniValue::VOBJ);
        range.pushKV("from", args.desc ? int64_t{page.dealt_end} : page.first);
        range.pushKV("to", args.desc ? page.first : int64_t{page.dealt_end});
        answer.pushKV("range", range);
    }
    UniValue rows(UniValue::VARR);
    for (size_t i = 0; i < page.rows.size(); ++i) {
        rows.push_back(RowToUniv(page.rows[i].view, block_hashes[i], args.verbosity, page.rows[i].script));
        std::vector<unsigned char>().swap(page.rows[i].script);
    }
    answer.pushKV("rows", rows);
    answer.pushKV("gaps", GapsToUniv(page.gaps));
    if (waiting) {
        UniValue entry(UniValue::VOBJ);
        entry.pushKV("reason", "pending");
        entry.pushKV("height", *waiting);
        answer.pushKV("waiting", entry);
    }
    if (search) PushSearchCounts(answer, page);
    answer.pushKV("more", page.more);
    if (next) answer.pushKV("next", EncodeCursor(*next));
    return answer;
}

/**
 * The steps of listopreturns, and with a search those of searchopreturns, under the one-chain rule
 * (AnswerFromOneChain): the cursor is checked against the active chain in the first hold of cs_main, the page is read
 * between the holds, and the hashes of the rows' blocks and of `next` are taken in the second hold.
 */
class ListSteps final : public OneChainSteps
{
    interfaces::OpReturnRecord& m_record;
    const ListArgs& m_args;
    Search* const m_search;
    // What one build found. Start forgets it.
    CursorCheck m_check;
    Page m_page;
    std::vector<uint256> m_block_hashes;
    Optional<Cursor> m_next;
    Optional<int32_t> m_waiting;

public:
    ListSteps(interfaces::OpReturnRecord& record, const ListArgs& args, Search* search = nullptr)
        : m_record{record}, m_args{args}, m_search{search} {}

    bool Start(const CChain& chain, const Visibility& v) override EXCLUSIVE_LOCKS_REQUIRED(cs_main)
    {
        m_page = Page{};
        m_block_hashes.clear();
        m_next = nullopt;
        m_waiting = nullopt;
        m_check = CheckCursor(m_args.cursor, m_args.desc);
        // A cursor whose block the node has not connected yet gets an empty page that says so, without a read.
        return !m_check.behind;
    }

    bool Read(const VisibilityRef& v) override
    {
        const PagePlan plan = PlanPage(m_args, *v, m_check);
        m_page = PageReader(m_record, v, m_args, plan.start, plan.lo, plan.hi, m_search).Read();
        return !m_page.read_failed;
    }

    bool LookUp(const CChain& chain, const Visibility& v) override EXCLUSIVE_LOCKS_REQUIRED(cs_main)
    {
        // Rows come in height order, so each block's hash is looked up once: at most MAX_COUNT lookups.
        m_block_hashes.assign(m_page.rows.size(), uint256{});
        for (size_t i = 0; i < m_page.rows.size(); ++i) {
            const int32_t height = m_page.rows[i].view.key.height;
            if (i > 0 && height == m_page.rows[i - 1].view.key.height) {
                m_block_hashes[i] = m_block_hashes[i - 1];
                continue;
            }
            const CBlockIndex* const index = chain[height];
            if (!index) return false;
            m_block_hashes[i] = index->GetBlockHash();
        }
        if (!NextCursor(m_args, m_check, m_page, v, chain, m_next)) return false;
        m_waiting = WaitingHeight(m_args, m_page, v, chain.Height());
        return true;
    }

    UniValue Answer(const Visibility& v) override
    {
        if (m_check.behind) return BehindAnswer(v, m_check, m_search != nullptr);
        return PageToUniv(v, m_args, m_page, m_block_hashes, m_next, m_waiting, m_search != nullptr);
    }
};

//! What is left of a call's budget for waiting, in whole milliseconds; 0 once it is spent.
int RemainingMs(std::chrono::steady_clock::time_point deadline)
{
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    return int(std::max<int64_t>(left.count(), 0));
}

//! How often a call builds its answer: once, and once more when the chain changed while it read.
static constexpr int MAX_BUILDS{2};

//! One build of an answer by the one-chain rule (see AnswerFromOneChain); none when a check drops it.
Optional<UniValue> BuildOnOneChain(interfaces::OpReturnRecord& record, OneChainSteps& steps)
{
    const VisibilityRef v = record.getVisibility();
    bool read{false};
    {
        LOCK(cs_main);
        read = steps.Start(::ChainActive(), *v);
        // The first tip check: what the call names and what it reads are of one chain.
        if (read && !TipOnActiveChain(*v)) return nullopt;
    }
    if (!read) return steps.Answer(*v);
    const bool read_ok = steps.Read(v);
    if (record.getRemovals() != v->removals) return nullopt;
    if (!read_ok) Throw(Failure::UNREADABLE);
    {
        LOCK(cs_main);
        // The second tip check: all that was read is true of the active chain at this instant.
        if (!TipOnActiveChain(*v)) return nullopt;
        if (!steps.LookUp(::ChainActive(), *v)) return nullopt;
    }
    return steps.Answer(*v);
}

//! What the byte budget of an answer (MAX_ANSWER_BYTES) counts, as the help texts say it.
std::string BudgetHelp()
{
    return strprintf("An answer also ends before it holds more than %d bytes of scripts: the paying script of each "
                     "output, at verbosity 1 and 2 its whole output script (the data is read from it), and at verbosity "
                     "2 its data once more. Its first output is returned whatever its size.", MAX_ANSWER_BYTES);
}

//! Appends `more` to `results`.
void Append(std::vector<RPCResult>& results, const std::vector<RPCResult>& more)
{
    for (const RPCResult& result : more) results.push_back(result);
}

//! The facts of an output in the help: those of a row of a block, and of an output of gettxopreturns.
std::vector<RPCResult> OutputResults()
{
    return {
        {RPCResult::Type::STR_AMOUNT, "value", "The amount this output burns in " + CURRENCY_UNIT + " (normally 0)"},
        {RPCResult::Type::NUM, "script_size", "The size of the output script in bytes"},
        {RPCResult::Type::NUM, "data_size", "The size of the data in bytes"},
        {RPCResult::Type::ARR, "flags", "Facts about the script, any of: \"push_only\", "
            "\"parse_error\", \"empty\", \"utf8\" (the data is well-formed UTF-8), \"multi_push\", "
            "\"number_push\", \"over_83\" (the script is longer than 83 bytes)",
            {
                {RPCResult::Type::STR, "", "A flag"},
            }},
    };
}

//! The data and the script of an output in the help, at verbosity 1 and 2.
std::vector<RPCResult> ScriptResults()
{
    return {
        {RPCResult::Type::STR_HEX, "data", /* optional */ true, "(verbosity 1 and 2) The data: the bytes "
            "of every data push after OP_RETURN, joined; for a script that is not push-only, every byte "
            "after OP_RETURN"},
        {RPCResult::Type::STR_HEX, "script", /* optional */ true, "(verbosity 2) The whole output script"},
    };
}

//! The facts of a transaction in the help, and what paid for it; `pending` and `unavailable` say what these two
//! kinds of payer mean in the call.
std::vector<RPCResult> TxResults(const std::string& pending, const std::string& unavailable)
{
    return {
        {RPCResult::Type::NUM, "inputs", "The number of inputs of the transaction"},
        {RPCResult::Type::NUM, "outputs", "The number of outputs of the transaction"},
        {RPCResult::Type::NUM, "opreturns", "The number of OP_RETURN outputs of the transaction"},
        {RPCResult::Type::NUM, "vsize", "The virtual size of the transaction"},
        {RPCResult::Type::STR_AMOUNT, "fee", /* optional */ true, "The fee of the transaction in " +
            CURRENCY_UNIT + ". Omitted when it is not known, and for a transaction that moves coins "
            "into MWEB, whose fee is partly paid there"},
        {RPCResult::Type::OBJ, "paid_by", "The coin that the first input of the transaction spends. "
            "It says which coins paid, not who wrote the data",
            {
                {RPCResult::Type::STR, "type", "\"script\", \"coinbase\" (new coins), \"hogex\" (the "
                    "transaction is the block's MWEB integrating transaction), \"pending\" (" + pending + ") or "
                    "\"unavailable\" (" + unavailable + ")"},
                {RPCResult::Type::STR, "address", /* optional */ true, "The address of that script, "
                    "when it has one"},
                {RPCResult::Type::STR_HEX, "script", /* optional */ true, strprintf("The script of the spent coin "
                    "(type \"script\" only). Left out when it is longer than %d bytes: gettxopreturns gives it at "
                    "verbosity 2, as the first of its \"prevouts\"", MAX_PAID_BY_SCRIPT)},
                {RPCResult::Type::NUM, "script_size", /* optional */ true, "The size of that script in bytes, when it is "
                    "left out"},
            }},
    };
}

//! Why the payer of a confirmed transaction is "unavailable".
const std::string UNAVAILABLE_CONFIRMED{"the block's undo data was pruned or could not be read"};

//! The fields of a row in the help of the calls that list rows of blocks; `pending` says what "pending" means there.
std::vector<RPCResult> RowResults(const std::string& pending)
{
    std::vector<RPCResult> results{
        {RPCResult::Type::STR_HEX, "txid", "The transaction id"},
        {RPCResult::Type::NUM, "vout", "The output number"},
        {RPCResult::Type::NUM, "height", "The height of the block"},
        {RPCResult::Type::STR_HEX, "blockhash", "The hash of the block"},
        {RPCResult::Type::NUM_TIME, "blocktime", "The block time expressed in " + UNIX_EPOCH_TIME +
            ", as the miner set it"},
        {RPCResult::Type::NUM, "blockindex", "The index of the transaction in the block"},
    };
    Append(results, OutputResults());
    Append(results, TxResults(pending, UNAVAILABLE_CONFIRMED));
    Append(results, ScriptResults());
    return results;
}

//! The text of `next` in the help of the calls that page through rows.
const std::string NEXT_HELP{"The cursor for the next call. Order \"asc\": given whenever a position can be named, also when "
    "\"more\" is false, so that a later call returns what came after; when it is omitted, repeat the call unchanged. "
    "Order \"desc\": given when \"more\" is true, and together with \"waiting\""};

/**
 * The answer of a page in the help of listopreturns and searchopreturns: `rows` described as `rows`, `counts` (the
 * search's) after "waiting", `more` described as `more`, and `next` as NEXT_HELP followed by `next_more`.
 */
RPCResult PageResult(const std::string& rows, const std::vector<RPCResult>& counts, const std::string& more,
                     const std::string& next_more)
{
    const std::string noun{RECORD_NOUN};
    const std::vector<RPCResult> block{
        {RPCResult::Type::NUM, "height", "The block height"},
        {RPCResult::Type::STR_HEX, "hash", "The block hash"},
    };
    std::vector<RPCResult> fields{
        {RPCResult::Type::OBJ, "tip", /* optional */ true, strprintf("The newest block %s has recorded. Outputs "
            "of later blocks are not in this answer. Omitted while it holds no block", noun), block},
        {RPCResult::Type::OBJ, "range", /* optional */ true, "The block heights this answer deals with; omitted when "
            "it deals with none. The last of them in its direction can be dealt with in part: an answer can end inside "
            "a block, and only \"next\" says where",
            {
                {RPCResult::Type::NUM, "from", "The lowest height"},
                {RPCResult::Type::NUM, "to", "The highest height"},
            }},
        {RPCResult::Type::ARR, "rows", rows,
            {
                {RPCResult::Type::OBJ, "", "", RowResults("not looked up yet; never in an answer of order \"asc\"")},
            }},
        {RPCResult::Type::ARR, "gaps", strprintf("Height ranges inside \"range\" whose OP_RETURN outputs are not in "
            "%s; empty when nothing is missing. With order \"asc\" a range is never \"pending\": the answer stops "
            "before it (see \"waiting\"). A range reported here is passed for good, although %s may cover it later "
            "(see \"reason\")", noun, noun),
            {
                {RPCResult::Type::OBJ, "", "",
                    {
                        {RPCResult::Type::NUM, "from", "The first height of the range"},
                        {RPCResult::Type::NUM, "to", "The last height of the range"},
                        {RPCResult::Type::STR, "reason", GapReasonsHelp()},
                    }},
            }},
        {RPCResult::Type::OBJ, "waiting", /* optional */ true, "The answer stops here although the height range is "
            "not finished; \"more\" is false. Call again later with \"next\", or unchanged when there is no \"next\"",
            {
                {RPCResult::Type::STR, "reason", strprintf("\"pending\" (order \"asc\" only): %s has not read the block "
                    "at \"height\" yet, either an older block or one the node has just connected, or has not yet looked "
                    "up the coins its transactions spend. \"node_behind\": this node has not connected the cursor's "
                    "block yet (it is starting, syncing or reindexing); its best block is at \"height\" minus 1", noun)},
                {RPCResult::Type::NUM, "height", "The first height that is not available yet"},
            }},
    };
    Append(fields, counts);
    fields.push_back({RPCResult::Type::BOOL, "more", more});
    fields.push_back({RPCResult::Type::STR_HEX, "next", /* optional */ true, NEXT_HELP + next_more});
    return RPCResult{RPCResult::Type::OBJ, "", "", fields};
}

std::string ListDescription()
{
    const std::string noun{RECORD_NOUN};
    return EXPERIMENTAL +
        strprintf("\nReturns the OP_RETURN outputs of blocks on the active chain, a page at a time, from %s.\n", noun) +
        "The witness commitment of each block's coinbase is not included.\n"
        "Order \"desc\" lists newest first and is meant for pages. Order \"asc\" lists oldest first and is meant for following:\n"
        "it never passes a block that may still be added and never returns an output whose paying coin is still being\n"
        "looked up (see \"waiting\"), so nothing is skipped and nothing it has returned changes later.\n"
        "To follow, call with order \"asc\" and no cursor, then keep calling with the same order and from_height and with\n"
        "the \"next\" of the answer before. from_height and to_height are not part of a cursor; they apply to each call.\n"
        "A cursor names a block. Error -5 means that block is no longer on the active chain. Then go back to a block that\n"
        "you hold whole, by passing its hash as the cursor: a block hash means \"after all of that block\". An answer can\n"
        "end inside a block, so you may hold the newest block you stored outputs of only in part: never pass its hash.\n"
        "Call again with the hash of the newest block you stored below it and, while that also gives -5, with the hash of\n"
        "the next older block you stored. When a call succeeds, drop what you stored above that block and go on from its\n"
        "answer. If none is accepted, drop everything and start again without a cursor. What you dropped is returned\n"
        "again while it is on the active chain, and a transaction that is mined again in another block after a\n"
        "reorganisation is returned with the new block hash.\n"
        "Bytes written by others are returned in hex only. They are untrusted input: decode and show them with care.\n";
}

RPCHelpMan listopreturns()
{
    const std::string noun{RECORD_NOUN};
    return RPCHelpMan{"listopreturns",
        ListDescription(),
        {
            {"order", RPCArg::Type::STR, RPCArg::Optional::NO, "\"asc\" for oldest first, \"desc\" for newest first."},
            {"cursor", RPCArg::Type::STR, /* default */ "\"\"", "The \"next\" of an earlier call with the same order, to "
                "continue after it; or the hash of a block, to continue after that block (order asc) or below it (order "
                "desc). Empty to start at from_height (order asc) or at to_height (order desc)."},
            {"count", RPCArg::Type::NUM, /* default */ strprintf("%d", DEFAULT_COUNT), strprintf("The largest number of "
                "outputs to return, from 1 to %d. ", MAX_COUNT) + BudgetHelp()},
            {"from_height", RPCArg::Type::NUM, /* default */ "0", "The lowest block height to include, from 0 to "
                "2147483647."},
            {"to_height", RPCArg::Type::NUM, /* default */ strprintf("the tip of %s", noun), "The highest block height to "
                "include, from 0 to 2147483647 and not below from_height; a height above the tip counts as the tip."},
            {"verbosity", RPCArg::Type::NUM, /* default */ strprintf("%d", DEFAULT_VERBOSITY), "0 for neither data nor "
                "output script, 1 to add the data in hex, 2 to also add the whole output script in hex"},
        },
        PageResult("The OP_RETURN outputs, in the order asked for", {}, strprintf("true when the call stopped at count, at "
            "the answer size or at %d gaps; call again at once with \"next\"", MAX_ANSWER_GAPS), ""),
        RPCExamples{
            "\nThe 20 newest outputs\n" +
            HelpExampleCli("listopreturns", "desc \"\" 20") +
            "\nFollow from block 1090000 on: the first call, then every later call with the cursor of the answer before\n" +
            HelpExampleCli("listopreturns", "asc \"\" 1000 1090000") +
            HelpExampleCli("listopreturns", "asc \"<next>\" 1000 1090000") +
            "\nEverything after a block\n" +
            HelpExampleCli("listopreturns", "asc \"2818e597cb5da3f0f49a57a9c81a60dea3e9ee0044ec6f6180038b4d27535eca\"") +
            "\nAs a JSON-RPC call\n" +
            HelpExampleRpc("listopreturns", "\"desc\", \"\", 20")
        },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
        {
            const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
            if (!record) Throw(Failure::OFF);
            return ListAnswer(*record, request.params);
        },
    };
}

//! The arguments of searchopreturns: a filter, those of listopreturns, and `maxscan`.
struct SearchArgs {
    OutputFilter filter;
    ListArgs list;
    int maxscan{DEFAULT_MAXSCAN};
};

//! Checks the arguments in the order of their positions, so that a request with several wrong ones gets the error
//! of the first.
SearchArgs ParseSearchArgs(const UniValue& params)
{
    SearchArgs args;
    args.filter = ParseFilter(params[0]);
    args.list.desc = ParseOrder(params[1]);
    args.list.cursor = ParseCursor(params[2], args.list.desc);
    args.list.count = ParseCount(params[3]);
    args.list.heights = ParseHeights(params[4], params[5]);
    args.list.verbosity = ParseVerbosity(params[6]);
    args.maxscan = ParseMaxScan(params[7]);
    return args;
}

std::string SearchDescription()
{
    const std::string noun{RECORD_NOUN};
    const int64_t search_seconds{count_seconds(std::chrono::duration_cast<std::chrono::seconds>(SEARCH_BUDGET))};
    const int64_t wait_seconds{count_seconds(std::chrono::duration_cast<std::chrono::seconds>(WAIT_BUDGET))};
    return EXPERIMENTAL +
        strprintf("\nSearches %s for outputs that match a filter, a page at a time.\n", noun) +
        "The search compares bytes exactly: it does not fold case and knows nothing about characters.\n" +
        strprintf("A call examines at most maxscan outputs and searches for at most %d seconds, after waiting at most %d "
                  "seconds for\n%s; \"more\" and \"next\" say how to go on.\n", search_seconds, wait_seconds, noun) +
        strprintf("At most %d slow calls run at a time: searches, and gettxopreturns calls that wait for the mempool.\n",
                  MAX_SLOW_CALLS) +
        "Order, cursor, heights, \"waiting\" and error -5 work as in listopreturns. To follow, keep the same filter,\n"
        "order \"asc\" and from_height, and use the previous answer's \"next\". Check \"partial\" on every page.\n"
        "A nonzero count means possible matches were skipped. The cursor advances past them. For a full data search,\n"
        "use listopreturns with verbosity 1 from the start of the range and check the returned data locally.\n"
        "Bytes written by others are returned in hex only. They are untrusted input: decode and show them with care.\n";
}

RPCHelpMan searchopreturns()
{
    const std::string noun{RECORD_NOUN};
    const std::vector<RPCArg> flag{
        {"flag", RPCArg::Type::STR, RPCArg::Optional::OMITTED, "A flag name as listopreturns returns it"},
    };
    return RPCHelpMan{"searchopreturns",
        SearchDescription(),
        {
            {"filter", RPCArg::Type::OBJ, RPCArg::Optional::NO, "What to look for. At least one key is needed; an output "
                "must match all keys given.",
                {
                    {"contains", RPCArg::Type::STR_HEX, RPCArg::Optional::OMITTED, strprintf("The data contains these bytes "
                        "(1 to %d bytes)", MAX_NEEDLE_SIZE)},
                    {"prefix", RPCArg::Type::STR_HEX, RPCArg::Optional::OMITTED, strprintf("The data starts with these bytes "
                        "(1 to %d bytes)", MAX_NEEDLE_SIZE)},
                    {"text", RPCArg::Type::STR, RPCArg::Optional::OMITTED, strprintf("The data contains the UTF-8 bytes of "
                        "this text (1 to %d bytes), compared exactly", MAX_NEEDLE_SIZE)},
                    {"paid_by", RPCArg::Type::STR, RPCArg::Optional::OMITTED, strprintf("The first input of the transaction "
                        "spends a coin of this address, or of this script in hex (1 to %d bytes). Not an MWEB address. "
                        "An output whose payer is \"pending\", \"unavailable\", \"coinbase\" or \"hogex\" never matches",
                        MAX_SCRIPT_SIZE)},
                    {"min_data_size", RPCArg::Type::NUM, RPCArg::Optional::OMITTED, strprintf("The data has at least this "
                        "many bytes (0 to %d)", MAX_DATA_SIZE_ARG)},
                    {"max_data_size", RPCArg::Type::NUM, RPCArg::Optional::OMITTED, strprintf("The data has at most this "
                        "many bytes (0 to %d)", MAX_DATA_SIZE_ARG)},
                    {"flags", RPCArg::Type::ARR, RPCArg::Optional::OMITTED,
                        "The output has all of these flags (one or more)", flag},
                    {"not_flags", RPCArg::Type::ARR, RPCArg::Optional::OMITTED,
                        "The output has none of these flags (one or more)", flag},
                },
                "filter"},
            {"order", RPCArg::Type::STR, RPCArg::Optional::NO, "\"asc\" for oldest first, \"desc\" for newest first."},
            {"cursor", RPCArg::Type::STR, /* default */ "\"\"", "The \"next\" of an earlier call with the same order and "
                "filter, to continue after it; or the hash of a block, as in listopreturns."},
            {"count", RPCArg::Type::NUM, /* default */ strprintf("%d", DEFAULT_COUNT), strprintf("The largest number of "
                "matching outputs to return, from 1 to %d. ", MAX_COUNT) + BudgetHelp()},
            {"from_height", RPCArg::Type::NUM, /* default */ "0", "The lowest block height to search, from 0 to 2147483647."},
            {"to_height", RPCArg::Type::NUM, /* default */ strprintf("the tip of %s", noun), "The highest block height to "
                "search, from 0 to 2147483647 and not below from_height; a height above the tip counts as the tip."},
            {"verbosity", RPCArg::Type::NUM, /* default */ strprintf("%d", DEFAULT_VERBOSITY), "0 for neither data nor "
                "output script, 1 to add the data in hex, 2 to also add the whole output script in hex"},
            {"maxscan", RPCArg::Type::NUM, /* default */ strprintf("%d", DEFAULT_MAXSCAN), strprintf("The largest number "
                "of outputs to examine in this call, from 1 to %d.", MAX_MAXSCAN)},
        },
        PageResult("The matching OP_RETURN outputs, in the order asked for",
            {
                {RPCResult::Type::NUM, "scanned", "The number of outputs this call examined"},
                {RPCResult::Type::NUM, "partial", strprintf("The number of examined outputs that are not returned although "
                    "they might match: only the data in the first %d bytes of a script is searched, and their data goes "
                    "on after them", SEARCHED_SCRIPT_BYTES)},
            },
            strprintf("true when the call stopped at count, at maxscan, at the answer size, at %d gaps or at its time "
                "limit; call again at once with \"next\"", MAX_ANSWER_GAPS),
            ". It names the last output examined, matching or not, so a call that found no match moves it on too: "
            "whenever \"more\" is true, \"next\" is past the cursor given. An answer that does not move past its cursor "
            "has \"more\" false: the search has reached the end of its heights, or \"waiting\" says what it waits for"),
        RPCExamples{
            "\nThe newest outputs whose data contains the text \"hello\"\n" +
            HelpExampleCli("searchopreturns", "'{\"text\":\"hello\"}' desc") +
            "\nOutputs paid by an address, oldest first\n" +
            HelpExampleCli("searchopreturns", "'{\"paid_by\":\"" + EXAMPLE_ADDRESS[0] + "\"}' asc") +
            "\nThe newest output whose data starts with {\"p\": (7b2270223a in hex), as a token inscription does\n" +
            HelpExampleCli("searchopreturns", "'{\"prefix\":\"7b2270223a\"}' desc \"\" 1") +
            "\nAs a JSON-RPC call\n" +
            HelpExampleRpc("searchopreturns", "{\"prefix\":\"7b2270223a\"}, \"desc\"")
        },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
        {
            const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
            if (!record) Throw(Failure::OFF);
            // The node's interruption point, which throws once the rpc server stops; none without the node's context
            // (a call of a unit test).
            static const std::function<void()> NONE{[] {}};
            const std::function<void()>& interruption_point =
                request.context.Has<NodeContext>() ? request.context.Get<NodeContext>().rpc_interruption_point : NONE;
            return SearchAnswer(*record, request.params, interruption_point);
        },
    };
}

//! The arguments of getblockopreturns, checked in the order of their positions.
struct BlockArgs {
    uint256 hash;
    int verbosity{DEFAULT_VERBOSITY};
};

BlockArgs ParseBlockArgs(const UniValue& params)
{
    BlockArgs args;
    args.hash = ParseHash(params[0], Failure::BLOCK_HASH);
    args.verbosity = ParseVerbosity(params[1]);
    return args;
}

//! Why a snapshot does not show the rows of a height that it does not show, as gaps name it. A height above its tip
//! is not read yet.
GapKind HiddenReason(const Visibility& v, int32_t height)
{
    if (height > v.live_tip) return GapKind::PENDING;
    return FindStretch(v, height, /* desc */ false, height).gap;
}

//! A proof that a block's transactions with rows are in it, in the format of gettxoutproof: the block's header and
//! the partial merkle tree the index keeps, as a CMerkleBlock with gettxoutproof's stream flags.
std::string ProofHex(const CBlockHeader& header, CPartialMerkleTree tree)
{
    CMerkleBlock merkle_block;
    merkle_block.header = header;
    merkle_block.txn = std::move(tree);
    CDataStream stream(SER_NETWORK, PROTOCOL_VERSION | SERIALIZE_TRANSACTION_NO_WITNESS | SERIALIZE_NO_MWEB);
    stream << merkle_block;
    return HexStr(stream);
}

/**
 * The steps of getblockopreturns under the one-chain rule (AnswerFromOneChain): the block is found in the block
 * index in the first hold of cs_main, its entry and its rows are read between the holds, and the second hold finds
 * the block still the active chain's block at its height. The rows are read as listopreturns reads one height in
 * order "asc", but with the rows whose paying coin is still being looked up: the call shows the block as it is now.
 */
class BlockSteps final : public OneChainSteps
{
    interfaces::OpReturnRecord& m_record;
    const BlockArgs& m_args;
    // What one build found. Start forgets it.
    int32_t m_height{0};
    CBlockHeader m_header;
    uint32_t m_ntx{0};
    bool m_recorded{false};
    GapKind m_reason{GapKind::PENDING}; //!< while not recorded
    BlockView m_block;                  //!< nrows 0 for a block without rows, which has no entry in the index
    Page m_page;
    int32_t m_confirmations{0};

public:
    BlockSteps(interfaces::OpReturnRecord& record, const BlockArgs& args) : m_record{record}, m_args{args} {}

    bool Start(const CChain& chain, const Visibility& v) override EXCLUSIVE_LOCKS_REQUIRED(cs_main)
    {
        m_recorded = false;
        m_block = BlockView{};
        m_page = Page{};
        const CBlockIndex* const index = LookupBlockIndex(m_args.hash);
        if (!index) Throw(Failure::BLOCK_NOT_FOUND);
        if (!chain.Contains(index)) Throw(Failure::BLOCK_NOT_ACTIVE);
        m_height = index->nHeight;
        m_header = index->GetBlockHeader();
        m_ntx = index->nTx;
        return true;
    }

    bool Read(const VisibilityRef& v) override
    {
        m_recorded = v->IsVisible(m_height);
        if (!m_recorded) {
            m_reason = HiddenReason(*v, m_height);
            return true;
        }
        const ReadResult entry = m_record.readBlock(m_height, m_block, v);
        if (entry == ReadResult::FAILED) return false;
        // A height the snapshot shows without an entry: the block has no rows.
        if (entry == ReadResult::NOT_FOUND) return true;
        ListArgs args;
        args.count = MAX_COUNT;
        args.heights = {m_height, true, m_height};
        args.verbosity = m_args.verbosity;
        args.final_rows_only = false;
        m_page = PageReader(m_record, v, args, WholeBlockDone(m_height - 1, false), m_height, m_height).Read();
        // The entry and the rows are read with one snapshot, so they agree, unless the index is damaged.
        return !m_page.read_failed && m_block.hash == m_args.hash && m_page.rows.size() <= m_block.nrows &&
               (m_page.more || m_page.rows.size() == m_block.nrows);
    }

    bool LookUp(const CChain& chain, const Visibility& v) override EXCLUSIVE_LOCKS_REQUIRED(cs_main)
    {
        const CBlockIndex* const index = chain[m_height];
        if (!index || index->GetBlockHash() != m_args.hash) return false;
        m_confirmations = chain.Height() - m_height + 1;
        return true;
    }

    UniValue Answer(const Visibility& v) override
    {
        UniValue answer(UniValue::VOBJ);
        answer.pushKV("hash", m_args.hash.GetHex());
        answer.pushKV("height", m_height);
        answer.pushKV("time", m_header.GetBlockTime());
        answer.pushKV("confirmations", m_confirmations);
        answer.pushKV("nTx", uint64_t(m_ntx));
        answer.pushKV("recorded", m_recorded);
        if (m_recorded) {
            answer.pushKV("opreturns", uint64_t(m_block.nrows));
        } else {
            answer.pushKV("reason", GapKindName(m_reason));
        }
        // Each row's script is let go of once the row is written, as listopreturns does.
        UniValue rows(UniValue::VARR);
        for (PageRow& row : m_page.rows) {
            rows.push_back(RowToUniv(row.view, m_args.hash, m_args.verbosity, row.script));
            std::vector<unsigned char>().swap(row.script);
        }
        answer.pushKV("rows", rows);
        // Exact, from the entry: a block of exactly MAX_COUNT rows has no more.
        const bool more = !m_page.rows.empty() && m_page.rows.size() < m_block.nrows;
        answer.pushKV("more", more);
        if (more) answer.pushKV("next", EncodeCursor(Cursor{false, m_height, m_page.rows.back().view.key.n, m_args.hash}));
        if (m_args.verbosity >= 2 && m_block.nrows > 0) answer.pushKV("proof", ProofHex(m_header, std::move(m_block.proof)));
        return answer;
    }
};

//! The reasons of a block the index does not hold, as getblockopreturns explains them: the reasons of gaps, said of
//! one block.
std::string BlockReasonHelp()
{
    return strprintf("\"pruned\" (the block was deleted before %s read it; -reindex downloads it again), "
                     "\"trimmed\" (removed to stay under %s), "
                     "\"unreadable\" (the block could not be read from disk; tried again at the next start), "
                     "\"skipped\" (left unread because %s tracks too many separate ranges; read after a restart) or "
                     "\"pending\" (%s has not read the block yet)",
                     RECORD_NOUN, OptionName(Option::MAX_SIZE), RECORD_NOUN, RECORD_NOUN);
}

RPCHelpMan getblockopreturns()
{
    const std::string noun{RECORD_NOUN};
    return RPCHelpMan{"getblockopreturns",
        EXPERIMENTAL +
        strprintf("\nReturns the OP_RETURN outputs of one block on the active chain from %s.\n", noun) +
        strprintf("It works for a block this node has pruned, when %s recorded it first.\n", noun) +
        "The witness commitment of the block's coinbase is not included.\n"
        "Bytes written by others are returned in hex only. They are untrusted input: decode and show them with care.\n",
        {
            {"blockhash", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "The hash of the block"},
            {"verbosity", RPCArg::Type::NUM, /* default */ strprintf("%d", DEFAULT_VERBOSITY), "0 for neither data nor "
                "output script, 1 to add the data in hex, 2 to also add the whole output script in hex, and a proof"},
        },
        RPCResult{RPCResult::Type::OBJ, "", "",
            {
                {RPCResult::Type::STR_HEX, "hash", "The block hash"},
                {RPCResult::Type::NUM, "height", "The block height"},
                {RPCResult::Type::NUM_TIME, "time", "The block time expressed in " + UNIX_EPOCH_TIME + ", as the miner set it"},
                {RPCResult::Type::NUM, "confirmations", "The number of confirmations"},
                {RPCResult::Type::NUM, "nTx", "The number of transactions in the block"},
                {RPCResult::Type::BOOL, "recorded", strprintf("Whether %s covers this block. When false, \"rows\" is empty "
                    "and says nothing about the block", noun)},
                {RPCResult::Type::STR, "reason", /* optional */ true, "Only when \"recorded\" is false, why: " + BlockReasonHelp()},
                {RPCResult::Type::NUM, "opreturns", /* optional */ true, "Only when \"recorded\" is true: the number of "
                    "OP_RETURN outputs of the block"},
                {RPCResult::Type::ARR, "rows", strprintf("The outputs in block order, at most %d. ", MAX_COUNT) + BudgetHelp(),
                    {
                        {RPCResult::Type::OBJ, "", "", RowResults("not looked up yet")},
                    }},
                {RPCResult::Type::BOOL, "more", "true when the block has more outputs than \"rows\" holds"},
                {RPCResult::Type::STR_HEX, "next", /* optional */ true, "Only when \"more\" is true: a cursor for "
                    "listopreturns with order \"asc\" that continues after the last row. Pass from_height and to_height "
                    "equal to \"height\" to stay in this block"},
                {RPCResult::Type::STR_HEX, "proof", /* optional */ true, strprintf("(verbosity 2, and only when the block "
                    "has outputs in %s) A proof, in the format of gettxoutproof, that the transactions of the block's "
                    "OP_RETURN outputs, also those after \"rows\" when \"more\" is true, are in the block. verifytxoutproof "
                    "accepts it", noun)},
            }},
        RPCExamples{
            HelpExampleCli("getblockopreturns", "\"2818e597cb5da3f0f49a57a9c81a60dea3e9ee0044ec6f6180038b4d27535eca\"") +
            HelpExampleRpc("getblockopreturns", "\"2818e597cb5da3f0f49a57a9c81a60dea3e9ee0044ec6f6180038b4d27535eca\", 2")
        },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
        {
            const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
            if (!record) Throw(Failure::OFF);
            return BlockAnswer(*record, request.params);
        },
    };
}

//! The arguments of gettxopreturns, checked in the order of their positions.
struct TxArgs {
    uint256 txid;
    int verbosity{DEFAULT_VERBOSITY};
};

TxArgs ParseTxArgs(const UniValue& params)
{
    TxArgs args;
    args.txid = ParseHash(params[0], Failure::TXID);
    args.verbosity = ParseVerbosity(params[1]);
    return args;
}

//! The bytes of the spent coins' scripts longer than SPENT_SCRIPT_INLINE_SIZE that a read of a transaction may take
//! in all: at verbosity 2, which lists the coins, MAX_ANSWER_BYTES; below, enough for the first input's coin, which
//! pays (a coin with a longer script than MAX_SCRIPT_SIZE cannot be spent).
size_t SpentScriptBudget(int verbosity)
{
    return verbosity >= 2 ? MAX_ANSWER_BYTES : size_t(MAX_SCRIPT_SIZE);
}

//! Whether a read gave the whole script of every output, as gettxopreturns asks for: the facts of its rows and the
//! transaction's hex are made from them.
bool WholeScripts(const TxView& view)
{
    return std::all_of(view.vout.begin(), view.vout.end(), [](const TxOutView& out) { return out.script.size() == out.script_size; });
}

//! Where a confirmed transaction is on the active chain.
struct TxPlace {
    int32_t height{0};
    uint256 block_hash;
    int32_t confirmations{0};
};

//! What paid for a transaction, from its first input, as the index writes it into the brief of a row.
TxBrief PaidBy(const TxView& view)
{
    TxBrief brief;
    if (view.tx_flags & TX_COINBASE) {
        brief.paid_by_kind = PaidByKind::COINBASE;
    } else if (view.tx_flags & TX_HOGEX) {
        brief.paid_by_kind = PaidByKind::HOGEX;
    } else if (!view.vin.empty()) {
        const TxInView& first = view.vin[0];
        switch (first.spent_state) {
        case SpentState::KNOWN:
            // Read whole: SpentScriptBudget leaves room for the first input's coin.
            brief.paid_by_kind = PaidByKind::SCRIPT;
            brief.paid_by = first.spent.out.scriptPubKey;
            break;
        case SpentState::UNAVAILABLE: brief.paid_by_kind = PaidByKind::UNAVAILABLE; break;
        case SpentState::NONE: brief.paid_by_kind = PaidByKind::COINBASE; break;
        case SpentState::PENDING: break;
        }
    }
    return brief;
}

//! The coin an input spends, as `prevouts` lists it.
UniValue PrevoutToUniv(const TxInView& in)
{
    UniValue entry(UniValue::VOBJ);
    switch (in.spent_state) {
    case SpentState::KNOWN: {
        const CScript& script = in.spent.out.scriptPubKey;
        entry.pushKV("state", "known");
        entry.pushKV("value", ValueFromAmount(in.spent.out.nValue));
        // A script the read left out for its budget is longer than any script that has an address.
        if (script.size() == in.spent_script_size) {
            PushAddress(entry, script);
            entry.pushKV("script", HexStr(script));
        }
        entry.pushKV("script_size", uint64_t(in.spent_script_size));
        // A coin that an unconfirmed transaction made has no block yet: the mempool gives it the height MEMPOOL_HEIGHT,
        // which is no block's, so the field is left out.
        if (in.spent.nHeight != MEMPOOL_HEIGHT) entry.pushKV("height", uint64_t(in.spent.nHeight));
        entry.pushKV("coinbase", bool(in.spent.fCoinBase));
        return entry;
    }
    case SpentState::UNAVAILABLE: entry.pushKV("state", "unavailable"); return entry;
    case SpentState::NONE: entry.pushKV("state", "none"); return entry;
    case SpentState::PENDING: break;
    }
    entry.pushKV("state", "pending");
    return entry;
}

/**
 * The OP_RETURN outputs of a transaction, as gettxopreturns lists them: in output order, at most MAX_COUNT, and while
 * they hold at most MAX_ANSWER_BYTES of scripts counted as listopreturns counts them, with `bytes` already counted
 * (the paying script); the first whatever its size. The facts of each are made from its whole script, as the index
 * makes them. Sets `more` when outputs are left out.
 */
UniValue TxRowsToUniv(const TxView& view, int verbosity, size_t bytes, bool& more)
{
    UniValue rows(UniValue::VARR);
    more = false;
    for (size_t n = 0; n < view.vout.size(); ++n) {
        const TxOutView& out = view.vout[n];
        if (!out.is_row) continue;
        if (rows.size() >= size_t(MAX_COUNT)) {
            more = true;
            break;
        }
        const ParsedScript parsed = ParseOpReturn(out.script, verbosity >= 1 ? PARSE_DATA : PARSE_FACTS);
        const size_t row_bytes = (verbosity >= 1 ? size_t(out.script_size) : 0) + (verbosity >= 2 ? parsed.data_size : 0);
        if (!rows.empty() && bytes + row_bytes > MAX_ANSWER_BYTES) {
            more = true;
            break;
        }
        bytes += row_bytes;
        UniValue row(UniValue::VOBJ);
        row.pushKV("vout", uint64_t(n));
        row.pushKV("value", ValueFromAmount(out.value));
        row.pushKV("script_size", uint64_t(out.script_size));
        row.pushKV("data_size", uint64_t(parsed.data_size));
        row.pushKV("flags", FlagsToUniv(parsed.flags));
        if (verbosity >= 1) row.pushKV("data", HexStr(parsed.data));
        if (verbosity >= 2) row.pushKV("script", HexStr(out.script));
        rows.push_back(std::move(row));
    }
    return rows;
}

//! The transaction in the form whose hash is its txid: without witnesses and without its MWEB part. Throws
//! Failure::TX_DAMAGED when what was read does not hash to the txid.
std::string TxHex(const TxView& view)
{
    CMutableTransaction rebuilt;
    if (!view.ToMutableTransaction(rebuilt)) Throw(Failure::TX_DAMAGED);
    const CTransaction tx(rebuilt);
    if (tx.GetHash() != view.txid) Throw(Failure::TX_DAMAGED);
    return EncodeHexTx(tx, SERIALIZE_TRANSACTION_NO_WITNESS | SERIALIZE_NO_MWEB);
}

//! The answer of gettxopreturns for a transaction: confirmed at `place`, or unconfirmed without one.
UniValue TxViewToUniv(const TxView& view, int verbosity, const Optional<TxPlace>& place)
{
    UniValue answer(UniValue::VOBJ);
    answer.pushKV("txid", view.txid.GetHex());
    answer.pushKV("confirmations", place ? place->confirmations : 0);
    if (place) {
        answer.pushKV("height", place->height);
        answer.pushKV("blockhash", place->block_hash.GetHex());
        answer.pushKV("blocktime", uint64_t(view.block_time));
        answer.pushKV("blockindex", uint64_t(view.key.txpos));
    }
    // The version is four bytes that the consensus rules read as an unsigned number, kept signed in memory: written
    // as getrawtransaction and decoderawtransaction write it, so that a version above 2147483647 is not negative.
    answer.pushKV("version", static_cast<int64_t>(static_cast<uint32_t>(view.version)));
    answer.pushKV("locktime", uint64_t(view.locktime));
    answer.pushKV("size", uint64_t(view.size));
    answer.pushKV("weight", uint64_t(view.weight));
    answer.pushKV("coinbase", (view.tx_flags & TX_COINBASE) != 0);
    answer.pushKV("hogex", (view.tx_flags & TX_HOGEX) != 0);
    answer.pushKV("pegin", (view.tx_flags & TX_HAS_PEGIN) != 0);
    answer.pushKV("inputs", uint64_t(view.vin.size()));
    answer.pushKV("outputs", uint64_t(view.vout.size()));
    answer.pushKV("opreturns", uint64_t(std::count_if(view.vout.begin(), view.vout.end(), [](const TxOutView& out) { return out.is_row; })));
    answer.pushKV("vsize", uint64_t(view.vsize));
    // As in a row: a transaction that moves coins into MWEB pays part of its fee there.
    if (view.fee >= 0 && !(view.tx_flags & TX_HAS_PEGIN)) answer.pushKV("fee", ValueFromAmount(view.fee));
    const TxBrief paid_by = PaidBy(view);
    answer.pushKV("paid_by", PaidByToUniv(paid_by));
    bool more{false};
    answer.pushKV("rows", TxRowsToUniv(view, verbosity, PaidByBytes(paid_by), more));
    answer.pushKV("more", more);
    if (verbosity >= 2) {
        answer.pushKV("hex", TxHex(view));
        UniValue prevouts(UniValue::VARR);
        for (size_t i = 0; i < view.vin.size() && i < MAX_PREVOUTS; ++i) prevouts.push_back(PrevoutToUniv(view.vin[i]));
        answer.pushKV("prevouts", prevouts);
    }
    return answer;
}

/**
 * The steps of gettxopreturns under the one-chain rule (AnswerFromOneChain): there is nothing to check before the
 * read; the transaction is looked up by its txid and read between the holds, and the second hold takes the hash of
 * its block and the number of confirmations. A transaction the index does not hold gets no answer here (null).
 */
class TxSteps final : public OneChainSteps
{
    interfaces::OpReturnRecord& m_record;
    const TxArgs& m_args;
    // What one build found. Start forgets it, but for the snapshot.
    VisibilityRef m_snapshot; //!< of the last read, for the check of an answer that found nothing
    bool m_found{false};
    TxView m_view;
    Optional<TxPlace> m_place;

public:
    TxSteps(interfaces::OpReturnRecord& record, const TxArgs& args) : m_record{record}, m_args{args} {}

    //! The snapshot the last build read with.
    const VisibilityRef& Snapshot() const { return m_snapshot; }

    bool Start(const CChain& chain, const Visibility& v) override EXCLUSIVE_LOCKS_REQUIRED(cs_main)
    {
        m_found = false;
        m_view = TxView{};
        m_place = nullopt;
        return true;
    }

    bool Read(const VisibilityRef& v) override
    {
        m_snapshot = v;
        TxKey key;
        const ReadResult where = m_record.findTransaction(m_args.txid, key, v);
        if (where == ReadResult::NOT_FOUND) return true;
        // Found by its txid but then not read whole, or read as another transaction: the index is damaged.
        m_found = where == ReadResult::FOUND &&
                  m_record.readTransaction(key, MAX_OUTPUT_SCRIPT_SIZE, SpentScriptBudget(m_args.verbosity), m_view, v) == ReadResult::FOUND &&
                  m_view.txid == m_args.txid && WholeScripts(m_view);
        return m_found;
    }

    bool LookUp(const CChain& chain, const Visibility& v) override EXCLUSIVE_LOCKS_REQUIRED(cs_main)
    {
        if (!m_found) return true;
        const CBlockIndex* const index = chain[m_view.key.height];
        if (!index) return false;
        m_place = TxPlace{m_view.key.height, index->GetBlockHash(), chain.Height() - m_view.key.height + 1};
        return true;
    }

    UniValue Answer(const Visibility& v) override
    {
        if (!m_found) return NullUniValue;
        return TxViewToUniv(m_view, m_args.verbosity, m_place);
    }
};

//! The slow calls running now; at most MAX_SLOW_CALLS.
std::atomic<int> g_slow_calls{0};

//! One of the MAX_SLOW_CALLS slots, held while the object lives. Throws Failure::SLOW_CALLS at once when none is free.
class SlowSlot
{
public:
    SlowSlot()
    {
        int running = g_slow_calls.load();
        do {
            if (running >= MAX_SLOW_CALLS) Throw(Failure::SLOW_CALLS);
        } while (!g_slow_calls.compare_exchange_weak(running, running + 1));
    }
    ~SlowSlot() { --g_slow_calls; }
    SlowSlot(const SlowSlot&) = delete;
    SlowSlot& operator=(const SlowSlot&) = delete;
};

/**
 * The unconfirmed transaction with this txid, from the node's mempool through the index's list of unconfirmed
 * outputs; none when the mempool does not hold it or it has no OP_RETURN output. Holds a slow slot while it waits, at
 * most `wait`; when the wait runs out it withdraws the request, by releasing its handle, and throws
 * Failure::MEMPOOL_TIMEOUT.
 */
Optional<TxView> AskMempool(interfaces::OpReturnRecord& record, const TxArgs& args, std::chrono::milliseconds wait)
{
    const SlowSlot slot;
    // The answer comes on the index's thread for unconfirmed outputs. `done` only hands it on, through a promise that
    // it owns a share of, so that it stays safe to call after this call has given up.
    auto promise = std::make_shared<std::promise<std::pair<bool, TxView>>>();
    std::future<std::pair<bool, TxView>> reply = promise->get_future();
    std::unique_ptr<interfaces::Handler> request = record.requestMempoolTransaction(
        args.txid, MAX_OUTPUT_SCRIPT_SIZE, SpentScriptBudget(args.verbosity),
        [promise](bool found, TxView view) { promise->set_value({found, std::move(view)}); });
    if (reply.wait_for(wait) != std::future_status::ready) {
        request.reset();
        Throw(Failure::MEMPOOL_TIMEOUT);
    }
    std::pair<bool, TxView> answer = reply.get();
    if (!answer.first) return nullopt;
    return std::move(answer.second);
}

//! Whether the snapshot's tip is the active chain's tip: with no height left to read, it has then read every block.
bool AtActiveTip(const Visibility& v) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    const CBlockIndex* const tip = ::ChainActive().Tip();
    return tip && v.live_tip == tip->nHeight && v.live_tip_hash == tip->GetBlockHash();
}

//! Whether the snapshot leaves no height below its tip that the index will still read on its own: in this run
//! ("pending") or at its next start ("unreadable", "skipped"; a reason this program does not know reads as
//! "pending"). Only "pruned" heights (their blocks were deleted; -reindex fetches them again) and "trimmed" ones
//! (removed for the size limit) may be left: the index does not read those again on its own, so a "not found"
//! with them is as complete as this node can give. One pass over at most MAX_GAP_RANGES + 1 gaps.
bool NothingLeftToRead(const Visibility& v)
{
    const std::vector<AnswerGap> gaps = SnapshotGaps(v);
    return std::all_of(gaps.begin(), gaps.end(), [](const AnswerGap& gap) {
        return gap.kind == GapKind::PRUNED || gap.kind == GapKind::TRIMMED;
    });
}

std::string TxDescription()
{
    const std::string noun{RECORD_NOUN};
    return EXPERIMENTAL +
        strprintf("\nReturns one transaction that has OP_RETURN outputs, with those outputs, from %s\n", noun) +
        "or, while it is unconfirmed, from this node's mempool.\n"
        "It needs no -txindex and works for a transaction in a block this node has pruned.\n"
        "The witness commitment of a coinbase is not included and not counted; a coinbase without other OP_RETURN\n"
        "outputs is not found.\n" +
        strprintf("A transaction in a block %s has not read is not found. While the gaps of getopreturninfo hold\n", noun) +
        strprintf("a \"pending\", \"unreadable\" or \"skipped\" range (blocks %s reads on its own, now or at its next\n", noun) +
        strprintf("start) or %s is not at the node's best block, the error message adds that %s\n", noun, noun) +
        "has not read every block yet. A \"pruned\" or \"trimmed\" range does not count: it is not read again on its own.\n" +
        strprintf("While the list of unconfirmed OP_RETURN outputs (%s) is off, only %s is searched.\n",
                  OptionName(Option::MEMPOOL), noun) +
        "Bytes written by others are returned in hex only. They are untrusted input: decode and show them with care.\n";
}

RPCHelpMan gettxopreturns()
{
    std::vector<RPCResult> results{
        {RPCResult::Type::STR_HEX, "txid", "The transaction id"},
        {RPCResult::Type::NUM, "confirmations", "The number of confirmations; 0 while the transaction is unconfirmed"},
        {RPCResult::Type::NUM, "height", /* optional */ true, "The height of the block (confirmed only)"},
        {RPCResult::Type::STR_HEX, "blockhash", /* optional */ true, "The hash of the block (confirmed only)"},
        {RPCResult::Type::NUM_TIME, "blocktime", /* optional */ true, "The block time expressed in " + UNIX_EPOCH_TIME +
            ", as the miner set it (confirmed only)"},
        {RPCResult::Type::NUM, "blockindex", /* optional */ true, "The index of the transaction in the block (confirmed only)"},
        {RPCResult::Type::NUM, "version", "The version"},
        {RPCResult::Type::NUM, "locktime", "The lock time"},
        {RPCResult::Type::NUM, "size", "The serialized transaction size"},
        {RPCResult::Type::NUM, "weight", "The transaction's weight"},
        {RPCResult::Type::BOOL, "coinbase", "Whether this is a coinbase transaction"},
        {RPCResult::Type::BOOL, "hogex", "Whether this is the block's MWEB integrating transaction (HogEx). Its first "
            "input spends the HogEx output of the block before, and its outputs after the first are peg-outs"},
        {RPCResult::Type::BOOL, "pegin", "Whether an output of the transaction moves coins into MWEB (a peg-in)"},
    };
    Append(results, TxResults("not looked up yet", UNAVAILABLE_CONFIRMED + "; for an unconfirmed transaction, the node "
                                                    "does not have the coin"));
    std::vector<RPCResult> row{{RPCResult::Type::NUM, "vout", "The output number"}};
    Append(row, OutputResults());
    Append(row, ScriptResults());
    Append(results, {
        {RPCResult::Type::ARR, "rows", strprintf("The OP_RETURN outputs of the transaction in output order, at most %d. "
            "The rows also end before the bytes they count would pass %d: the paying script, once; at verbosity 1 and 2 "
            "the whole output script of each output (the data is read from it); at verbosity 2 its data once more. "
            "The first output is returned whatever its size.", MAX_COUNT, MAX_ANSWER_BYTES),
            {
                {RPCResult::Type::OBJ, "", "", row},
            }},
        {RPCResult::Type::BOOL, "more", "true when the transaction has more OP_RETURN outputs than \"rows\" holds. "
            "listopreturns with from_height and to_height equal to \"height\" returns the outputs of the whole block, "
            "these among them"},
        {RPCResult::Type::STR_HEX, "hex", /* optional */ true, "(verbosity 2) The transaction without witness and MWEB "
            "data. Its hash is the txid; decoderawtransaction decodes it"},
        {RPCResult::Type::ARR, "prevouts", /* optional */ true, strprintf("(verbosity 2) The coins the inputs spend, in "
            "input order, for at most the first %d inputs", MAX_PREVOUTS),
            {
                {RPCResult::Type::OBJ, "", "",
                    {
                        {RPCResult::Type::STR, "state", "\"known\", \"pending\" (not looked up yet), \"unavailable\" ("
                            + UNAVAILABLE_CONFIRMED + "; for an unconfirmed transaction, the node does not have the coin) "
                            "or \"none\" (a coinbase input)"},
                        {RPCResult::Type::STR_AMOUNT, "value", /* optional */ true, "The value of the coin in " +
                            CURRENCY_UNIT + " (known only)"},
                        {RPCResult::Type::STR, "address", /* optional */ true, "The address of the coin's script, when it "
                            "has one (known only)"},
                        {RPCResult::Type::STR_HEX, "script", /* optional */ true, strprintf("The script of the coin (known "
                            "only). Scripts longer than %d bytes are given, in input order, while they come to at most %d "
                            "bytes in all; after that they are left out (see script_size)", SPENT_SCRIPT_INLINE_SIZE,
                            MAX_ANSWER_BYTES)},
                        {RPCResult::Type::NUM, "script_size", /* optional */ true, "The size of the coin's script in bytes, "
                            "also when the script is left out (known only)"},
                        {RPCResult::Type::NUM, "height", /* optional */ true, "The height of the block that created the "
                            "coin (known only; absent when an unconfirmed transaction created the coin)"},
                        {RPCResult::Type::BOOL, "coinbase", /* optional */ true, "Whether a coinbase transaction created "
                            "the coin (known only)"},
                    }},
            }},
    });
    return RPCHelpMan{"gettxopreturns",
        TxDescription(),
        {
            {"txid", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "The transaction id"},
            {"verbosity", RPCArg::Type::NUM, /* default */ strprintf("%d", DEFAULT_VERBOSITY), "0 for neither data nor "
                "output script, 1 to add the data in hex, 2 to also add the whole output script in hex, the transaction "
                "in hex and the coins it spends"},
        },
        RPCResult{RPCResult::Type::OBJ, "", "", results},
        RPCExamples{
            HelpExampleCli("gettxopreturns", "\"b738799e786e333d6bae6ee5fb1486234927a79b79b3753d3bab67b83e9999e1\"") +
            HelpExampleRpc("gettxopreturns", "\"b738799e786e333d6bae6ee5fb1486234927a79b79b3753d3bab67b83e9999e1\", 2")
        },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
        {
            const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
            if (!record) Throw(Failure::OFF);
            return TxAnswer(*record, request.params);
        },
    };
}

//! The arguments of getmempoolopreturns, checked in the order of their positions.
struct MempoolArgs {
    uint64_t since{0};
    int count{DEFAULT_COUNT};
    int verbosity{DEFAULT_VERBOSITY};
};

MempoolArgs ParseMempoolArgs(const UniValue& params)
{
    MempoolArgs args;
    args.since = ParseSince(params[0]);
    args.count = ParseCount(params[1]);
    args.verbosity = ParseVerbosity(params[2]);
    return args;
}

//! The name of a removal's reason in answers and help texts.
const char* RemovalReasonName(MempoolRemovalReason reason)
{
    switch (reason) {
    case MempoolRemovalReason::CONFIRMED: return "confirmed";
    case MempoolRemovalReason::MINED: return "mined";
    case MempoolRemovalReason::REPLACED: return "replaced";
    case MempoolRemovalReason::CONFLICT: return "conflict";
    case MempoolRemovalReason::EXPIRED: return "expired";
    case MempoolRemovalReason::SIZE_LIMIT: return "sizelimit";
    case MempoolRemovalReason::REORG: return "reorg";
    case MempoolRemovalReason::FULL: return "full";
    case MempoolRemovalReason::GONE: return "gone";
    }
    // The list publishes no other value. Should one come, the reason that claims least: it left, and no more is known.
    return "gone";
}

//! A removal as getmempoolopreturns writes it.
UniValue RemovalToUniv(const MempoolRemoval& removal)
{
    UniValue entry(UniValue::VOBJ);
    entry.pushKV("txid", removal.txid.GetHex());
    entry.pushKV("sequence", removal.sequence);
    entry.pushKV("reason", RemovalReasonName(removal.reason));
    if (removal.reason == MempoolRemovalReason::CONFIRMED || removal.reason == MempoolRemovalReason::MINED) {
        entry.pushKV("blockhash", removal.block_hash.GetHex());
    }
    return entry;
}

//! The bytes of scripts an output adds to an answer of getmempoolopreturns, counted before hex as listopreturns counts
//! them, from what the list keeps: the paying script, which every row repeats; from verbosity 1 on the kept script,
//! from which the data is taken; at verbosity 2 the data once more, counted as the whole script's data but at most the
//! kept bytes (the data of a head is never longer than the head).
size_t MempoolOutputBytes(const MempoolEntry& entry, const MempoolOutput& output, int verbosity)
{
    const size_t kept = output.script_prefix.size();
    return PaidByBytes(entry.tx) + (verbosity >= 1 ? kept : 0) + (verbosity >= 2 ? std::min<size_t>(output.data_size, kept) : 0);
}

//! The changes one answer of getmempoolopreturns takes from a snapshot of the list, which they point into.
struct MempoolChanges {
    std::vector<const MempoolEntry*> entries;    //!< in sequence order
    std::vector<const MempoolRemoval*> removals; //!< in sequence order
    uint64_t next{0}; //!< every change up to it is taken: the last one taken, or the snapshot's last change
    bool more{false}; //!< changes after `next` are left for the next call
};

/**
 * Takes the changes of `snapshot` after `args.since`, which the snapshot can bring up to date (no `resync`): its entries
 * and its removals with a higher sequence number, in sequence order; no removal for `since` 0, as a client that holds
 * nothing has nothing to remove. An entry is taken with all its outputs.
 *
 * For `since` 0 every entry is taken, whatever `args.count` and MAX_ANSWER_BYTES say: the answer is the whole list,
 * which the list's caps bound, and the client stands at the list's last change after it. A cut answer would leave the
 * client at the sequence number of the entry it ended with, and that number can lie below the removals the list still
 * remembers: the next call would answer `resync`, and the client would read from 0 again, for ever.
 *
 * After a `since` above 0 the changes end before an entry that would take the answer above `args.count` outputs or
 * MAX_ANSWER_BYTES of scripts, unless no entry is taken yet (so that every answer goes on), and before a removal past
 * MAX_ANSWER_REMOVALS.
 */
MempoolChanges TakeChanges(const MempoolSnapshot& snapshot, const MempoolArgs& args)
{
    const bool whole_list = args.since == 0;
    // The snapshot keeps its entries in the order the list first saw them; a changed entry is made anew in its place.
    std::vector<const MempoolEntry*> changed;
    for (const std::shared_ptr<const MempoolEntry>& entry : snapshot.entries) {
        if (entry->sequence > args.since) changed.push_back(entry.get());
    }
    std::sort(changed.begin(), changed.end(), [](const MempoolEntry* a, const MempoolEntry* b) { return a->sequence < b->sequence; });
    // The removals are kept oldest first.
    const std::vector<MempoolRemoval>& removals = *snapshot.removals;
    auto removal = whole_list ? removals.end() :
        std::upper_bound(removals.begin(), removals.end(), args.since,
                         [](uint64_t since, const MempoolRemoval& r) { return since < r.sequence; });

    MempoolChanges taken;
    taken.next = args.since;
    size_t outputs{0};
    size_t bytes{0};
    auto entry = changed.begin();
    while (entry != changed.end() || removal != removals.end()) {
        if (removal == removals.end() || (entry != changed.end() && (*entry)->sequence < removal->sequence)) {
            const MempoolEntry& e = **entry;
            size_t entry_bytes{0};
            for (const MempoolOutput& output : e.outputs) entry_bytes += MempoolOutputBytes(e, output, args.verbosity);
            if (!whole_list && !taken.entries.empty() &&
                (outputs + e.outputs.size() > size_t(args.count) || bytes + entry_bytes > MAX_ANSWER_BYTES)) {
                break;
            }
            outputs += e.outputs.size();
            bytes += entry_bytes;
            taken.entries.push_back(&e);
            taken.next = e.sequence;
            ++entry;
        } else {
            if (taken.removals.size() >= MAX_ANSWER_REMOVALS) break;
            taken.removals.push_back(&*removal);
            taken.next = removal->sequence;
            ++removal;
        }
    }
    taken.more = entry != changed.end() || removal != removals.end();
    // Every change is taken: the answer is complete up to the snapshot's last change, also when that is a change the
    // answer does not show (an entry changed again, a removal left out for since 0).
    if (!taken.more) taken.next = snapshot.sequence;
    return taken;
}

//! The answer of getmempoolopreturns from one snapshot of the list.
UniValue MempoolSnapshotToUniv(const MempoolSnapshot& snapshot, const MempoolArgs& args)
{
    // A since that this snapshot cannot bring up to date: removals after it may be forgotten, or it is above every
    // change of this epoch (a number of another epoch, or one the node never gave). The client starts again from 0.
    const bool resync = args.since > 0 && (args.since < snapshot.forgotten_up_to || args.since > snapshot.sequence);
    MempoolChanges taken;
    if (resync) {
        taken.more = snapshot.sequence > 0;
    } else {
        taken = TakeChanges(snapshot, args);
    }
    UniValue answer(UniValue::VOBJ);
    answer.pushKV("epoch", strprintf("%016x", snapshot.epoch));
    answer.pushKV("resync", resync);
    answer.pushKV("transactions", uint64_t(snapshot.entries.size()));
    answer.pushKV("dropped", snapshot.dropped);
    UniValue rows(UniValue::VARR);
    for (const MempoolEntry* entry : taken.entries) {
        for (const MempoolOutput& output : entry->outputs) rows.push_back(MempoolRowToUniv(*entry, output, args.verbosity));
    }
    answer.pushKV("rows", rows);
    UniValue removed(UniValue::VARR);
    for (const MempoolRemoval* removal : taken.removals) removed.push_back(RemovalToUniv(*removal));
    answer.pushKV("removed", removed);
    answer.pushKV("more", taken.more);
    answer.pushKV("next", taken.next);
    return answer;
}

std::string MempoolDescription()
{
    const std::string noun{RECORD_NOUN};
    return EXPERIMENTAL +
        strprintf("\nReturns the unconfirmed OP_RETURN outputs that this node keeps in memory (%s), as a list of changes:\n",
                  OptionName(Option::MEMPOOL)) +
        "every transaction added or changed after the sequence number \"since\", oldest change first, and every transaction\n"
        "that left the list after it. With since 0 it returns the whole list in one answer, without removals.\n"
        "A transaction is returned again, with a new sequence number, when its paying coin or fee becomes known, when a\n"
        "block holds it (\"confirming\"), and when that block leaves the chain again (\"unconfirmed\"): keep one entry per\n"
        "txid and vout.\n"
        "To follow the list, call with since 0 (the whole list), then with the \"next\" of the answer before: at once while\n"
        "\"more\" is true, otherwise after a second. A notification of -zmqpubsequence may bring the next call forward, but\n" +
        strprintf("does not replace the timer: the list shows a change up to %d ms after it, and a fee or payer that becomes known,\n",
                  count_milliseconds(MEMPOOL_INTERVAL)) +
        "\"full\", \"confirmed\", \"mined\" and \"gone\" come without one. Apply an answer's removals before its rows: a\n"
        "transaction that left and came back has a row with a higher sequence number than its removal. An answer to\n"
        "since 0 is always complete and starts your copy of the list, whatever its \"epoch\". Forget what you hold and call\n"
        "with since 0 only when an answer to a since above 0 has \"resync\" true or another \"epoch\" than the answer before.\n" +
        strprintf("A transaction that a block holds leaves the list as \"confirmed\" once %s has recorded the block:\n", noun) +
        "listopreturns then has its outputs, with the same txid and vout, under \"blockhash\".\n" +
        strprintf("The list keeps up to %d transactions, %d OP_RETURN outputs and %d MiB of scripts, and up to %d transactions,\n",
                  MEMPOOL_MAX_TXS, MEMPOOL_MAX_OUTPUTS, MEMPOOL_MAX_BYTES >> 20, MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN) +
        strprintf("%d outputs and %d MiB more while new ones wait for their coins to be looked up. After each look-up the\n",
                  MEMPOOL_MAX_NEW_OUTPUTS, MEMPOOL_MAX_NEW_BYTES >> 20) +
        "transactions that pay the lowest fee rates leave a full list (\"full\"), one whose fee is not known first and one\n" +
        strprintf("that a block already holds last. While %d wait for their look-up, a further arrival is kept by its txid only,\n",
                  MEMPOOL_MAX_NEW) +
        strprintf("up to %d of them, and taken when there is room; an arrival beyond that, or one that would take the list above\n",
                  MEMPOOL_MAX_LATER) +
        "its limits, is not taken, whatever it pays. \"dropped\" counts those that left as \"full\" and those not taken;\n"
        "listopreturns has their outputs once they are mined.\n" +
        strprintf("It keeps the first %d bytes of each script; gettxopreturns returns the whole transaction.\n", SCRIPT_HEAD_SIZE) +
        strprintf("It answers whatever the state of %s, also while that has failed.\n", noun) +
        "Bytes written by others are returned in hex only. They are untrusted input: decode and show them with care.\n";
}

RPCHelpMan getmempoolopreturns()
{
    const std::string noun{RECORD_NOUN};
    std::vector<RPCResult> row{
        {RPCResult::Type::STR_HEX, "txid", "The transaction id"},
        {RPCResult::Type::NUM, "vout", "The output number"},
        {RPCResult::Type::NUM, "sequence", "The sequence number of the transaction's last change"},
        {RPCResult::Type::NUM_TIME, "time", "When this node's mempool took the transaction, expressed in " + UNIX_EPOCH_TIME +
            "; a mempool saved at shutdown keeps it. Until the coins of the transaction are looked up it can be a little "
            "later: when the list first saw the transaction"},
        {RPCResult::Type::STR, "state", strprintf("\"unconfirmed\", or \"confirming\" while a block of the active chain holds "
            "the transaction: until it leaves the list as \"confirmed\" or \"mined\" (about %d seconds after the block came "
            "at the latest) or the block leaves the chain. Its outputs can be in listopreturns already while it is confirming",
            count_seconds(MEMPOOL_CONFIRM_WAIT))},
        {RPCResult::Type::NUM, "height", /* optional */ true, "The height of that block (confirming only)"},
        {RPCResult::Type::STR_HEX, "blockhash", /* optional */ true, "The hash of that block (confirming only)"},
        {RPCResult::Type::BOOL, "pegin", "Whether an output of the transaction moves coins into MWEB (a peg-in)"},
        {RPCResult::Type::BOOL, "truncated", strprintf("true when the script is longer than %d bytes; \"data\" and \"script\" "
            "then hold only what its first %d bytes give. gettxopreturns returns all of it", SCRIPT_HEAD_SIZE, SCRIPT_HEAD_SIZE)},
    };
    Append(row, OutputResults());
    Append(row, TxResults("not looked up yet; the row comes again when it is. It stays so for a transaction that a "
                          "block held before its look-up, when that block leaves the chain while the transaction is "
                          "confirming: gettxopreturns gives its payer and fee", "the node does not have the coin"));
    Append(row, {
        {RPCResult::Type::STR_HEX, "data", /* optional */ true, strprintf("(verbosity 1 and 2) The data: the bytes of every "
            "data push after OP_RETURN, joined; for a script that is not push-only, every byte after OP_RETURN. Only what "
            "the first %d script bytes give when \"truncated\" is true", SCRIPT_HEAD_SIZE)},
        {RPCResult::Type::STR_HEX, "script", /* optional */ true, strprintf("(verbosity 2) The output script, or its first "
            "%d bytes when \"truncated\" is true", SCRIPT_HEAD_SIZE)},
    });
    return RPCHelpMan{"getmempoolopreturns",
        MempoolDescription(),
        {
            {"since", RPCArg::Type::NUM, /* default */ "0", strprintf("Return the changes with a sequence number above this "
                "one: the \"next\" of an earlier call in the same epoch, or 0 for the whole list. From 0 to %d.", MAX_SINCE)},
            {"count", RPCArg::Type::NUM, /* default */ strprintf("%d", DEFAULT_COUNT), strprintf("The largest number of "
                "outputs to return, from 1 to %d. The outputs of one transaction are never split: an answer ends before a "
                "transaction that would take it above count or above %d bytes of scripts (the paying script of each "
                "output, at verbosity 1 and 2 its kept script, from which the data is taken, and at verbosity 2 its data "
                "once more), and holds its first transaction whatever its number of outputs and size. An answer also ends "
                "at %d removals. These limits do not apply to since 0: that answer holds the whole list, up to %d "
                "outputs and %d MiB of kept scripts, which verbosity 1 writes once in hex and verbosity 2 twice. Call with "
                "since 0 at verbosity 0 for a small first answer, and use gettxopreturns for the data of a transaction.",
                MAX_COUNT, MAX_ANSWER_BYTES, MAX_ANSWER_REMOVALS, MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS,
                (MEMPOOL_MAX_BYTES + MEMPOOL_MAX_NEW_BYTES) >> 20)},
            {"verbosity", RPCArg::Type::NUM, /* default */ strprintf("%d", DEFAULT_VERBOSITY), strprintf("0 for neither data "
                "nor output script, 1 to add the data in hex, 2 to also add the output script in hex; both are taken from "
                "the first %d bytes of the script", SCRIPT_HEAD_SIZE)},
        },
        RPCResult{RPCResult::Type::OBJ, "", "",
            {
                {RPCResult::Type::STR_HEX, "epoch", "16 hex digits, chosen anew whenever the list starts again (at node "
                    "start, or when it is switched off and on). Sequence numbers of different epochs cannot be compared: "
                    "forget what you hold and call with since 0"},
                {RPCResult::Type::BOOL, "resync", strprintf("true when \"since\" is older than the removals the list "
                    "remembers (the last %d) or newer than its last change: transactions may have left that this answer "
                    "cannot name. It then holds no change, \"next\" is 0, and \"more\" is true when the list has changed "
                    "since it started, so whenever it holds anything: forget what you hold and call with since 0",
                    MEMPOOL_REMOVALS_KEPT)},
                {RPCResult::Type::NUM, "transactions", "The number of transactions in the list"},
                {RPCResult::Type::NUM, "dropped", "The number of transactions that left the list because it was full, or "
                    "that it did not take because it was full, since the list started"},
                {RPCResult::Type::ARR, "rows", "The outputs of the transactions added or changed after \"since\", oldest "
                    "change first, each transaction's outputs in output order",
                    {
                        {RPCResult::Type::OBJ, "", "", row},
                    }},
                {RPCResult::Type::ARR, "removed", "The transactions that left the list after \"since\", oldest first. Always "
                    "empty when since is 0",
                    {
                        {RPCResult::Type::OBJ, "", "",
                            {
                                {RPCResult::Type::STR_HEX, "txid", "The transaction id"},
                                {RPCResult::Type::NUM, "sequence", "The sequence number of the removal"},
                                {RPCResult::Type::STR, "reason", strprintf("\"confirmed\" (%s has recorded the block "
                                    "\"blockhash\"; listopreturns has the outputs), \"mined\" (the block \"blockhash\" holds "
                                    "it, but %s had not recorded that block %d seconds later: it is off, failed, paused or "
                                    "behind), \"replaced\" (a transaction that spends the same coins replaced it), "
                                    "\"conflict\" (a confirmed transaction spends the same coins), \"expired\" (it was in the "
                                    "mempool for too long), \"sizelimit\" (the mempool was full), \"reorg\" (no longer valid "
                                    "after a reorganisation), \"full\" (this list was full) or \"gone\" (no longer in the "
                                    "mempool, and no event said why)", noun, noun, count_seconds(MEMPOOL_CONFIRM_WAIT))},
                                {RPCResult::Type::STR_HEX, "blockhash", /* optional */ true, "The hash of the block that "
                                    "holds it (reasons \"confirmed\" and \"mined\" only)"},
                            }},
                    }},
                {RPCResult::Type::BOOL, "more", "true when changes after \"next\" remain; call again at once. Always false "
                    "when since is 0"},
                {RPCResult::Type::NUM, "next", "The sequence number to pass as \"since\" in the next call. Every change up to "
                    "it is in this answer"},
            }},
        RPCExamples{
            HelpExampleCli("getmempoolopreturns", "") +
            HelpExampleCli("getmempoolopreturns", "1203 500 0") +
            HelpExampleRpc("getmempoolopreturns", "1203, 500, 0")
        },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
        {
            const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
            // Without the index there is no list either (a test, or a node shutting down).
            if (!record) Throw(Failure::MEMPOOL_OFF);
            return MempoolAnswer(*record, request.params);
        },
    };
}

} // namespace

UniValue AnswerFromOneChain(interfaces::OpReturnRecord& record, OneChainSteps& steps,
                            std::chrono::steady_clock::time_point deadline)
{
    // A client woken by a new block may ask before the index has written it.
    record.waitForTip(RemainingMs(deadline));
    for (int build = 0; build < MAX_BUILDS; ++build) {
        if (build > 0) {
            // The chain changed while the call read, and the index has not followed yet: wait for it with what is
            // left of the budget (a stalled index costs no further wait), then build the answer once more.
            record.waitForTip(RemainingMs(deadline));
            CheckReadable(record.getStatus().state);
        }
        if (Optional<UniValue> answer = BuildOnOneChain(record, steps)) return std::move(*answer);
    }
    Throw(Failure::CHAIN_CHANGED);
}

UniValue ListAnswer(interfaces::OpReturnRecord& record, const UniValue& params, std::chrono::milliseconds wait_budget)
{
    const auto deadline = std::chrono::steady_clock::now() + wait_budget;
    CheckReadable(record.getStatus().state);
    const ListArgs args = ParseListArgs(params);
    ListSteps steps(record, args);
    return AnswerFromOneChain(record, steps, deadline);
}

UniValue SearchAnswer(interfaces::OpReturnRecord& record, const UniValue& params,
                      const std::function<void()>& interruption_point, std::chrono::milliseconds wait_budget,
                      std::chrono::milliseconds search_budget, const SearchClock& now)
{
    const auto deadline = std::chrono::steady_clock::now() + wait_budget;
    CheckReadable(record.getStatus().state);
    const SearchArgs args = ParseSearchArgs(params);
    // From here to its answer the search holds a slot of the slow calls, its waits for the index included. A request
    // that is not valid takes none, and gets its own error whatever else runs.
    const SlowSlot slot;
    Search search{args.filter, size_t(args.maxscan), search_budget, now, interruption_point};
    ListSteps steps(record, args.list, &search);
    return AnswerFromOneChain(record, steps, deadline);
}

UniValue BlockAnswer(interfaces::OpReturnRecord& record, const UniValue& params, std::chrono::milliseconds wait_budget)
{
    const auto deadline = std::chrono::steady_clock::now() + wait_budget;
    CheckReadable(record.getStatus().state);
    const BlockArgs args = ParseBlockArgs(params);
    BlockSteps steps(record, args);
    return AnswerFromOneChain(record, steps, deadline);
}

UniValue TxAnswer(interfaces::OpReturnRecord& record, const UniValue& params, std::chrono::milliseconds wait_budget,
                  std::chrono::milliseconds mempool_wait)
{
    const auto deadline = std::chrono::steady_clock::now() + wait_budget;
    CheckReadable(record.getStatus().state);
    const TxArgs args = ParseTxArgs(params);
    TxSteps steps(record, args);
    UniValue answer = AnswerFromOneChain(record, steps, deadline);
    if (!answer.isNull()) return answer;
    // Not in the index. The mempool is asked only while the list of unconfirmed outputs is kept.
    if (record.getMempoolSnapshot()) {
        if (const Optional<TxView> view = AskMempool(record, args, mempool_wait)) {
            if (!WholeScripts(*view)) Throw(Failure::UNREADABLE);
            return TxViewToUniv(*view, args.verbosity, nullopt);
        }
    }
    // Found nowhere. The answer is complete only when the index had read, at one instant, every block of the active
    // chain that it will read on its own: its snapshot has no height left to read, and, after the mempool was asked,
    // its tip is still the active chain's tip (a block that took the transaction from the mempool meanwhile would be
    // newer).
    const Visibility& v = *steps.Snapshot();
    const bool complete = NothingLeftToRead(v) && WITH_LOCK(cs_main, return AtActiveTip(v));
    Throw(complete ? Failure::TX_NOT_FOUND : Failure::TX_NOT_FOUND_YET);
}

int SlowCallsRunning()
{
    return g_slow_calls.load();
}

UniValue MempoolAnswer(interfaces::OpReturnRecord& record, const UniValue& params)
{
    // The list does not depend on the index's state: it answers while the index is off, paused or failed. One
    // snapshot for the whole answer; it is let go of when the answer is made.
    const MempoolSnapshotRef snapshot = record.getMempoolSnapshot();
    if (!snapshot) Throw(Failure::MEMPOOL_OFF);
    const MempoolArgs args = ParseMempoolArgs(params);
    return MempoolSnapshotToUniv(*snapshot, args);
}

} // namespace rpc
} // namespace opreturn

void RegisterOpReturnRPCCommands(CRPCTable& table)
{
// clang-format off
static const CRPCCommand commands[] =
{ //  category              name                      actor (function)         argNames
  //  --------------------- ------------------------  -----------------------  ----------
    { "blockchain",         "getopreturninfo",        &opreturn::rpc::getopreturninfo, {} },
    { "blockchain",         "listopreturns",          &opreturn::rpc::listopreturns, {"order","cursor","count","from_height","to_height","verbosity"} },
    { "blockchain",         "searchopreturns",        &opreturn::rpc::searchopreturns, {"filter","order","cursor","count","from_height","to_height","verbosity","maxscan"} },
    { "blockchain",         "getblockopreturns",      &opreturn::rpc::getblockopreturns, {"blockhash","verbosity"} },
    { "blockchain",         "gettxopreturns",         &opreturn::rpc::gettxopreturns, {"txid","verbosity"} },
    { "blockchain",         "getmempoolopreturns",    &opreturn::rpc::getmempoolopreturns, {"since","count","verbosity"} },
};
// clang-format on
    for (const auto& c : commands) {
        table.appendCommand(c.name, &c);
    }
}
