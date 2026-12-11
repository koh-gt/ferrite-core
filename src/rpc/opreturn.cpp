// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The OP_RETURN index's rpc calls. What the file is for, and its thread, lock and safety rules: rpc/opreturn.h.

#include <rpc/opreturn.h>

#include <interfaces/opreturn.h>
#include <opreturn/coverage.h>
#include <opreturn/names.h>
#include <opreturn/registry.h>
#include <rpc/protocol.h>
#include <rpc/server.h>
#include <rpc/util.h>
#include <tinyformat.h>
#include <univalue.h>
#include <util/strencodings.h>

#include <algorithm>
#include <array>
#include <memory>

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
                    "getblockchaininfo"},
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
                    "the blocks on disk; omitted when nothing is left to read", noun)},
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
    // Made once, from the index's noun (opreturn/names.h), in the order of Failure.
    static const std::array<FailureText, 7> TEXTS{{
        {RPC_INVALID_PARAMETER, "order must be \"asc\" or \"desc\""},
        {RPC_INVALID_PARAMETER, strprintf("count must be a whole number from 1 to %d", MAX_COUNT)},
        {RPC_INVALID_PARAMETER, strprintf("from_height and to_height must be whole numbers from 0 to %d, and "
                                          "from_height must not be above to_height", MAX_HEIGHT_ARG)},
        {RPC_INVALID_PARAMETER, "verbosity must be 0, 1 or 2"},
        {RPC_MISC_ERROR, strprintf("%s is off", NounAtStart())},
        {RPC_MISC_ERROR, strprintf("%s is starting, try again", NounAtStart())},
        {RPC_MISC_ERROR, strprintf("%s has failed, see getopreturninfo", NounAtStart())},
    }};
    return TEXTS.at(size_t(failure));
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

std::vector<AnswerGap> SnapshotGaps(const Visibility& visibility)
{
    std::vector<AnswerGap> gaps;
    if (visibility.live_tip < 0) return gaps;
    // The index's own gaps leave out the heights below its floor, which it removed for the size limit.
    if (visibility.floor > 0) gaps.push_back({0, std::min(visibility.floor - 1, visibility.live_tip), GapKind::TRIMMED});
    if (!visibility.gaps) return gaps;
    for (const GapRange& gap : *visibility.gaps) {
        // A reason this program does not know reads as the cautious one: not read yet.
        const GapKind kind = gap.reason == GapReason::PRUNED     ? GapKind::PRUNED :
                             gap.reason == GapReason::UNREADABLE ? GapKind::UNREADABLE :
                             gap.reason == GapReason::SKIPPED    ? GapKind::SKIPPED :
                                                                   GapKind::PENDING;
        gaps.push_back({gap.lo, gap.hi, kind});
    }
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

} // namespace rpc
} // namespace opreturn

void RegisterOpReturnRPCCommands(CRPCTable& table)
{
// clang-format off
static const CRPCCommand commands[] =
{ //  category              name                      actor (function)         argNames
  //  --------------------- ------------------------  -----------------------  ----------
    { "blockchain",         "getopreturninfo",        &opreturn::rpc::getopreturninfo, {} },
};
// clang-format on
    for (const auto& c : commands) {
        table.appendCommand(c.name, &c);
    }
}
