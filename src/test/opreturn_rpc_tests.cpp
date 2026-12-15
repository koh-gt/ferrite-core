// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/**
 * The tests of the OP_RETURN index's rpc calls (src/rpc/opreturn.h): what each call answers in each state of the
 * index, the checks of the arguments and their constant errors, and that nothing a caller or a stranger wrote leaves
 * the node except as hex; for listopreturns also its pages in both orders, its bounds and limits, its gaps, its
 * cursors against the node's chain, the rule that an answer is true of one chain, and a follower that works as the
 * call's help says, through each case of following. The index is opreturn::test::FakeRecord (test/util/opreturn.h),
 * which a case sets to the state it needs, one step at a time; the calls read it through interfaces::OpReturnRecord,
 * as they read the real index. Nothing here depends on time: the fake index never waits.
 */

#include <rpc/opreturn.h>

#include <chain.h>
#include <chainparams.h>
#include <consensus/validation.h>
#include <crypto/common.h>
#include <fs.h>
#include <interfaces/opreturn.h>
#include <miner.h>
#include <opreturn/coverage.h>
#include <opreturn/cursor.h>
#include <opreturn/format.h>
#include <opreturn/names.h>
#include <opreturn/options.h>
#include <opreturn/record.h>
#include <opreturn/script.h>
#include <pow.h>
#include <rpc/protocol.h>
#include <rpc/request.h>
#include <rpc/server.h>
#include <script/interpreter.h>
#include <script/script.h>
#include <sync.h>
#include <test/util/opreturn.h>
#include <test/util/setup_common.h>
#include <txmempool.h>
#include <univalue.h>
#include <util/ref.h>
#include <util/strencodings.h>
#include <util/string.h>
#include <validation.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

using namespace opreturn;
using namespace opreturn::rpc;
using opreturn::test::FakeRecord;

namespace {

//! What a call threw: the code and the message of the rpc error, or {0, ""} when it threw none.
struct Thrown {
    int code{0};
    std::string message;
};

Thrown Catch(const std::function<void()>& call)
{
    try {
        call();
    } catch (const UniValue& error) {
        return {find_value(error, "code").get_int(), find_value(error, "message").get_str()};
    }
    return {};
}

//! Whether a text holds only the bytes 0x20 to 0x7e.
bool IsPrintableAscii(const std::string& text)
{
    for (const unsigned char c : text) {
        if (c < 0x20 || c > 0x7e) return false;
    }
    return true;
}

//! An answer as the rpc server writes it; checks that it is printable ASCII and reads back to the same value.
std::string WriteChecked(const UniValue& answer)
{
    const std::string text = answer.write();
    BOOST_CHECK_MESSAGE(IsPrintableAscii(text), text);
    UniValue read;
    BOOST_CHECK(read.read(text));
    BOOST_CHECK_EQUAL(read.write(), text);
    return text;
}

//! A JSON number as a client writes it, from its text.
UniValue Number(const std::string& text)
{
    UniValue value;
    BOOST_REQUIRE_MESSAGE(value.read("[" + text + "]") && value.size() == 1, text);
    return value[0];
}

//! Values of every JSON type that no numeric or text argument accepts, and hostile text.
std::vector<UniValue> WrongShapes()
{
    std::vector<UniValue> values;
    values.emplace_back(true);
    values.emplace_back(false);
    values.emplace_back(UniValue::VARR);
    values.emplace_back(UniValue::VOBJ);
    values.emplace_back("");
    values.emplace_back("1");
    values.emplace_back("asc ");
    values.emplace_back("ASC");
    values.emplace_back(std::string("a\0c", 3));
    for (const opreturn::test::HostileSample& sample : opreturn::test::HostileCorpus()) {
        values.emplace_back(std::string(sample.bytes.begin(), sample.bytes.end()));
    }
    values.emplace_back(std::string(100000, 'x'));
    return values;
}

//! Numbers no whole-number argument accepts: fractions, exponents, and values beyond any int64.
std::vector<UniValue> WrongNumbers()
{
    std::vector<UniValue> values;
    for (const char* text : {"1.0", "0.5", "1e2", "1E2", "-0.0", "1e-1", "9223372036854775808", "-9223372036854775809",
                             "99999999999999999999999999"}) {
        values.push_back(Number(text));
    }
    return values;
}

//! A status whose node facts say that the node has told the index its best block.
void NodeAt(FakeRecord& record, int32_t height, const uint256& hash, bool initial_download = false)
{
    record.EditStatus([&](RecordStatus& status) {
        status.node_known = true;
        status.node_tip = height;
        status.node_tip_hash = hash;
        status.initial_download = initial_download;
    });
}

//! The heights of a list of gaps as answers list them, with their reasons, as text: "lo-hi reason, ...".
std::string GapsText(const UniValue& gaps)
{
    std::string text;
    for (size_t i = 0; i < gaps.size(); ++i) {
        if (!text.empty()) text += ", ";
        text += strprintf("%d-%d %s", gaps[i]["from"].get_int(), gaps[i]["to"].get_int(), gaps[i]["reason"].get_str());
    }
    return text;
}

struct RpcSetup : public BasicTestingSetup {
    RpcSetup()
    {
        if (RPCIsInWarmup(nullptr)) SetRPCWarmupFinished();
    }
};

} // namespace

BOOST_FIXTURE_TEST_SUITE(opreturn_rpc_tests, RpcSetup)

BOOST_AUTO_TEST_CASE(registration)
{
    // The calls are registered by one function, which the index's chain client calls; in the category "blockchain",
    // so that help prints no heading of its own. The help is the constant text of the call, in 7-bit ASCII, begins
    // with the EXPERIMENTAL line, and names the index and its option with the names of opreturn/names.h.
    CRPCTable table;
    std::vector<std::string> expected = table.listCommands();
    RegisterOpReturnRPCCommands(table);
    expected.push_back("getopreturninfo");
    expected.push_back("listopreturns");
    expected.push_back("getblockopreturns");
    std::vector<std::string> listed = table.listCommands();
    std::sort(expected.begin(), expected.end());
    std::sort(listed.begin(), listed.end());
    BOOST_CHECK(listed == expected);

    const util::Ref context;
    JSONRPCRequest request(context);
    request.strMethod = "getopreturninfo";
    request.fHelp = true;
    const Thrown help = Catch([&] { table.execute(request); });
    BOOST_CHECK_EQUAL(help.code, RPC_MISC_ERROR);
    BOOST_CHECK(help.message.rfind("getopreturninfo\n\nEXPERIMENTAL warning: this call may be removed or changed in future releases.\n\n"
                                   "Returns the state of the OP_RETURN index (-opreturnindex).\n", 0) == 0);
    BOOST_CHECK(help.message.find(std::string("Returns the state of ") + RECORD_NOUN + " (" + OptionName(Option::INDEX) + ")") != std::string::npos);
    // A client waits for "synced", so the help says that only a running index is synced.
    BOOST_CHECK(help.message.find("true only while the state is \"running\"") != std::string::npos);
    // Which states a node program shows, and when the optional counters are given.
    BOOST_CHECK(help.message.find("\"paused_low_disk\" (nothing is written until disk space returns), \"failed\", and only in "
                                  "ferrite-qt-fext") != std::string::npos);
    BOOST_CHECK(help.message.find("covers; omitted while it covers none") != std::string::npos);
    BOOST_CHECK(help.message.find("(only while \"enabled\" is true, as the fields below)") != std::string::npos);
    for (const char c : help.message) BOOST_CHECK(c == '\n' || (c >= 0x20 && c <= 0x7e));
    // No option of an old name: "-fext" only in the name of the program ferrite-qt-fext.
    const std::string program{"ferrite-qt-fext"};
    std::string without_program = help.message;
    for (size_t at; (at = without_program.find(program)) != std::string::npos;) without_program.erase(at, program.size());
    BOOST_CHECK(without_program.find("-fext") == std::string::npos);
    BOOST_CHECK(help.message.find("the record") == std::string::npos);
    BOOST_CHECK(help.message.find("OP_RETURN record") == std::string::npos);

    // listopreturns: its help line and the line of the index's noun, and the same rules for its text.
    request.strMethod = "listopreturns";
    const Thrown list_help = Catch([&] { table.execute(request); });
    BOOST_CHECK(list_help.message.rfind("listopreturns \"order\" ( \"cursor\" count from_height to_height verbosity )\n\n"
                                        "EXPERIMENTAL warning: this call may be removed or changed in future releases.\n\n"
                                        "Returns the OP_RETURN outputs of blocks on the active chain, a page at a time, from the OP_RETURN index.\n", 0) == 0);
    for (const char c : list_help.message) BOOST_CHECK(c == '\n' || (c >= 0x20 && c <= 0x7e));
    BOOST_CHECK(list_help.message.find("-fext") == std::string::npos);
    BOOST_CHECK(list_help.message.find("the record") == std::string::npos);
    BOOST_CHECK(list_help.message.find("default=the tip of the OP_RETURN index") != std::string::npos);
    // The promises a client builds on: what the byte budget counts, and why a payer can be unavailable (its rows are
    // final then, and stay so).
    BOOST_CHECK(list_help.message.find("An answer also ends before it holds more than 1048576 bytes of scripts: the paying "
                                       "script of each output, at verbosity 1 and 2 its whole output script (the data is "
                                       "read from it), and at verbosity 2 its data once more.") != std::string::npos);
    BOOST_CHECK(list_help.message.find("\"unavailable\" (the block's undo data was pruned or could not be read)") != std::string::npos);
    // The range of the heights, and a to_height above the tip.
    BOOST_CHECK(list_help.message.find("from 0 to 2147483647 and not below from_height; a height above the tip counts as the "
                                       "tip.") != std::string::npos);

    // getblockopreturns: its help line and the line of the index's noun, and the same rules for its text.
    request.strMethod = "getblockopreturns";
    const Thrown block_help = Catch([&] { table.execute(request); });
    BOOST_CHECK(block_help.message.rfind("getblockopreturns \"blockhash\" ( verbosity )\n\n"
                                         "EXPERIMENTAL warning: this call may be removed or changed in future releases.\n\n"
                                         "Returns the OP_RETURN outputs of one block on the active chain from the OP_RETURN index.\n", 0) == 0);
    for (const char c : block_help.message) BOOST_CHECK(c == '\n' || (c >= 0x20 && c <= 0x7e));
    BOOST_CHECK(block_help.message.find("-fext") == std::string::npos);
    BOOST_CHECK(block_help.message.find("the record") == std::string::npos);
    BOOST_CHECK(block_help.message.find("OP_RETURN record") == std::string::npos);
    // The same budget as listopreturns, and its "pending" payers are returned.
    BOOST_CHECK(block_help.message.find("at most 1000. An answer also ends before it holds more than 1048576 bytes of scripts") != std::string::npos);
    BOOST_CHECK(block_help.message.find("\"pending\" (not looked up yet) or") != std::string::npos);
    // The reason of one block, and what the proof covers.
    BOOST_CHECK(block_help.message.find("\"pruned\" (the block was deleted before the OP_RETURN index read it;") != std::string::npos);
    BOOST_CHECK(block_help.message.find("OP_RETURN outputs, also those after \"rows\" when \"more\" is true, are in the block") != std::string::npos);
    request.strMethod = "getopreturninfo";

    // A call with an argument, which it does not take, gets the help as its error, as every call of the tree.
    request.fHelp = false;
    request.params = UniValue(UniValue::VARR);
    request.params.push_back("<script>alert(1)</script>");
    const Thrown extra = Catch([&] { table.execute(request); });
    BOOST_CHECK_EQUAL(extra.code, RPC_MISC_ERROR);
    BOOST_CHECK_EQUAL(extra.message, help.message);
}

BOOST_AUTO_TEST_CASE(info_states)
{
    // Every state of the index has its name, and only a failed index says why it failed, with the name of each
    // reason. getopreturninfo answers in every state: it is how a client learns why the other calls refuse.
    FakeRecord record;
    const std::vector<std::pair<State, std::string>> states{
        {State::OFF, "off"}, {State::OPENING, "opening"}, {State::RUNNING, "running"}, {State::BACKFILLING, "backfilling"},
        {State::PAUSED_LOW_DISK, "paused_low_disk"}, {State::STOPPING, "stopping"}, {State::STOPPED, "stopped"}};
    for (const auto& state : states) {
        record.SetState(state.first);
        // The fake reports BACKFILLING only while a gap is pending, as the index does.
        if (state.first == State::BACKFILLING) record.Show({{5, 9}}, -1, 9);
        if (state.first == State::RUNNING) record.Show({{0, 9}}, -1, 9);
        const UniValue answer = InfoAnswer(record);
        BOOST_CHECK_EQUAL(answer["state"].get_str(), state.second);
        BOOST_CHECK(!answer.exists("error"));
        WriteChecked(answer);
    }
    const std::vector<std::pair<FailReason, std::string>> reasons{
        {FailReason::OPEN_FAILED, "open_failed"}, {FailReason::NEWER_FORMAT, "newer_format"}, {FailReason::OTHER_CHAIN, "other_chain"},
        {FailReason::WRITE_FAILED, "write_failed"}, {FailReason::READ_FAILED, "read_failed"}, {FailReason::INTERNAL, "internal"}};
    for (const auto& reason : reasons) {
        record.SetState(State::FAILED, reason.first);
        const UniValue answer = InfoAnswer(record);
        BOOST_CHECK_EQUAL(answer["state"].get_str(), "failed");
        BOOST_CHECK_EQUAL(answer["error"].get_str(), reason.second);
        BOOST_CHECK(!answer["synced"].get_bool());
    }
    BOOST_CHECK(record.Requests().empty());
}

BOOST_AUTO_TEST_CASE(info_fields)
{
    // Each field is the index's status: its tip, the node's tip, the lowest covered height, the floor, the next height
    // the index reads, its counts and sizes; the optional ones are omitted while there is no value.
    FakeRecord record;
    {
        // A new index: no block yet, the node not heard of.
        const UniValue answer = InfoAnswer(record);
        for (const char* key : {"tip", "node_tip", "lowest_height", "floor", "backfill_height", "error"}) {
            BOOST_CHECK_MESSAGE(!answer.exists(key), key);
        }
        BOOST_CHECK(!answer["synced"].get_bool());
        // Until the node has told the index its state, the cautious answer.
        BOOST_CHECK(answer["initialblockdownload"].get_bool());
        BOOST_CHECK_EQUAL(answer["gaps"].size(), 0U);
        BOOST_CHECK(!answer["gaps_truncated"].get_bool());
        BOOST_CHECK_EQUAL(answer["rows"].get_int64(), 0);
        BOOST_CHECK(!answer["mempool"]["enabled"].get_bool());
        BOOST_CHECK_EQUAL(answer["mempool"].size(), 1U);
    }
    record.AddRow({7, 0}, opreturn::test::MakeScript(20, 'a'));
    record.AddRow({8, 0}, opreturn::test::MakeScript(20, 'b'));
    record.AddRow({8, 1}, opreturn::test::MakeScript(20, 'c'));
    record.SetGapReason({12, 14}, GapReason::PRUNED);
    record.Show({{5, 11}, {15, 20}}, 6, 20);
    const uint256 tip_hash = FakeRecord::BlockHash(20);
    NodeAt(record, 21, FakeRecord::BlockHash(21));
    record.EditStatus([](RecordStatus& status) {
        status.pruned = true;
        status.txs = 2;
        status.blocks = 2;
        status.size_bytes = 123456;
        status.cap_bytes = 1 << 30;
    });
    record.FailNext(FakeRecord::Read::ROW);
    opreturn::RowView row;
    BOOST_CHECK(record.readRow({7, 0}, row, nullptr) == ReadResult::FAILED);

    const UniValue answer = InfoAnswer(record);
    BOOST_CHECK_EQUAL(answer["state"].get_str(), "running");
    BOOST_CHECK_EQUAL(answer["tip"]["height"].get_int(), 20);
    BOOST_CHECK_EQUAL(answer["tip"]["hash"].get_str(), tip_hash.GetHex());
    BOOST_CHECK_EQUAL(answer["node_tip"]["height"].get_int(), 21);
    BOOST_CHECK_EQUAL(answer["node_tip"]["hash"].get_str(), FakeRecord::BlockHash(21).GetHex());
    // The index is a block behind the node: not synced, although nothing older is left to read.
    BOOST_CHECK(!answer["synced"].get_bool());
    BOOST_CHECK(!answer["initialblockdownload"].get_bool());
    BOOST_CHECK(answer["pruned"].get_bool());
    BOOST_CHECK_EQUAL(answer["lowest_height"].get_int(), 6);
    BOOST_CHECK_EQUAL(answer["floor"].get_int(), 6);
    BOOST_CHECK(!answer.exists("backfill_height"));
    BOOST_CHECK_EQUAL(GapsText(answer["gaps"]), "0-5 trimmed, 12-14 pruned");
    BOOST_CHECK_EQUAL(answer["rows"].get_int64(), 3);
    BOOST_CHECK_EQUAL(answer["transactions"].get_int64(), 2);
    BOOST_CHECK_EQUAL(answer["blocks"].get_int64(), 2);
    BOOST_CHECK_EQUAL(answer["size_on_disk"].get_int64(), 123456);
    BOOST_CHECK_EQUAL(answer["max_size"].get_int64(), 1 << 30);
    BOOST_CHECK_EQUAL(answer["read_errors"].get_int64(), 1);
    BOOST_CHECK_EQUAL(answer["sequence"].get_int64(), int64_t(record.getVisibility()->generation));
    WriteChecked(answer);

    // At the node's tip the index is synced; a new snapshot raises the sequence.
    NodeAt(record, 20, tip_hash);
    BOOST_CHECK(InfoAnswer(record)["synced"].get_bool());
    const int64_t sequence = InfoAnswer(record)["sequence"].get_int64();
    record.Show({{5, 11}, {15, 20}}, 6, 20);
    BOOST_CHECK(InfoAnswer(record)["sequence"].get_int64() > sequence);
    // In its initial block download the node says so; the index can still be synced.
    NodeAt(record, 20, tip_hash, /*initial_download=*/true);
    BOOST_CHECK(InfoAnswer(record)["initialblockdownload"].get_bool());
    BOOST_CHECK(InfoAnswer(record)["synced"].get_bool());
    // Only a running index is synced: at the node's tip, one paused for disk space, or in any other state, is not.
    // FAILED comes before the states that close the files: a stopped index publishes an empty snapshot, which is never
    // at the node's tip, while a failed one still shows what it wrote.
    for (const State state : {State::PAUSED_LOW_DISK, State::OPENING, State::FAILED, State::STOPPING, State::STOPPED}) {
        record.SetState(state, state == State::FAILED ? FailReason::WRITE_FAILED : FailReason::NONE);
        BOOST_CHECK_MESSAGE(!InfoAnswer(record)["synced"].get_bool(), InfoAnswer(record)["state"].get_str());
    }
    // Running again, the index shows its heights again.
    record.SetState(State::RUNNING);
    record.Show({{5, 11}, {15, 20}}, 6, 20);
    BOOST_CHECK(InfoAnswer(record)["synced"].get_bool());

    // Heights still to be read: backfilling, not synced, and the next height to read.
    record.Show({{15, 20}}, -1, 20);
    const UniValue backfilling = InfoAnswer(record);
    BOOST_CHECK_EQUAL(backfilling["state"].get_str(), "backfilling");
    BOOST_CHECK(!backfilling["synced"].get_bool());
    BOOST_CHECK_EQUAL(backfilling["backfill_height"].get_int(), 11);
    BOOST_CHECK(!backfilling.exists("floor"));
    BOOST_CHECK_EQUAL(GapsText(backfilling["gaps"]), "0-11 pending, 12-14 pruned");

    // A floor of 0 removed nothing: no floor, no trimmed range.
    record.Show({{0, 20}}, 0, 20);
    const UniValue no_floor = InfoAnswer(record);
    BOOST_CHECK(!no_floor.exists("floor"));
    BOOST_CHECK_EQUAL(no_floor["gaps"].size(), 0U);
    BOOST_CHECK(record.Requests().empty());
}

BOOST_AUTO_TEST_CASE(info_gaps_cut_at_100)
{
    // The answer lists the newest 100 gap ranges in height order, and says when there were more; with exactly 100
    // nothing is cut.
    for (const int gaps : {99, 100, 101, 250}) {
        FakeRecord record;
        std::vector<HeightRange> coverage;
        // A covered height after each gap of one height: gaps at 0, 2, 4, ...
        for (int i = 0; i < gaps; ++i) coverage.push_back({2 * i + 1, 2 * i + 1});
        record.Show(coverage, -1, 2 * gaps - 1);
        const UniValue answer = InfoAnswer(record);
        const size_t listed = std::min<size_t>(gaps, MAX_ANSWER_GAPS);
        BOOST_CHECK_EQUAL(answer["gaps"].size(), listed);
        BOOST_CHECK_EQUAL(answer["gaps_truncated"].get_bool(), gaps > 100);
        // The newest: the last one listed is the highest, and the first is the 100th from the top.
        BOOST_CHECK_EQUAL(answer["gaps"][listed - 1]["from"].get_int(), 2 * (gaps - 1));
        BOOST_CHECK_EQUAL(answer["gaps"][0]["from"].get_int(), 2 * (gaps - int(listed)));
        WriteChecked(answer);
    }
}

BOOST_AUTO_TEST_CASE(info_size_bound)
{
    // The answer stays under 100 KB whatever the index holds: with the most coverage ranges an index keeps, and so
    // the most gaps, it lists 100 of them.
    FakeRecord record;
    std::vector<HeightRange> coverage;
    for (int32_t i = 0; i < int32_t(MAX_COVERAGE_RANGES); ++i) coverage.push_back({2 * i + 1, 2 * i + 1});
    record.Show(coverage);
    record.SetState(State::FAILED, FailReason::READ_FAILED);
    record.SetMempool(true);
    record.EditStatus([](RecordStatus& status) {
        status.node_known = true;
        status.node_tip = std::numeric_limits<int32_t>::max();
        status.txs = status.blocks = status.size_bytes = status.cap_bytes = std::numeric_limits<uint64_t>::max();
    });
    const UniValue answer = InfoAnswer(record);
    BOOST_CHECK(answer["gaps_truncated"].get_bool());
    BOOST_CHECK_EQUAL(answer["gaps"].size(), MAX_ANSWER_GAPS);
    BOOST_CHECK_LT(WriteChecked(answer).size(), 100000U);
}

BOOST_AUTO_TEST_CASE(info_mempool)
{
    // The list of unconfirmed outputs: off, only "enabled"; on, its epoch as 16 hex digits and its counters.
    FakeRecord record;
    BOOST_CHECK_EQUAL(InfoAnswer(record)["mempool"].write(), "{\"enabled\":false}");
    record.SetMempool(true);
    MempoolEntry entry;
    entry.tx.txid = uint256S("01");
    entry.tx.n_rows = 2;
    entry.first_seen = 1;
    for (uint32_t vout = 0; vout < 2; ++vout) {
        MempoolOutput output;
        output.vout = vout;
        output.script_prefix = opreturn::test::MakeScript(10, 'm');
        output.script_size = 10;
        output.data_size = 8;
        entry.outputs.push_back(output);
    }
    record.PutUnconfirmed(entry);
    record.SetDropped(7);
    record.PublishMempool();
    const UniValue mempool = InfoAnswer(record)["mempool"];
    const MempoolSnapshotRef snapshot = record.getMempoolSnapshot();
    BOOST_REQUIRE(snapshot);
    BOOST_CHECK(mempool["enabled"].get_bool());
    BOOST_CHECK_EQUAL(mempool["epoch"].get_str(), strprintf("%016x", snapshot->epoch));
    BOOST_CHECK_EQUAL(mempool["epoch"].get_str().size(), 16U);
    BOOST_CHECK(IsHex(mempool["epoch"].get_str()));
    BOOST_CHECK_EQUAL(mempool["transactions"].get_int64(), 1);
    BOOST_CHECK_EQUAL(mempool["rows"].get_int64(), 2);
    BOOST_CHECK_EQUAL(mempool["dropped"].get_int64(), 7);
    BOOST_CHECK_EQUAL(mempool["sequence"].get_int64(), int64_t(snapshot->sequence));
    // The list works whatever the state of the index.
    record.SetState(State::FAILED, FailReason::WRITE_FAILED);
    BOOST_CHECK(InfoAnswer(record)["mempool"]["enabled"].get_bool());
    BOOST_CHECK(record.Requests().empty());
}

BOOST_AUTO_TEST_CASE(readable_states)
{
    // The calls that read confirmed rows answer while the index runs, reads older blocks or is paused for lack of
    // disk space, and refuse with error -1 and a constant message in every other state.
    for (const State state : {State::RUNNING, State::BACKFILLING, State::PAUSED_LOW_DISK}) {
        BOOST_CHECK_EQUAL(Catch([&] { CheckReadable(state); }).code, 0);
    }
    const std::vector<std::pair<State, std::string>> refused{
        {State::OFF, "The OP_RETURN index is off"},
        {State::STOPPING, "The OP_RETURN index is off"},
        {State::STOPPED, "The OP_RETURN index is off"},
        {State::OPENING, "The OP_RETURN index is starting, try again"},
        {State::FAILED, "The OP_RETURN index has failed, see getopreturninfo"}};
    for (const auto& state : refused) {
        const Thrown thrown = Catch([&] { CheckReadable(state.first); });
        BOOST_CHECK_EQUAL(thrown.code, RPC_MISC_ERROR);
        BOOST_CHECK_EQUAL(thrown.message, state.second);
    }
}

BOOST_AUTO_TEST_CASE(errors_are_constants)
{
    // Every check of an argument accepts exactly its range, and refuses every other value, of any JSON type and any
    // content, with error -8 and the one message of the argument.
    const std::string order_message{"order must be \"asc\" or \"desc\""};
    const std::string count_message{"count must be a whole number from 1 to 1000"};
    const std::string heights_message{"from_height and to_height must be whole numbers from 0 to 2147483647, and from_height must not be above to_height"};
    const std::string verbosity_message{"verbosity must be 0, 1 or 2"};
    const auto refuses = [](const std::function<void()>& call, const std::string& message) {
        const Thrown thrown = Catch(call);
        BOOST_CHECK_EQUAL(thrown.code, RPC_INVALID_PARAMETER);
        BOOST_CHECK_EQUAL(thrown.message, message);
    };

    // order: exactly "asc" or "desc"; required.
    BOOST_CHECK(!ParseOrder(UniValue("asc")));
    BOOST_CHECK(ParseOrder(UniValue("desc")));
    refuses([] { ParseOrder(NullUniValue); }, order_message);
    for (const UniValue& value : WrongShapes()) refuses([&] { ParseOrder(value); }, order_message);
    for (const char* number : {"0", "1"}) refuses([&] { ParseOrder(Number(number)); }, order_message);

    // count: 1 to 1000, 100 when not given.
    BOOST_CHECK_EQUAL(ParseCount(NullUniValue), 100);
    BOOST_CHECK_EQUAL(ParseCount(Number("1")), 1);
    BOOST_CHECK_EQUAL(ParseCount(Number("1000")), 1000);
    for (const char* number : {"0", "-0", "1001", "-1", "2147483648"}) refuses([&] { ParseCount(Number(number)); }, count_message);
    for (const UniValue& value : WrongShapes()) refuses([&] { ParseCount(value); }, count_message);
    for (const UniValue& value : WrongNumbers()) refuses([&] { ParseCount(value); }, count_message);

    // verbosity: 0, 1 or 2, 1 when not given.
    BOOST_CHECK_EQUAL(ParseVerbosity(NullUniValue), 1);
    for (const int verbosity : {0, 1, 2}) BOOST_CHECK_EQUAL(ParseVerbosity(UniValue(verbosity)), verbosity);
    for (const char* number : {"-1", "3"}) refuses([&] { ParseVerbosity(Number(number)); }, verbosity_message);
    for (const UniValue& value : WrongShapes()) refuses([&] { ParseVerbosity(value); }, verbosity_message);
    for (const UniValue& value : WrongNumbers()) refuses([&] { ParseVerbosity(value); }, verbosity_message);

    // from_height and to_height: 0 to 2147483647 each, from not above to; to not given when null.
    const HeightBounds none = ParseHeights(NullUniValue, NullUniValue);
    BOOST_CHECK_EQUAL(none.from, 0);
    BOOST_CHECK(!none.to_given);
    const HeightBounds widest = ParseHeights(Number("0"), Number("2147483647"));
    BOOST_CHECK_EQUAL(widest.from, 0);
    BOOST_CHECK(widest.to_given);
    BOOST_CHECK_EQUAL(widest.to, 2147483647);
    const HeightBounds one = ParseHeights(Number("2147483647"), Number("2147483647"));
    BOOST_CHECK_EQUAL(one.from, 2147483647);
    BOOST_CHECK_EQUAL(ParseHeights(Number("2147483647"), NullUniValue).from, 2147483647);
    BOOST_CHECK_EQUAL(ParseHeights(NullUniValue, Number("0")).to, 0);
    refuses([] { ParseHeights(Number("6"), Number("5")); }, heights_message);
    refuses([] { ParseHeights(Number("1"), Number("0")); }, heights_message);
    for (const char* number : {"-1", "2147483648", "4294967296"}) {
        refuses([&] { ParseHeights(Number(number), NullUniValue); }, heights_message);
        refuses([&] { ParseHeights(NullUniValue, Number(number)); }, heights_message);
    }
    for (const UniValue& value : WrongShapes()) {
        refuses([&] { ParseHeights(value, NullUniValue); }, heights_message);
        refuses([&] { ParseHeights(NullUniValue, value); }, heights_message);
    }
    for (const UniValue& value : WrongNumbers()) {
        refuses([&] { ParseHeights(value, NullUniValue); }, heights_message);
        refuses([&] { ParseHeights(NullUniValue, value); }, heights_message);
    }

    // blockhash: exactly 64 hex digits, in either case; required.
    const std::string blockhash_message{"blockhash must be 64 hex digits"};
    const std::string hex{"00000000000000000000000000000000000000000000000000000000000000ab"};
    BOOST_CHECK_EQUAL(ParseHash(UniValue(hex), Failure::BLOCK_HASH).GetHex(), hex);
    BOOST_CHECK_EQUAL(ParseHash(UniValue(std::string(64, 'F')), Failure::BLOCK_HASH).GetHex(), std::string(64, 'f'));
    refuses([] { ParseHash(NullUniValue, Failure::BLOCK_HASH); }, blockhash_message);
    for (const std::string& text : {hex.substr(1), hex + "0", "0x" + hex.substr(2), hex.substr(1) + "g", " " + hex.substr(1)}) {
        refuses([&] { ParseHash(UniValue(text), Failure::BLOCK_HASH); }, blockhash_message);
    }
    for (const UniValue& value : WrongShapes()) refuses([&] { ParseHash(value, Failure::BLOCK_HASH); }, blockhash_message);
    for (const UniValue& value : WrongNumbers()) refuses([&] { ParseHash(value, Failure::BLOCK_HASH); }, blockhash_message);

    // The table: each failure has its code, and every message is printable ASCII.
    for (const Failure failure : {Failure::ORDER, Failure::COUNT, Failure::HEIGHTS, Failure::VERBOSITY, Failure::OFF,
                                  Failure::STARTING, Failure::FAILED, Failure::BLOCK_HASH, Failure::BLOCK_NOT_FOUND,
                                  Failure::BLOCK_NOT_ACTIVE}) {
        const FailureText& text = Describe(failure);
        BOOST_CHECK(IsPrintableAscii(text.message));
        BOOST_CHECK(text.code == RPC_INVALID_PARAMETER || text.code == RPC_MISC_ERROR || text.code == RPC_INVALID_ADDRESS_OR_KEY);
        const Thrown thrown = Catch([&] { Throw(failure); });
        BOOST_CHECK_EQUAL(thrown.code, text.code);
        BOOST_CHECK_EQUAL(thrown.message, text.message);
    }
}

BOOST_AUTO_TEST_CASE(no_echo)
{
    // No error of an argument check holds what the caller sent: a marker put into an argument, alone or inside
    // markup, direction controls or invalid UTF-8, is in no message.
    for (const opreturn::test::HostileSample& sample : opreturn::test::HostileCorpus()) {
        const UniValue value{std::string(sample.bytes.begin(), sample.bytes.end())};
        for (const std::function<void()>& call : std::vector<std::function<void()>>{
                 [&] { ParseOrder(value); }, [&] { ParseCount(value); }, [&] { ParseVerbosity(value); },
                 [&] { ParseHeights(value, NullUniValue); }, [&] { ParseHeights(NullUniValue, value); },
                 [&] { ParseHash(value, Failure::BLOCK_HASH); }}) {
            const Thrown thrown = Catch(call);
            BOOST_CHECK_EQUAL(thrown.code, RPC_INVALID_PARAMETER);
            BOOST_CHECK(thrown.message.find(opreturn::test::HOSTILE_MARKER) == std::string::npos);
            BOOST_CHECK(IsPrintableAscii(thrown.message));
        }
    }
    // The answer of getopreturninfo holds nothing of a request: it takes no argument, and one passed gets the help.
    CRPCTable table;
    RegisterOpReturnRPCCommands(table);
    const util::Ref context;
    JSONRPCRequest request(context);
    request.strMethod = "getopreturninfo";
    request.params = UniValue(UniValue::VARR);
    request.params.push_back(opreturn::test::HOSTILE_MARKER);
    const Thrown thrown = Catch([&] { table.execute(request); });
    BOOST_CHECK_EQUAL(thrown.code, RPC_MISC_ERROR);
    BOOST_CHECK(thrown.message.find(opreturn::test::HOSTILE_MARKER) == std::string::npos);
}

// ---- listopreturns ----
//
// The cases below run the call against the fake index on a real chain of the test's node: the call checks its
// cursors and the index's tip against the node's active chain, so the fake's blocks are given the chain's hashes
// (ChainSetup::Align). A case makes the fake's rows and snapshots, and changes the chain with blocks, invalidations
// and header-only blocks, as it needs.

namespace {

//! A text's bytes as an OP_RETURN script with one push.
std::vector<unsigned char> TextScript(const std::string& text)
{
    return opreturn::test::OneDataPush(MakeUCharSpan(text));
}

//! An OP_RETURN script of `size` bytes (at least 1) that holds no data: OP_RETURN and pushes of no bytes.
std::vector<unsigned char> NoDataScript(size_t size)
{
    std::vector<unsigned char> script(size, OP_0);
    script[0] = OP_RETURN;
    return script;
}

//! A brief as the index writes one for a transaction with one OP_RETURN output, paid by a key-hash coin; its coins
//! not looked up yet when `pending` is set.
TxBrief Brief(const uint256& txid, bool pending = false)
{
    TxBrief tx;
    tx.txid = txid;
    tx.block_time = 1700000000;
    tx.n_in = 1;
    tx.n_out = 2;
    tx.n_rows = 1;
    tx.vsize = 150;
    if (pending) {
        tx.tx_flags = TX_SPENT_PENDING;
        tx.paid_by_kind = PaidByKind::PENDING;
    } else {
        tx.paid_by_kind = PaidByKind::SCRIPT;
        tx.paid_by = CScript() << OP_DUP << OP_HASH160 << std::vector<unsigned char>(20, 0x42) << OP_EQUALVERIFY << OP_CHECKSIG;
        tx.fee = 1500;
    }
    return tx;
}

//! A txid that names a row's place: tests compare rows by it.
uint256 TxidOf(const RowKey& key)
{
    return uint256S(strprintf("%08x%08x", key.height, key.n));
}

//! The params of a call of listopreturns.
UniValue ListParams(const std::string& order, const UniValue& cursor = NullUniValue, const UniValue& count = NullUniValue,
                const UniValue& from = NullUniValue, const UniValue& to = NullUniValue, const UniValue& verbosity = NullUniValue)
{
    UniValue params(UniValue::VARR);
    for (const UniValue& value : {UniValue(order), cursor, count, from, to, verbosity}) params.push_back(value);
    return params;
}

//! The height and row number that a txid made by TxidOf names.
std::pair<int32_t, uint32_t> PlaceOf(const std::string& txid)
{
    const std::vector<unsigned char> place = ParseHex(txid.substr(48, 16));
    return {int32_t(ReadBE32(place.data())), ReadBE32(place.data() + 4)};
}

//! "height:n" for a txid made by TxidOf.
std::string KeyName(const std::string& txid)
{
    const std::pair<int32_t, uint32_t> place = PlaceOf(txid);
    return strprintf("%d:%d", place.first, place.second);
}

std::vector<std::string> Keys(const UniValue& answer)
{
    std::vector<std::string> keys;
    for (size_t i = 0; i < answer["rows"].size(); ++i) keys.push_back(KeyName(answer["rows"][i]["txid"].get_str()));
    return keys;
}

//! The cursor of an answer, read back.
Cursor NextOf(const UniValue& answer)
{
    Cursor cursor;
    BOOST_REQUIRE(answer.exists("next"));
    BOOST_REQUIRE(DecodeCursor(answer["next"].get_str(), cursor));
    return cursor;
}

struct ChainSetup : public TestChain100Setup {
    FakeRecord index;
    const CScript m_coinbase_script{CScript() << OP_TRUE};

    ChainSetup()
    {
        if (RPCIsInWarmup(nullptr)) SetRPCWarmupFinished();
        MineTo(40);
        Align();
    }

    const CBlockIndex* Tip() { return WITH_LOCK(cs_main, return ::ChainActive().Tip()); }
    uint256 HashAt(int32_t height) { return WITH_LOCK(cs_main, return ::ChainActive()[height]->GetBlockHash()); }

    void MineTo(int32_t height)
    {
        while (Tip()->nHeight < height) CreateAndProcessBlock({}, m_coinbase_script);
    }

    //! Gives the fake index the hashes and times of the active chain's blocks, so that its snapshots' tips are blocks
    //! of the chain. Call it again after the chain changed, then Show.
    void Align()
    {
        LOCK(cs_main);
        for (const CBlockIndex* block = ::ChainActive().Genesis(); block; block = ::ChainActive().Next(block)) {
            index.SetBlock(block->nHeight, block->GetBlockHash(), block->nTime);
        }
    }

    //! The rows the test gave the fake index, which a complete follower ends up holding.
    std::set<std::pair<int32_t, uint32_t>> m_rows;

    //! A row of one transaction with one output holding `text`.
    void Message(const RowKey& key, const std::string& text, bool pending = false)
    {
        index.AddRow(key, TextScript(text), Brief(TxidOf(key), pending));
        m_rows.emplace(key.height, key.n);
    }
    //! Removes the rows of these heights, as the index does when their blocks leave the chain.
    void Erase(int32_t lo, int32_t hi)
    {
        index.RaiseRemovals();
        index.EraseRows({lo, hi});
        m_rows.erase(m_rows.lower_bound({lo, 0}), m_rows.upper_bound({hi, std::numeric_limits<uint32_t>::max()}));
    }

    //! The call with a short budget for waiting: the fake index never waits.
    UniValue List(const UniValue& params) { return ListAnswer(index, params, std::chrono::milliseconds{50}); }
    Thrown ListError(const UniValue& params)
    {
        return Catch([&] { List(params); });
    }

    //! Marks a block on the active tip, of which the node has only the header: in the block index, not connected.
    const CBlockIndex* HeaderOnly()
    {
        CBlock block = CreateBlockOnTip();
        BlockValidationState state;
        const CBlockIndex* index = nullptr;
        BOOST_REQUIRE(m_node.chainman->ProcessNewBlockHeaders({block.GetBlockHeader()}, state, Params(), &index));
        return index;
    }

    CBlock CreateBlockOnTip()
    {
        CTxMemPool empty_pool;
        CBlock block = BlockAssembler(empty_pool, Params()).CreateNewBlock(m_coinbase_script)->block;
        RegenerateCommitments(block);
        while (!CheckProofOfWork(block.GetPoWHash(), block.nBits, Params().GetConsensus())) ++block.nNonce;
        return block;
    }

    void Invalidate(const CBlockIndex* index)
    {
        BlockValidationState state;
        BOOST_REQUIRE(InvalidateBlock(state, Params(), const_cast<CBlockIndex*>(index)));
    }
};

} // namespace

namespace {

/**
 * A follower as the help of listopreturns tells one to work: order "asc", the same from_height on every call, the
 * `next` of the answer before; rows stored under (block hash, txid, vout) together with that `next`; after error -5,
 * calls with the block hashes of its stored rows, newest first, until one is accepted, and then drops the rows above
 * that block. It keeps the gaps it was told of.
 */
class Follower
{
public:
    struct Stored {
        int32_t height;
        std::string block;
        std::string txid;
        int64_t vout;
        std::string paid_by;
    };

    Follower(ChainSetup& setup, int32_t from = 0) : m_setup(setup), m_from(from) {}

    //! One call of the loop, with its recovery; the answer it stored.
    UniValue Step()
    {
        UniValue answer;
        const Thrown thrown = Catch([&] { answer = m_setup.List(ListParams("asc", m_cursor, UniValue(1000), UniValue(m_from))); });
        if (thrown.code == RPC_INVALID_ADDRESS_OR_KEY) return Recover();
        BOOST_REQUIRE_MESSAGE(thrown.code == 0, thrown.message);
        Store(answer);
        return answer;
    }

    //! Calls until an answer has "more" false; that answer.
    UniValue Run()
    {
        for (int call = 0; call < 100; ++call) {
            const UniValue answer = Step();
            if (!answer["more"].get_bool()) return answer;
        }
        BOOST_FAIL("the follower never reached an answer without more");
        return {};
    }

    /**
     * Checks the follower's promise: every row it holds is of a block of the active chain at its height, none is held
     * twice and none is pending, and it holds exactly the test's rows up to its cursor's position, but those at the
     * heights of the gaps it was told of.
     */
    void Check(const std::string& step)
    {
        Cursor cursor;
        BOOST_REQUIRE_MESSAGE(m_cursor.isStr() && DecodeCursor(m_cursor.get_str(), cursor), step);
        std::set<std::pair<int32_t, uint32_t>> held;
        for (const Stored& row : m_rows) {
            BOOST_CHECK_MESSAGE(row.block == m_setup.HashAt(row.height).GetHex(), step << ": a row of another chain at " << row.height);
            BOOST_CHECK_MESSAGE(row.paid_by != "pending", step);
            BOOST_CHECK_MESSAGE(held.insert(PlaceOf(row.txid)).second, step << ": a row held twice");
        }
        std::set<std::pair<int32_t, uint32_t>> expected;
        for (const auto& key : m_setup.m_rows) {
            if (!(RowKey{key.first, key.second} < RowKey{cursor.height, cursor.row}) &&
                !(RowKey{key.first, key.second} == RowKey{cursor.height, cursor.row})) {
                continue;
            }
            const bool in_gap = std::any_of(m_gaps.begin(), m_gaps.end(), [&](const AnswerGap& gap) {
                return gap.lo <= key.first && key.first <= gap.hi;
            });
            if (!in_gap) expected.insert(key);
        }
        BOOST_CHECK_MESSAGE(held == expected, step << ": the follower holds " << held.size() << " rows, expected " << expected.size());
    }

    const UniValue& CursorText() const { return m_cursor; }
    const std::vector<AnswerGap>& Gaps() const { return m_gaps; }

private:
    UniValue Recover()
    {
        std::vector<std::pair<int32_t, std::string>> blocks;
        for (const Stored& row : m_rows) blocks.emplace_back(row.height, row.block);
        std::sort(blocks.begin(), blocks.end());
        blocks.erase(std::unique(blocks.begin(), blocks.end()), blocks.end());
        for (auto block = blocks.rbegin(); block != blocks.rend(); ++block) {
            UniValue answer;
            const Thrown thrown = Catch([&] { answer = m_setup.List(ListParams("asc", UniValue(block->second), UniValue(1000), UniValue(m_from))); });
            if (thrown.code == RPC_INVALID_ADDRESS_OR_KEY) continue;
            BOOST_REQUIRE_MESSAGE(thrown.code == 0, thrown.message);
            const int32_t height = block->first;
            m_rows.erase(std::remove_if(m_rows.begin(), m_rows.end(), [&](const Stored& row) { return row.height > height; }), m_rows.end());
            m_gaps.erase(std::remove_if(m_gaps.begin(), m_gaps.end(), [&](const AnswerGap& gap) { return gap.hi > height; }), m_gaps.end());
            Store(answer);
            return answer;
        }
        m_rows.clear();
        m_gaps.clear();
        m_cursor = UniValue("");
        return Step();
    }

    void Store(const UniValue& answer)
    {
        for (size_t i = 0; i < answer["rows"].size(); ++i) {
            const UniValue& row = answer["rows"][i];
            m_rows.push_back({row["height"].get_int(), row["blockhash"].get_str(), row["txid"].get_str(), row["vout"].get_int64(),
                              row["paid_by"]["type"].get_str()});
        }
        for (size_t i = 0; i < answer["gaps"].size(); ++i) {
            const UniValue& gap = answer["gaps"][i];
            BOOST_CHECK(gap["reason"].get_str() != "pending");
            m_gaps.push_back({gap["from"].get_int(), gap["to"].get_int(), GapKind::PRUNED});
        }
        if (answer.exists("next")) m_cursor = answer["next"];
    }

    ChainSetup& m_setup;
    const int32_t m_from;
    UniValue m_cursor{""};
    std::vector<Stored> m_rows;
    std::vector<AnswerGap> m_gaps;
};

//! Waits until `condition` holds, for at most 20 seconds; whether it does. For the real index's worker, which writes
//! after the node's callbacks.
bool WaitFor(const std::function<bool()>& condition)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds{20};
    while (!condition()) {
        if (std::chrono::steady_clock::now() > end) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return true;
}

//! Heap bytes in use now, as the C library counts them (small blocks and mapped ones); 0 where it does not say.
size_t HeapInUse()
{
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
    const struct mallinfo2 info = mallinfo2();
    return info.uordblks + info.hblkhd;
#else
    return 0;
#endif
}

} // namespace

BOOST_FIXTURE_TEST_CASE(list_both_orders, ChainSetup)
{
    // Pages in either order, each continued with the "next" of the one before, give every row once, in chain order
    // or in its reverse; each answer carries the index's tip, the heights it dealt with, and "more" until the last.
    for (const RowKey& key : std::vector<RowKey>{{5, 0}, {5, 1}, {5, 2}, {7, 0}, {20, 0}, {20, 1}, {40, 0}}) {
        Message(key, strprintf("row %d %d", key.height, key.n));
    }
    index.Show({{0, 40}});
    const std::vector<std::string> chain_order{"5:0", "5:1", "5:2", "7:0", "20:0", "20:1", "40:0"};

    std::vector<std::string> seen;
    UniValue cursor;
    std::vector<std::string> ranges;
    for (int call = 0; call < 10; ++call) {
        const UniValue answer = List(ListParams("asc", cursor, UniValue(3)));
        WriteChecked(answer);
        BOOST_CHECK_EQUAL(answer["tip"]["height"].get_int(), 40);
        BOOST_CHECK_EQUAL(answer["tip"]["hash"].get_str(), HashAt(40).GetHex());
        BOOST_CHECK_EQUAL(answer["gaps"].size(), 0U);
        BOOST_CHECK(!answer.exists("waiting"));
        for (size_t i = 0; i < answer["rows"].size(); ++i) {
            const UniValue& row = answer["rows"][i];
            BOOST_CHECK_EQUAL(row["blockhash"].get_str(), HashAt(row["height"].get_int()).GetHex());
        }
        for (const std::string& key : Keys(answer)) seen.push_back(key);
        ranges.push_back(strprintf("%d-%d", answer["range"]["from"].get_int(), answer["range"]["to"].get_int()));
        cursor = answer["next"];
        if (!answer["more"].get_bool()) break;
    }
    BOOST_CHECK(seen == chain_order);
    BOOST_CHECK_EQUAL(Join(ranges, " "), "0-5 5-20 20-40");
    // The last page reached the end of its bounds: its cursor names the tip, whole block done, so that a later call
    // returns the rows of the blocks connected since.
    Cursor last;
    BOOST_REQUIRE(DecodeCursor(cursor.get_str(), last));
    BOOST_CHECK(last == (Cursor{false, 40, CURSOR_ROW_ASC_DONE, HashAt(40)}));

    seen.clear();
    ranges.clear();
    cursor = NullUniValue;
    for (int call = 0; call < 10; ++call) {
        const UniValue answer = List(ListParams("desc", cursor, UniValue(3)));
        WriteChecked(answer);
        for (const std::string& key : Keys(answer)) seen.push_back(key);
        ranges.push_back(strprintf("%d-%d", answer["range"]["from"].get_int(), answer["range"]["to"].get_int()));
        if (!answer["more"].get_bool()) {
            // Nothing further down: no cursor.
            BOOST_CHECK(!answer.exists("next"));
            break;
        }
        const Cursor next = NextOf(answer);
        BOOST_CHECK(next.desc);
        cursor = answer["next"];
    }
    std::vector<std::string> reversed{chain_order.rbegin(), chain_order.rend()};
    BOOST_CHECK(seen == reversed);
    BOOST_CHECK_EQUAL(Join(ranges, " "), "20-40 5-19 0-5");
    BOOST_CHECK(index.Requests().empty());
}

BOOST_FIXTURE_TEST_CASE(bounds_and_clamping, ChainSetup)
{
    // from_height and to_height bound each call; a cursor is clamped into them; bounds above the index's tip give an
    // empty page whose cursor lets the same call return rows once the index gets there.
    for (const RowKey& key : std::vector<RowKey>{{10, 0}, {20, 0}, {30, 0}}) Message(key, "bounded");
    index.Show({{0, 40}});

    UniValue answer = List(ListParams("asc", NullUniValue, NullUniValue, UniValue(15), UniValue(25)));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"20:0"});
    BOOST_CHECK_EQUAL(answer["range"].write(), "{\"from\":15,\"to\":25}");
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 25, CURSOR_ROW_ASC_DONE, HashAt(25)}));
    BOOST_CHECK(!answer["more"].get_bool());
    BOOST_CHECK(!answer.exists("waiting"));
    answer = List(ListParams("desc", NullUniValue, NullUniValue, UniValue(15), UniValue(25)));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"20:0"});
    BOOST_CHECK_EQUAL(answer["range"].write(), "{\"from\":15,\"to\":25}");
    BOOST_CHECK(!answer.exists("next"));

    // A to_height above the tip is the tip; a single height.
    answer = List(ListParams("asc", NullUniValue, NullUniValue, UniValue(35), UniValue(1000)));
    BOOST_CHECK_EQUAL(answer["range"].write(), "{\"from\":35,\"to\":40}");
    BOOST_CHECK(NextOf(answer).height == 40);
    answer = List(ListParams("asc", NullUniValue, NullUniValue, UniValue(20), UniValue(20)));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"20:0"});
    BOOST_CHECK_EQUAL(answer["range"].write(), "{\"from\":20,\"to\":20}");

    // from_above_tip: no height dealt with; order "asc" hands back the tip, whole block done, so that the same call
    // with it returns rows once the index has reached from_height; order "desc" has nothing to hand back.
    answer = List(ListParams("asc", NullUniValue, NullUniValue, UniValue(1000)));
    BOOST_CHECK_EQUAL(answer["rows"].size(), 0U);
    BOOST_CHECK(!answer.exists("range"));
    BOOST_CHECK(!answer["more"].get_bool());
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 40, CURSOR_ROW_ASC_DONE, HashAt(40)}));
    answer = List(ListParams("asc", answer["next"], NullUniValue, UniValue(1000)));
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 40, CURSOR_ROW_ASC_DONE, HashAt(40)}));
    answer = List(ListParams("desc", NullUniValue, NullUniValue, UniValue(1000)));
    BOOST_CHECK_EQUAL(answer["rows"].size(), 0U);
    BOOST_CHECK(!answer.exists("next"));
    BOOST_CHECK(!answer.exists("range"));
    // From height 0 without a cursor and with an empty start the cursor would name height -1: omitted.
    // An index that holds no block yet (as under -reindex): nothing to name; the node's blocks wait to be written.
    index.Show({});
    answer = List(ListParams("asc"));
    BOOST_CHECK(!answer.exists("next"));
    BOOST_CHECK(!answer.exists("tip"));
    BOOST_CHECK(!answer.exists("range"));
    BOOST_CHECK_EQUAL(answer["waiting"].write(), "{\"reason\":\"pending\",\"height\":0}");
    index.Show({{0, 40}});

    // A cursor below from_height starts at from_height; a "desc" cursor above to_height starts at to_height.
    answer = List(ListParams("asc", UniValue(EncodeCursor({false, 10, CURSOR_ROW_ASC_DONE, HashAt(10)})), NullUniValue, UniValue(25)));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"30:0"});
    BOOST_CHECK_EQUAL(answer["range"]["from"].get_int(), 25);
    answer = List(ListParams("desc", UniValue(EncodeCursor({true, 30, CURSOR_ROW_DESC_DONE, HashAt(30)})), NullUniValue, NullUniValue, UniValue(25)));
    BOOST_CHECK((Keys(answer) == std::vector<std::string>{"20:0", "10:0"}));
    BOOST_CHECK_EQUAL(answer["range"]["to"].get_int(), 25);
    // A cursor below a from_height above the tip: nothing to deal with, and the cursor comes back as it was (not the
    // position before from_height, which names no block yet).
    const std::string below = EncodeCursor({false, 10, CURSOR_ROW_ASC_DONE, HashAt(10)});
    answer = List(ListParams("asc", UniValue(below), NullUniValue, UniValue(1000)));
    BOOST_CHECK_EQUAL(answer["rows"].size(), 0U);
    BOOST_CHECK_EQUAL(answer["next"].get_str(), below);
    // A cursor beyond to_height in order "asc": nothing to deal with, and the cursor comes back as it was.
    const std::string beyond = EncodeCursor({false, 30, CURSOR_ROW_ASC_DONE, HashAt(30)});
    answer = List(ListParams("asc", UniValue(beyond), NullUniValue, NullUniValue, UniValue(25)));
    BOOST_CHECK_EQUAL(answer["rows"].size(), 0U);
    BOOST_CHECK_EQUAL(answer["next"].get_str(), beyond);
    // from_height above to_height is refused.
    BOOST_CHECK_EQUAL(ListError(ListParams("asc", NullUniValue, NullUniValue, UniValue(26), UniValue(25))).code, RPC_INVALID_PARAMETER);
}

BOOST_FIXTURE_TEST_CASE(limits, ChainSetup)
{
    // count, and the byte budget: an answer ends at `count` rows or before the row that would take its scripts past
    // 1048576 bytes, unless that row is its first; "more" is then true and "next" names its last row.
    for (uint32_t n = 0; n < 1001; ++n) Message({30, n}, "x");
    index.Show({{0, 40}});
    UniValue answer = List(ListParams("asc", NullUniValue, UniValue(1)));
    BOOST_CHECK_EQUAL(answer["rows"].size(), 1U);
    BOOST_CHECK(answer["more"].get_bool());
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 30, 0, HashAt(30)}));
    answer = List(ListParams("asc", NullUniValue, UniValue(1000)));
    BOOST_CHECK_EQUAL(answer["rows"].size(), 1000U);
    BOOST_CHECK(answer["more"].get_bool());
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 30, 999, HashAt(30)}));
    answer = List(ListParams("asc", answer["next"], UniValue(1000)));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"30:1000"});
    BOOST_CHECK(!answer["more"].get_bool());
    BOOST_CHECK_EQUAL(ListError(ListParams("asc", NullUniValue, UniValue(1001))).message, "count must be a whole number from 1 to 1000");
    Erase(30, 30);

    // 2,048 outputs of 100,000 bytes at the tip (64 a block): a page holds 10 at verbosity 1 (script, and the paying
    // script of 25 bytes), 5 at verbosity 2 (script and data), and `count` at verbosity 0, in either order. It reads one
    // range of rows and the scripts of the rows it returns, and its peak memory stays under 16 MB.
    const std::vector<unsigned char> big = opreturn::test::MakeScript(100000, 'b');
    for (int32_t height = 9; height <= 40; ++height) {
        for (uint32_t n = 0; n < 64; ++n) {
            index.AddRow({height, n}, big, Brief(TxidOf({height, n})));
            m_rows.emplace(height, n);
        }
    }
    index.Show({{0, 40}});
    size_t peak = 0;
    size_t reads = 0;
    index.BeforeRead([&](const VisibilityRef&) {
        peak = std::max(peak, HeapInUse());
        ++reads;
    });
    for (const char* order : {"asc", "desc"}) {
        // {verbosity, rows, reads}: at verbosity 1 and 2 one range of rows and the script of each row returned; at
        // verbosity 0 the 100 rows of `count` in two ranges, and no script.
        for (const std::array<size_t, 3>& expected : std::vector<std::array<size_t, 3>>{{1, 10, 11}, {2, 5, 6}, {0, 100, 2}}) {
            reads = 0;
            const size_t before = HeapInUse();
            peak = before;
            answer = List(ListParams(order, NullUniValue, NullUniValue, NullUniValue, NullUniValue, UniValue(uint64_t(expected[0]))));
            peak = std::max(peak, HeapInUse());
            const std::string written = answer.write();
            peak = std::max(peak, HeapInUse());
            BOOST_CHECK_EQUAL(answer["rows"].size(), expected[1]);
            BOOST_CHECK(answer["more"].get_bool());
            BOOST_CHECK_EQUAL(reads, expected[2]);
            BOOST_TEST_MESSAGE(strprintf("%s, verbosity %u: %u rows, %u bytes written, heap grew by at most %u bytes", order,
                                         expected[0], answer["rows"].size(), written.size(), peak - before));
            if (before > 0) BOOST_CHECK_LT(peak - before, 16U << 20);
        }
    }
    index.BeforeRead(nullptr);

    // An output near the consensus size is returned whole, alone, at verbosity 2: its data and its script, about 4 MB
    // of hex; the answer's peak memory stays under 16 MB.
    Erase(9, 40);
    const std::vector<unsigned char> huge = opreturn::test::MakeScript(998000, 'h');
    index.AddRow({35, 0}, huge, Brief(TxidOf({35, 0})));
    Message({36, 0}, "after");
    index.Show({{0, 40}});
    const size_t before = HeapInUse();
    peak = before;
    index.BeforeRead([&](const VisibilityRef&) { peak = std::max(peak, HeapInUse()); });
    answer = List(ListParams("asc", NullUniValue, NullUniValue, UniValue(35), NullUniValue, UniValue(2)));
    peak = std::max(peak, HeapInUse());
    const std::string written = answer.write();
    peak = std::max(peak, HeapInUse());
    index.BeforeRead(nullptr);
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"35:0"});
    BOOST_CHECK(answer["more"].get_bool());
    BOOST_CHECK_EQUAL(answer["rows"][0]["script"].get_str(), HexStr(huge));
    BOOST_CHECK_EQUAL(answer["rows"][0]["data"].get_str().size(), 2 * size_t(answer["rows"][0]["data_size"].get_int64()));
    BOOST_TEST_MESSAGE(strprintf("one output of 998000 bytes at verbosity 2: %u bytes written, heap grew by at most %u bytes",
                                 written.size(), peak - before));
    if (before > 0) BOOST_CHECK_LT(peak - before, 16U << 20);
    answer = List(ListParams("asc", answer["next"], NullUniValue, UniValue(35)));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"36:0"});
}

BOOST_FIXTURE_TEST_CASE(byte_budget_counts_scripts_read, ChainSetup)
{
    // At verbosity 1 a row's whole script is read and held to find its data, so the byte budget counts the script,
    // not the data: a script of pushes of no bytes holds no data at all. Each row below adds its script and its
    // paying script; four of them fill the budget exactly, and a page holds the four. With each script one byte
    // longer it holds three. Verbosity 2 counts the same here (the data is empty); verbosity 0 reads no script, and
    // only the paying scripts count.
    const size_t paying = Brief(TxidOf({0, 0})).paid_by.size();
    for (const size_t extra : {size_t{0}, size_t{1}}) {
        for (uint32_t n = 0; n < 8; ++n) {
            index.AddRow({30, n}, NoDataScript(MAX_ANSWER_BYTES / 4 - paying + extra), Brief(TxidOf({30, n})));
        }
        index.Show({{0, 40}});
        // {verbosity, rows}
        for (const std::array<size_t, 2>& expected : std::vector<std::array<size_t, 2>>{{1, 4 - extra}, {2, 4 - extra}, {0, 8}}) {
            for (const char* order : {"asc", "desc"}) {
                const UniValue answer = List(ListParams(order, NullUniValue, NullUniValue, NullUniValue, NullUniValue, UniValue(uint64_t(expected[0]))));
                BOOST_CHECK_EQUAL(answer["rows"].size(), expected[1]);
                BOOST_CHECK_EQUAL(answer["more"].get_bool(), expected[1] < 8);
                BOOST_CHECK_EQUAL(answer["rows"][0]["data_size"].get_int64(), 0);
            }
        }
        Erase(30, 30);
    }

    // The page that reads the most for what it returns: 320 outputs of 100,000 bytes without data (five blocks of
    // 64), at verbosity 1 with count 1000. It holds the scripts of 10 rows, about 1 MB, in either order, and its peak
    // memory stays under 8 MB: the budget, one range of rows (about 3 MB here, as this test's index hands each row
    // out with room for its whole script) and the answer. Were the scripts not counted, it would hold all 320.
    const std::vector<unsigned char> no_data = NoDataScript(100000);
    for (int32_t height = 36; height <= 40; ++height) {
        for (uint32_t n = 0; n < 64; ++n) index.AddRow({height, n}, no_data, Brief(TxidOf({height, n})));
    }
    index.Show({{0, 40}});
    for (const char* order : {"asc", "desc"}) {
        const size_t before = HeapInUse();
        size_t peak = before;
        index.BeforeRead([&](const VisibilityRef&) { peak = std::max(peak, HeapInUse()); });
        const UniValue answer = List(ListParams(order, NullUniValue, UniValue(1000), NullUniValue, NullUniValue, UniValue(1)));
        peak = std::max(peak, HeapInUse());
        const std::string written = answer.write();
        peak = std::max(peak, HeapInUse());
        index.BeforeRead(nullptr);
        BOOST_CHECK_EQUAL(answer["rows"].size(), 10U);
        BOOST_CHECK(answer["more"].get_bool());
        BOOST_TEST_MESSAGE(strprintf("%s, outputs without data at verbosity 1: %u rows, %u bytes written, heap grew by at "
                                     "most %u bytes", order, answer["rows"].size(), written.size(), peak - before));
        if (before > 0) BOOST_CHECK_LT(peak - before, 8U << 20);
    }
}

BOOST_FIXTURE_TEST_CASE(read_range_edge, ChainSetup)
{
    // Rows are read in ranges of READ_RANGE_ROWS (64): a page of 64 rows takes one range and one of 65 takes two, in
    // either order, and the page after one that ended at count begins with the next row.
    for (uint32_t n = 0; n < 130; ++n) Message({30, n}, "r");
    index.Show({{0, 40}});
    size_t reads = 0;
    index.BeforeRead([&](const VisibilityRef&) { ++reads; });
    for (const char* order : {"asc", "desc"}) {
        const bool desc = std::string(order) == "desc";
        for (const size_t count : {rpc::READ_RANGE_ROWS, rpc::READ_RANGE_ROWS + 1}) {
            reads = 0;
            const UniValue answer = List(ListParams(order, NullUniValue, UniValue(uint64_t(count)), NullUniValue, NullUniValue, UniValue(0)));
            BOOST_CHECK_EQUAL(answer["rows"].size(), count);
            BOOST_CHECK(answer["more"].get_bool());
            BOOST_CHECK_EQUAL(reads, count == rpc::READ_RANGE_ROWS ? 1U : 2U);
            const UniValue after = List(ListParams(order, answer["next"], UniValue(1), NullUniValue, NullUniValue, UniValue(0)));
            BOOST_CHECK(Keys(after) == std::vector<std::string>{strprintf("30:%u", desc ? 129 - count : count)});
        }
    }
    index.BeforeRead(nullptr);
}

BOOST_FIXTURE_TEST_CASE(desc_returns_pending_rows, ChainSetup)
{
    // Order "desc" serves pages that people read: a row whose transaction's coins are not looked up yet is returned
    // as it is, with its payer "pending", where order "asc" ends the page before it.
    Message({30, 0}, "looked up");
    Message({31, 0}, "not looked up yet", /*pending=*/true);
    index.Show({{0, 40}});
    const UniValue desc = List(ListParams("desc"));
    BOOST_CHECK(Keys(desc) == (std::vector<std::string>{"31:0", "30:0"}));
    BOOST_CHECK_EQUAL(desc["rows"][0]["paid_by"].write(), "{\"type\":\"pending\"}");
    BOOST_CHECK(!desc.exists("waiting"));
    const UniValue asc = List(ListParams("asc"));
    BOOST_CHECK(Keys(asc) == std::vector<std::string>{"30:0"});
    BOOST_CHECK_EQUAL(asc["waiting"]["height"].get_int(), 31);
}

BOOST_FIXTURE_TEST_CASE(asc_waits_for_every_coin, ChainSetup)
{
    // Order "asc" also ends the page before a row whose payer is known while another coin of its transaction is
    // still being looked up: the row has no fee yet and would gain one later. Order "desc" returns it so.
    Message({30, 0}, "looked up");
    TxBrief half = Brief(TxidOf({31, 0}));
    half.tx_flags = TX_SPENT_PENDING;
    half.fee = -1;
    index.AddRow({31, 0}, TextScript("payer known, another coin not yet"), half);
    index.Show({{0, 40}});
    const UniValue desc = List(ListParams("desc"));
    BOOST_CHECK(Keys(desc) == (std::vector<std::string>{"31:0", "30:0"}));
    BOOST_CHECK_EQUAL(desc["rows"][0]["paid_by"]["type"].get_str(), "script");
    BOOST_CHECK(!desc["rows"][0].exists("fee"));
    BOOST_CHECK(desc["rows"][1].exists("fee"));
    const UniValue asc = List(ListParams("asc"));
    BOOST_CHECK(Keys(asc) == std::vector<std::string>{"30:0"});
    BOOST_CHECK_EQUAL(asc["waiting"]["height"].get_int(), 31);
}

BOOST_FIXTURE_TEST_CASE(gaps_each_reason, ChainSetup)
{
    // Heights the index does not hold are reported in "gaps" with their reason and passed, in either order; order
    // "asc" stops before a pending height and says so in "waiting", order "desc" reports it and goes on, and below
    // the floor it reports "trimmed" and ends.
    for (const RowKey& key : std::vector<RowKey>{{5, 0}, {25, 0}, {38, 0}}) Message(key, "between gaps");
    index.SetGapReason({10, 12}, GapReason::PRUNED);
    index.SetGapReason({13, 14}, GapReason::UNREADABLE);
    index.SetGapReason({15, 19}, GapReason::SKIPPED);
    index.Show({{3, 9}, {20, 29}, {35, 40}}, 3);

    UniValue answer = List(ListParams("asc"));
    BOOST_CHECK_EQUAL(GapsText(answer["gaps"]), "0-2 trimmed, 10-12 pruned, 13-14 unreadable, 15-19 skipped");
    BOOST_CHECK(Keys(answer) == (std::vector<std::string>{"5:0", "25:0"}));
    BOOST_CHECK_EQUAL(answer["waiting"].write(), "{\"reason\":\"pending\",\"height\":30}");
    BOOST_CHECK(!answer["more"].get_bool());
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 29, CURSOR_ROW_ASC_DONE, HashAt(29)}));
    BOOST_CHECK_EQUAL(answer["range"].write(), "{\"from\":0,\"to\":29}");
    // The same call with that cursor waits again at 30, and deals with no height.
    answer = List(ListParams("asc", answer["next"]));
    BOOST_CHECK_EQUAL(answer["waiting"]["height"].get_int(), 30);
    BOOST_CHECK(!answer.exists("range"));

    answer = List(ListParams("desc"));
    BOOST_CHECK_EQUAL(GapsText(answer["gaps"]), "30-34 pending, 15-19 skipped, 13-14 unreadable, 10-12 pruned, 0-2 trimmed");
    BOOST_CHECK(Keys(answer) == (std::vector<std::string>{"38:0", "25:0", "5:0"}));
    BOOST_CHECK(!answer.exists("waiting"));
    BOOST_CHECK(!answer.exists("next"));
    BOOST_CHECK_EQUAL(answer["range"].write(), "{\"from\":0,\"to\":40}");

}

BOOST_FIXTURE_TEST_CASE(gaps_cut_at_100, ChainSetup)
{
    // At most 100 gap ranges: the page ends at the hundredth, with "more" and a cursor at its far end, in either order;
    // the next page goes on after it.
    UniValue answer;
    MineTo(260);
    Align();
    std::vector<HeightRange> coverage;
    for (int32_t i = 0; i < 125; ++i) coverage.push_back({2 * i + 1, 2 * i + 1});
    index.SetGapReason({0, 260}, GapReason::PRUNED);
    index.Show(coverage, -1, 249);
    answer = List(ListParams("asc"));
    BOOST_CHECK_EQUAL(answer["gaps"].size(), 100U);
    BOOST_CHECK(answer["more"].get_bool());
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 198, CURSOR_ROW_ASC_DONE, HashAt(198)}));
    answer = List(ListParams("asc", answer["next"]));
    BOOST_CHECK_EQUAL(answer["gaps"].size(), 25U);
    BOOST_CHECK_EQUAL(answer["gaps"][0]["from"].get_int(), 200);
    BOOST_CHECK(!answer["more"].get_bool());
    answer = List(ListParams("desc"));
    BOOST_CHECK_EQUAL(answer["gaps"].size(), 100U);
    BOOST_CHECK(answer["more"].get_bool());
    BOOST_CHECK(NextOf(answer) == (Cursor{true, 50, CURSOR_ROW_DESC_DONE, HashAt(50)}));
}

BOOST_FIXTURE_TEST_CASE(answers_are_ascii, ChainSetup)
{
    // Whatever bytes an output holds, every answer, at every verbosity and in either order, holds only the bytes 0x20
    // to 0x7e and reads back to itself; the bytes are there only as hex.
    std::vector<std::vector<unsigned char>> scripts;
    for (const opreturn::test::HostileSample& sample : opreturn::test::HostileCorpus()) {
        scripts.push_back(TextScript(std::string(sample.bytes.begin(), sample.bytes.end())));
        // Also as a script that is not push-only: the bytes right after OP_RETURN.
        std::vector<unsigned char> raw{OP_RETURN};
        raw.insert(raw.end(), sample.bytes.begin(), sample.bytes.end());
        scripts.push_back(raw);
    }
    for (uint32_t n = 0; n < scripts.size(); ++n) {
        TxBrief tx = Brief(TxidOf({20, n}));
        // A paying script that is itself hostile bytes.
        tx.paid_by = CScript(scripts[n].begin(), scripts[n].end());
        index.AddRow({20, n}, scripts[n], tx);
    }
    index.Show({{0, 40}});
    for (const char* order : {"asc", "desc"}) {
        for (const int verbosity : {0, 1, 2}) {
            const UniValue answer = List(ListParams(order, NullUniValue, UniValue(1000), NullUniValue, NullUniValue, UniValue(verbosity)));
            const std::string text = WriteChecked(answer);
            BOOST_CHECK(text.find(opreturn::test::HOSTILE_MARKER) == std::string::npos);
            BOOST_REQUIRE_EQUAL(answer["rows"].size(), scripts.size());
            for (size_t i = 0; i < scripts.size(); ++i) {
                const UniValue& row = answer["rows"][std::string(order) == "asc" ? i : scripts.size() - 1 - i];
                BOOST_CHECK_EQUAL(row["paid_by"]["script"].get_str(), HexStr(scripts[i]));
                BOOST_CHECK_EQUAL(row.exists("data"), verbosity >= 1);
                BOOST_CHECK_EQUAL(row.exists("script"), verbosity >= 2);
                if (verbosity >= 1) BOOST_CHECK_EQUAL(row["data"].get_str(), HexStr(ParseOpReturn(scripts[i]).data));
                if (verbosity >= 2) BOOST_CHECK_EQUAL(row["script"].get_str(), HexStr(scripts[i]));
            }
        }
    }
}

BOOST_FIXTURE_TEST_CASE(row_fields, ChainSetup)
{
    // A row's fields, as the help lists them, from the index's row and its transaction's brief.
    TxBrief tx = Brief(TxidOf({12, 0}));
    tx.n_in = 3;
    tx.n_out = 5;
    tx.n_rows = 2;
    tx.vsize = 321;
    tx.fee = 4500;
    RowView row;
    row.key = {12, 0};
    row.txpos = 4;
    row.vout = 2;
    row.value = 1234;
    row.tx = tx;
    const std::vector<unsigned char> script = TextScript("hello world");
    const ParsedScript parsed = ParseOpReturn(script);
    row.flags = parsed.flags;
    row.data_size = uint32_t(parsed.data_size);
    index.AddView(row, script);
    // A coinbase row, a peg-in transaction's row (no fee), and a row whose payer is unavailable.
    TxBrief coinbase = Brief(TxidOf({13, 0}));
    coinbase.paid_by_kind = PaidByKind::COINBASE;
    coinbase.paid_by.clear();
    coinbase.fee = -1;
    index.AddRow({13, 0}, TextScript("c"), coinbase);
    TxBrief pegin = Brief(TxidOf({14, 0}));
    pegin.tx_flags = TX_HAS_PEGIN;
    index.AddRow({14, 0}, TextScript("p"), pegin);
    TxBrief unavailable = Brief(TxidOf({15, 0}));
    unavailable.paid_by_kind = PaidByKind::UNAVAILABLE;
    unavailable.paid_by.clear();
    index.AddRow({15, 0}, TextScript("u"), unavailable);
    // The block's MWEB integrating transaction: its payer is "hogex", with no script.
    TxBrief hogex = Brief(TxidOf({16, 0}));
    hogex.paid_by_kind = PaidByKind::HOGEX;
    hogex.paid_by.clear();
    index.AddRow({16, 0}, TextScript("h"), hogex);
    index.Show({{0, 40}});

    const UniValue answer = List(ListParams("asc", NullUniValue, NullUniValue, UniValue(12), UniValue(16), UniValue(2)));
    const UniValue& first = answer["rows"][0];
    BOOST_CHECK_EQUAL(first["txid"].get_str(), TxidOf({12, 0}).GetHex());
    BOOST_CHECK_EQUAL(first["vout"].get_int(), 2);
    BOOST_CHECK_EQUAL(first["height"].get_int(), 12);
    BOOST_CHECK_EQUAL(first["blockhash"].get_str(), HashAt(12).GetHex());
    BOOST_CHECK_EQUAL(first["blocktime"].get_int64(), 1700000000);
    BOOST_CHECK_EQUAL(first["blockindex"].get_int(), 4);
    BOOST_CHECK_EQUAL(first["value"].getValStr(), "0.00001234");
    BOOST_CHECK_EQUAL(first["script_size"].get_int(), 13);
    BOOST_CHECK_EQUAL(first["data_size"].get_int(), 11);
    BOOST_CHECK_EQUAL(first["flags"].write(), "[\"push_only\",\"utf8\"]");
    BOOST_CHECK_EQUAL(first["inputs"].get_int(), 3);
    BOOST_CHECK_EQUAL(first["outputs"].get_int(), 5);
    BOOST_CHECK_EQUAL(first["opreturns"].get_int(), 2);
    BOOST_CHECK_EQUAL(first["vsize"].get_int(), 321);
    BOOST_CHECK_EQUAL(first["fee"].getValStr(), "0.00004500");
    BOOST_CHECK_EQUAL(first["paid_by"]["type"].get_str(), "script");
    BOOST_CHECK(first["paid_by"].exists("address"));
    BOOST_CHECK_EQUAL(first["paid_by"]["script"].get_str(), HexStr(tx.paid_by));
    BOOST_CHECK_EQUAL(first["data"].get_str(), "68656c6c6f20776f726c64");
    BOOST_CHECK_EQUAL(first["script"].get_str(), HexStr(script));
    const std::vector<std::string> keys{"txid", "vout", "height", "blockhash", "blocktime", "blockindex", "value", "script_size",
        "data_size", "flags", "inputs", "outputs", "opreturns", "vsize", "fee", "paid_by", "data", "script"};
    BOOST_CHECK(first.getKeys() == keys);
    BOOST_CHECK_EQUAL(answer["rows"][1]["paid_by"].write(), "{\"type\":\"coinbase\"}");
    BOOST_CHECK(!answer["rows"][1].exists("fee"));
    BOOST_CHECK(!answer["rows"][2].exists("fee"));
    BOOST_CHECK_EQUAL(answer["rows"][2]["paid_by"]["type"].get_str(), "script");
    BOOST_CHECK_EQUAL(answer["rows"][3]["paid_by"].write(), "{\"type\":\"unavailable\"}");
    BOOST_CHECK_EQUAL(answer["rows"][4]["paid_by"].write(), "{\"type\":\"hogex\"}");
    // The order of an answer's fields.
    BOOST_CHECK((answer.getKeys() == std::vector<std::string>{"tip", "range", "rows", "gaps", "more", "next"}));
}

BOOST_FIXTURE_TEST_CASE(tip_not_on_chain, ChainSetup)
{
    // An answer is built only from a state of the index whose tip block is on the active chain: while the index's
    // tip is a block the node has left, the call fails with -1, after building the answer twice; once the index
    // follows, it answers. An index behind the node on the same chain answers up to its tip.
    Message({30, 0}, "on the chain");
    index.SetBlock(40, uint256S("ab"), 0);
    index.Show({{0, 40}});
    for (const char* order : {"asc", "desc"}) {
        const Thrown thrown = ListError(ListParams(order));
        BOOST_CHECK_EQUAL(thrown.code, RPC_MISC_ERROR);
        BOOST_CHECK_EQUAL(thrown.message, "The chain changed while reading, try again");
    }
    Align();
    index.Show({{0, 38}});
    const UniValue answer = List(ListParams("desc"));
    BOOST_CHECK_EQUAL(answer["tip"]["height"].get_int(), 38);
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"30:0"});
}

BOOST_FIXTURE_TEST_CASE(one_chain_first_tip_check, ChainSetup)
{
    // The first tip check of the one-chain rule, alone: before a call reads, what it names and what it reads must be
    // of one chain. Here the index still shows blocks 36 to 40 of a branch the node left for a longer one, and the
    // cursor names block 37 of the new branch. Were that snapshot read, a switch back to the old branch during the
    // read would pass the second tip check, and the page would continue the new branch's cursor with the old
    // branch's rows. The call reads nothing of it and fails with -1.
    for (int32_t height = 36; height <= 40; ++height) Message({height, 0}, "old branch");
    index.Show({{0, 40}});
    const CBlockIndex* const fork = WITH_LOCK(cs_main, return ::ChainActive()[36]);
    Invalidate(fork);
    for (int i = 0; i < 6; ++i) CreateAndProcessBlock({}, CScript() << OP_TRUE << OP_TRUE);
    const CBlockIndex* const new_branch = WITH_LOCK(cs_main, return ::ChainActive()[36]);
    const UniValue cursor{EncodeCursor({false, 37, CURSOR_ROW_ASC_DONE, HashAt(37)})};
    size_t reads = 0;
    index.BeforeRead([&](const VisibilityRef&) {
        if (reads++ > 0) return;
        Invalidate(new_branch);
        {
            LOCK(cs_main);
            ResetBlockFailureFlags(const_cast<CBlockIndex*>(fork));
        }
        BlockValidationState state;
        BOOST_REQUIRE(ActivateBestChain(state, Params()));
    });
    const Thrown thrown = ListError(ListParams("asc", cursor));
    index.BeforeRead(nullptr);
    BOOST_CHECK_EQUAL(thrown.code, RPC_MISC_ERROR);
    BOOST_CHECK_EQUAL(thrown.message, "The chain changed while reading, try again");
    BOOST_CHECK_EQUAL(reads, 0U);
}

BOOST_FIXTURE_TEST_CASE(one_chain_second_tip_check, ChainSetup)
{
    // The second tip check of the one-chain rule, alone: what a call read must still be of the active chain when it
    // takes the hashes for its answer. Here the node replaces its tip block while the call reads: the page holds
    // a row of the old block 40, and would name the new block 40 for it and in its cursor. The call drops that
    // build; the next one finds the index's tip off the chain, and the call fails with -1.
    Message({30, 0}, "below the fork");
    Message({40, 0}, "in the replaced block");
    index.Show({{0, 40}});
    const CBlockIndex* const old_tip = Tip();
    size_t reads = 0;
    index.BeforeRead([&](const VisibilityRef&) {
        if (reads++ > 0) return;
        Invalidate(old_tip);
        CreateAndProcessBlock({}, CScript() << OP_TRUE << OP_TRUE);
    });
    const Thrown thrown = ListError(ListParams("asc"));
    index.BeforeRead(nullptr);
    BOOST_CHECK_EQUAL(thrown.code, RPC_MISC_ERROR);
    BOOST_CHECK_EQUAL(thrown.message, "The chain changed while reading, try again");
    BOOST_CHECK_EQUAL(Tip()->nHeight, 40);
    BOOST_CHECK(HashAt(40) != old_tip->GetBlockHash());
}

BOOST_FIXTURE_TEST_CASE(page_rebuilt_on_removal, ChainSetup)
{
    // A row that the index erases while a call reads is not returned: the removal counter moved, so the call reads
    // again with a new snapshot. When the counter moves in both builds the call fails with -1. A read that fails
    // because of a removal is read again; one that fails without a removal is error -20.
    Message({30, 0}, "stays");
    Message({31, 0}, "erased");
    index.Show({{0, 40}});
    bool erased = false;
    index.BeforeRead([&](const VisibilityRef&) {
        if (erased) return;
        erased = true;
        Erase(31, 31);
        index.Show({{0, 40}});
    });
    UniValue answer = List(ListParams("asc"));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"30:0"});
    const std::vector<VisibilityRef> snapshots = index.ReadSnapshots();
    BOOST_CHECK(snapshots.front()->generation < snapshots.back()->generation);

    index.BeforeRead([&](const VisibilityRef&) { index.RaiseRemovals(); });
    const Thrown thrown = ListError(ListParams("asc"));
    BOOST_CHECK_EQUAL(thrown.code, RPC_MISC_ERROR);
    BOOST_CHECK_EQUAL(thrown.message, "The chain changed while reading, try again");
    index.BeforeRead(nullptr);
    // A snapshot with the counter as it is now, as the index publishes after its removals.
    index.Show({{0, 40}});

    index.FailNext(FakeRecord::Read::ROWS);
    const Thrown failed = ListError(ListParams("asc"));
    BOOST_CHECK_EQUAL(failed.code, RPC_DATABASE_ERROR);
    BOOST_CHECK_EQUAL(failed.message, "The OP_RETURN index could not be read");
    // A script read that fails.
    index.AddRow({32, 0}, opreturn::test::MakeScript(5000, 'l'), Brief(TxidOf({32, 0})));
    index.Show({{0, 40}});
    index.FailNext(FakeRecord::Read::SCRIPT);
    BOOST_CHECK_EQUAL(ListError(ListParams("asc")).code, RPC_DATABASE_ERROR);
    // A failed read with a removal in it: read again, and answered.
    index.FailNext(FakeRecord::Read::ROWS);
    bool raised = false;
    index.BeforeRead([&](const VisibilityRef&) {
        if (raised) return;
        raised = true;
        index.RaiseRemovals();
        index.Show({{0, 40}});
    });
    answer = List(ListParams("asc"));
    BOOST_CHECK((Keys(answer) == std::vector<std::string>{"30:0", "32:0"}));
    index.BeforeRead(nullptr);
}

BOOST_FIXTURE_TEST_CASE(rebuild_state_and_limit, ChainSetup)
{
    // A call whose build was dropped looks at the index's state again before it builds once more: an index that
    // stopped or failed while the call read gives -1, not an answer from what it left. And a call builds at most
    // twice: one whose first two builds are dropped fails with -1, although a third would find nothing moved; one
    // whose first build alone is dropped answers.
    Message({30, 0}, "read");
    const std::vector<std::pair<State, std::string>> states{
        {State::STOPPED, "The OP_RETURN index is off"},
        {State::FAILED, "The OP_RETURN index has failed, see getopreturninfo"}};
    for (const auto& state : states) {
        index.SetState(State::RUNNING);
        index.Show({{0, 40}});
        bool moved = false;
        index.BeforeRead([&](const VisibilityRef&) {
            if (moved) return;
            moved = true;
            index.RaiseRemovals();
            index.SetState(state.first, state.first == State::FAILED ? FailReason::READ_FAILED : FailReason::NONE);
        });
        const Thrown thrown = ListError(ListParams("asc"));
        index.BeforeRead(nullptr);
        BOOST_CHECK(moved);
        BOOST_CHECK_EQUAL(thrown.code, RPC_MISC_ERROR);
        BOOST_CHECK_EQUAL(thrown.message, state.second);
    }

    index.SetState(State::RUNNING);
    index.Show({{0, 40}});
    for (const size_t dropped : {size_t{1}, size_t{2}}) {
        // Each build reads with a snapshot of its own; the first `dropped` of them see the counter move.
        std::set<uint64_t> builds;
        index.BeforeRead([&](const VisibilityRef& v) {
            if (!builds.insert(v->generation).second || builds.size() > dropped) return;
            index.RaiseRemovals();
            index.Show({{0, 40}});
        });
        const Thrown thrown = ListError(ListParams("asc"));
        index.BeforeRead(nullptr);
        BOOST_CHECK_EQUAL(builds.size(), 2U);
        BOOST_CHECK_EQUAL(thrown.message, dropped == 1 ? "" : "The chain changed while reading, try again");
    }
}

BOOST_FIXTURE_TEST_CASE(state_errors, ChainSetup)
{
    // The index's state, checked first: off, stopping or stopped, starting, failed: error -1; paused for lack of disk
    // space: an answer from what it wrote.
    Message({30, 0}, "kept");
    index.Show({{0, 40}});
    const std::vector<std::pair<State, std::string>> refused{
        {State::OFF, "The OP_RETURN index is off"}, {State::STOPPING, "The OP_RETURN index is off"},
        {State::STOPPED, "The OP_RETURN index is off"}, {State::OPENING, "The OP_RETURN index is starting, try again"}};
    for (const auto& state : refused) {
        index.SetState(state.first);
        const Thrown thrown = ListError(ListParams("asc"));
        BOOST_CHECK_EQUAL(thrown.code, RPC_MISC_ERROR);
        BOOST_CHECK_EQUAL(thrown.message, state.second);
    }
    index.SetState(State::FAILED, FailReason::WRITE_FAILED);
    BOOST_CHECK_EQUAL(ListError(ListParams("asc")).message, "The OP_RETURN index has failed, see getopreturninfo");
    // The state is checked before the arguments.
    BOOST_CHECK_EQUAL(ListError(ListParams("sideways")).message, "The OP_RETURN index has failed, see getopreturninfo");
    index.SetState(State::PAUSED_LOW_DISK);
    index.Show({{0, 40}});
    BOOST_CHECK(Keys(List(ListParams("asc"))) == std::vector<std::string>{"30:0"});
}

BOOST_FIXTURE_TEST_CASE(cursor_cases, ChainSetup)
{
    // Each case of a cursor against the active chain, for both of its forms (a cursor, and a block hash): valid when
    // its block is the chain's at its height; "node_behind" while the node reindexes, when its block is a known
    // descendant of the tip, or (a cursor only) unknown and above the tip; otherwise error -5.
    Message({35, 0}, "after the cursor");
    index.Show({{0, 40}});
    const int32_t tip = 40;
    const auto cursor_of = [](int32_t height, const uint256& hash) { return UniValue(EncodeCursor({false, height, CURSOR_ROW_ASC_DONE, hash})); };
    const auto behind = [&](const UniValue& answer, const UniValue& next) {
        BOOST_CHECK_EQUAL(answer["waiting"].write(), strprintf("{\"reason\":\"node_behind\",\"height\":%d}", tip + 1));
        BOOST_CHECK_EQUAL(answer["rows"].size(), 0U);
        BOOST_CHECK(!answer["more"].get_bool());
        BOOST_CHECK(!answer.exists("range"));
        BOOST_CHECK_EQUAL(answer["tip"]["height"].get_int(), tip);
        BOOST_CHECK_EQUAL(answer["next"].write(), next.write());
    };
    const auto reorged = [&](const UniValue& cursor) {
        const Thrown thrown = ListError(ListParams("asc", cursor));
        BOOST_CHECK_EQUAL(thrown.code, RPC_INVALID_ADDRESS_OR_KEY);
        BOOST_CHECK_EQUAL(thrown.message, "Cursor block is not in the active chain");
    };

    // A block of the active chain at its height: the page continues after it.
    BOOST_CHECK(Keys(List(ListParams("asc", cursor_of(30, HashAt(30))))) == std::vector<std::string>{"35:0"});
    BOOST_CHECK(Keys(List(ListParams("asc", UniValue(HashAt(30).GetHex())))) == std::vector<std::string>{"35:0"});
    // A block hash in order "desc" means its whole block is done: below it.
    BOOST_CHECK(Keys(List(ListParams("desc", UniValue(HashAt(36).GetHex())))) == std::vector<std::string>{"35:0"});
    BOOST_CHECK(Keys(List(ListParams("desc", UniValue(HashAt(35).GetHex())))).empty());

    // Not connected yet: a block the node knows as a descendant of its tip (only its header) waits.
    const CBlockIndex* const header = HeaderOnly();
    BOOST_REQUIRE(header && header->nHeight == tip + 1);
    behind(List(ListParams("asc", cursor_of(tip + 1, header->GetBlockHash()))), cursor_of(tip + 1, header->GetBlockHash()));
    behind(List(ListParams("asc", UniValue(header->GetBlockHash().GetHex()))), cursor_of(tip + 1, header->GetBlockHash()));
    // ... but named at another height than its own: -5.
    reorged(cursor_of(tip + 2, header->GetBlockHash()));

    // Unknown and above the tip (the node lost its newest blocks): a cursor waits; a block hash has no height, so
    // it is -5.
    const uint256 unknown = uint256S("1234");
    behind(List(ListParams("asc", cursor_of(tip + 5, unknown))), cursor_of(tip + 5, unknown));
    reorged(UniValue(unknown.GetHex()));
    // Unknown although the chain has passed its height: -5.
    reorged(cursor_of(tip, unknown));
    reorged(cursor_of(10, unknown));

    // While the node reindexes every cursor waits; a block hash it does not know has no cursor to hand back.
    fReindex = true;
    behind(List(ListParams("asc", cursor_of(tip, unknown))), cursor_of(tip, unknown));
    behind(List(ListParams("asc", UniValue(unknown.GetHex()))), NullUniValue);
    behind(List(ListParams("asc", UniValue(header->GetBlockHash().GetHex()))), cursor_of(tip + 1, header->GetBlockHash()));
    // A block of the chain is still valid: that case comes first.
    BOOST_CHECK(!List(ListParams("asc", UniValue(HashAt(30).GetHex()))).exists("waiting"));
    fReindex = false;

    // Off the chain: a block the node marked invalid, and a block of a branch the chain left, are -5.
    const CBlockIndex* const old_tip = Tip();
    const uint256 old_hash = old_tip->GetBlockHash();
    Invalidate(old_tip);
    reorged(cursor_of(tip, old_hash));
    reorged(UniValue(old_hash.GetHex()));
    // A new branch longer than the old one, and the old block valid again but not on the chain.
    CreateAndProcessBlock({}, CScript() << OP_TRUE << OP_TRUE);
    CreateAndProcessBlock({}, CScript() << OP_TRUE << OP_TRUE);
    {
        LOCK(cs_main);
        ResetBlockFailureFlags(const_cast<CBlockIndex*>(old_tip));
    }
    BlockValidationState state;
    BOOST_REQUIRE(ActivateBestChain(state, Params()));
    BOOST_REQUIRE(HashAt(tip) != old_hash);
    reorged(cursor_of(tip, old_hash));
    reorged(UniValue(old_hash.GetHex()));
    // The cursor of a block below the fork stays valid; the index is behind the node's new block here, so it is
    // aligned again first.
    Align();
    index.Show({{0, 40}});
    BOOST_CHECK(Keys(List(ListParams("asc", cursor_of(30, HashAt(30))))) == std::vector<std::string>{"35:0"});

    // The order of a cursor must be the call's; a cursor that is not one is refused.
    const UniValue desc_cursor{EncodeCursor({true, 30, CURSOR_ROW_DESC_DONE, HashAt(30)})};
    BOOST_CHECK_EQUAL(ListError(ListParams("asc", desc_cursor)).message, "order does not match the cursor");
    BOOST_CHECK_EQUAL(ListError(ListParams("desc", cursor_of(30, HashAt(30)))).message, "order does not match the cursor");
    BOOST_CHECK_EQUAL(ListError(ListParams("asc", UniValue("00" + HashAt(30).GetHex()))).message, "cursor is not valid");
}

BOOST_FIXTURE_TEST_CASE(follow_cases, ChainSetup)
{
    // A follower that works as the help says (Follower) holds, after every answer, exactly the outputs of the active
    // chain up to its cursor, each once, none of another branch and none whose payer is still pending, but those of
    // the heights it was told were gaps; through each case of following that the index's snapshots can show.
    Message({5, 0}, "first");
    Message({10, 0}, "second");
    index.Show({{0, 40}});
    Follower follower(*this);
    follower.Run();
    follower.Check("start");

    // New blocks: one with two rows; one without rows moves only the tip and the cursor.
    MineTo(41);
    Align();
    Message({41, 0}, "new");
    Message({41, 1}, "new too");
    index.Show({{0, 41}});
    BOOST_CHECK((Keys(follower.Run()) == std::vector<std::string>{"41:0", "41:1"}));
    follower.Check("new blocks");
    MineTo(42);
    Align();
    index.Show({{0, 42}});
    BOOST_CHECK(follower.Run()["rows"].empty());
    BOOST_CHECK_EQUAL(NextOf(follower.Run()).height, 42);

    // A page boundary inside a block: 1,500 rows, 1,000 an answer.
    MineTo(43);
    Align();
    for (uint32_t n = 0; n < 1500; ++n) Message({43, n}, "many");
    index.Show({{0, 43}});
    UniValue answer = follower.Step();
    BOOST_CHECK_EQUAL(answer["rows"].size(), 1000U);
    BOOST_CHECK(answer["more"].get_bool());
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 43, 999, HashAt(43)}));
    follower.Check("page boundary inside a block, first page");
    BOOST_CHECK_EQUAL(follower.Run()["rows"].size(), 500U);
    follower.Check("page boundary inside a block");

    // A block whose live write was dropped: 44 stays a hole while 45 is written. The follower waits at 44 and gets
    // nothing of 45 before 44.
    MineTo(45);
    Align();
    Message({44, 0}, "late");
    Message({45, 0}, "early");
    index.Show({{0, 43}, {45, 45}});
    answer = follower.Run();
    BOOST_CHECK(answer["rows"].empty());
    BOOST_CHECK_EQUAL(answer["waiting"].write(), "{\"reason\":\"pending\",\"height\":44}");
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 43, CURSOR_ROW_ASC_DONE, HashAt(43)}));
    follower.Check("dropped write, waiting");
    index.Show({{0, 45}});
    BOOST_CHECK((Keys(follower.Run()) == std::vector<std::string>{"44:0", "45:0"}));
    follower.Check("dropped write");

    // A block whose transactions' coins are not looked up yet: the page ends before the first such row, at a
    // cursor inside the block, and goes on once they are known; no row is ever stored "pending".
    MineTo(46);
    Align();
    Message({46, 0}, "known");
    Message({46, 1}, "pending", /*pending=*/true);
    Message({46, 2}, "pending too", /*pending=*/true);
    index.Show({{0, 46}});
    answer = follower.Run();
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"46:0"});
    BOOST_CHECK_EQUAL(answer["waiting"].write(), "{\"reason\":\"pending\",\"height\":46}");
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 46, 0, HashAt(46)}));
    follower.Check("payers pending, waiting");
    // Asked again before the look-up: the same cursor.
    BOOST_CHECK(NextOf(follower.Run()) == (Cursor{false, 46, 0, HashAt(46)}));
    Message({46, 1}, "pending");
    Message({46, 2}, "pending too");
    BOOST_CHECK((Keys(follower.Run()) == std::vector<std::string>{"46:1", "46:2"}));
    follower.Check("payers pending");

    // The index is built again: every height below its tip is pending, and the follower's cursor stands inside a
    // block. It gets its own cursor back until the index has read the block, then the block's next rows.
    MineTo(47);
    Align();
    Message({47, 0}, "rebuilt");
    Message({47, 1}, "rebuilt too");
    index.Show({{0, 47}});
    follower.Step();
    // A cursor inside block 47: stored in the middle of a page that ended at count, as after a page boundary inside a block.
    const UniValue inside{EncodeCursor({false, 47, 0, HashAt(47)})};
    MineTo(48);
    Align();
    index.Show({{48, 48}}, -1, 48);
    answer = List(ListParams("asc", inside, UniValue(1000)));
    BOOST_CHECK(answer["rows"].empty());
    BOOST_CHECK_EQUAL(answer["waiting"]["height"].get_int(), 47);
    BOOST_CHECK_EQUAL(answer["next"].get_str(), inside.get_str());
    index.Show({{0, 48}});
    answer = List(ListParams("asc", inside, UniValue(1000)));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"47:1"});
    follower.Run();
    follower.Check("index built again");

    // Heights whose blocks were pruned before the index read them: reported and passed.
    MineTo(52);
    Align();
    Message({49, 0}, "pruned away");
    Message({52, 0}, "after the gap");
    index.SetGapReason({49, 51}, GapReason::PRUNED);
    index.Show({{0, 48}, {52, 52}});
    answer = follower.Run();
    BOOST_CHECK_EQUAL(GapsText(answer["gaps"]), "49-51 pruned");
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"52:0"});
    follower.Check("pruned heights");

    // The floor rises past the cursor: the heights below it are reported as trimmed.
    MineTo(56);
    Align();
    Message({54, 0}, "trimmed away");
    Message({56, 0}, "above the floor");
    index.Show({{0, 48}, {52, 56}}, 55);
    answer = follower.Run();
    BOOST_CHECK_EQUAL(GapsText(answer["gaps"]), "53-54 trimmed");
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"56:0"});
    follower.Check("floor past the cursor");

    // The node has connected a block the index has not written yet: the page says so, and the follower asks again
    // soon; once the index has written it, its rows come.
    MineTo(57);
    Align();
    answer = follower.Run();
    BOOST_CHECK_EQUAL(answer["waiting"].write(), "{\"reason\":\"pending\",\"height\":57}");
    BOOST_CHECK_EQUAL(NextOf(answer).height, 56);
    Message({57, 0}, "written late");
    index.Show({{0, 48}, {52, 57}}, 55);
    BOOST_CHECK(Keys(follower.Run()) == std::vector<std::string>{"57:0"});
    follower.Check("node ahead of the index");

    // A reorganisation below the cursor: blocks 55 to 57 are replaced. The follower's cursor fails with -5, its
    // newest stored blocks too, until a block below the fork is accepted; it drops what it held above that block.
    const CBlockIndex* const fork = WITH_LOCK(cs_main, return ::ChainActive()[55]);
    Invalidate(fork);
    for (int i = 0; i < 4; ++i) CreateAndProcessBlock({}, CScript() << OP_TRUE << OP_2);
    BOOST_REQUIRE_EQUAL(Tip()->nHeight, 58);
    Align();
    Erase(55, 57);
    Message({55, 0}, "new branch");
    Message({58, 0}, "new branch too");
    index.Show({{0, 48}, {52, 58}}, 55);
    answer = follower.Run();
    follower.Check("reorganisation below the cursor");
    // A second reorganisation between two calls: the same, again.
    Invalidate(WITH_LOCK(cs_main, return ::ChainActive()[57]));
    for (int i = 0; i < 3; ++i) CreateAndProcessBlock({}, CScript() << OP_TRUE << OP_3);
    Align();
    Erase(57, 58);
    Message({59, 0}, "third branch");
    index.Show({{0, 48}, {52, 59}}, 55);
    follower.Run();
    follower.Check("second reorganisation");

    // A restart on the same chain: nothing changes for the cursor.
    BOOST_CHECK(follower.Run()["rows"].empty());
    follower.Check("restart");
}

BOOST_FIXTURE_TEST_CASE(follow_from_above_tip, ChainSetup)
{
    // A follower that starts above the index's tip gets empty pages and a cursor at the tip until the index
    // gets there; then the rows from its from_height on.
    Message({30, 0}, "below");
    index.Show({{0, 40}});
    Follower follower(*this, 45);
    UniValue answer = follower.Run();
    BOOST_CHECK(answer["rows"].empty());
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 40, CURSOR_ROW_ASC_DONE, HashAt(40)}));
    MineTo(46);
    Align();
    Message({46, 0}, "above");
    index.Show({{0, 46}});
    BOOST_CHECK(Keys(follower.Run()) == std::vector<std::string>{"46:0"});
}

BOOST_FIXTURE_TEST_CASE(real_index_tip_not_on_chain, ChainSetup)
{
    // With the real index: the node replaces its last two blocks while the index's worker is held, so the index's tip
    // is a block the node has left. A call waits for the index, at most its budget, and fails with -1 rather than
    // answer from the old branch; once the worker has applied the change, the call answers from the new branch.
    auto hold = std::make_shared<WorkerHold>();
    RecordTestHooks hooks;
    hooks.hold = hold;
    Options options;
    options.record = true;
    options.explicit_options = EXPLICIT_RECORD;
    const auto record = std::make_shared<Record>(GetDataDir() / "rpc_tests_index", options, hooks);
    record->load();
    record->start();
    const auto written = [&] { return record->getVisibility()->live_tip_hash == Tip()->GetBlockHash(); };
    for (const char* text : {"old 1", "old 2", "old 3"}) {
        const std::vector<unsigned char> script = TextScript(text);
        CreateAndProcessBlock({}, CScript(script.begin(), script.end()));
    }
    BOOST_REQUIRE(WaitFor(written));
    UniValue answer = ListAnswer(*record, ListParams("desc", NullUniValue, UniValue(3)));
    BOOST_CHECK_EQUAL(answer["rows"].size(), 3U);
    BOOST_CHECK_EQUAL(answer["rows"][0]["paid_by"]["type"].get_str(), "coinbase");

    hold->Close();
    Invalidate(Tip());
    Invalidate(Tip());
    for (const char* text : {"new 1", "new 2"}) {
        const std::vector<unsigned char> script = TextScript(text);
        CreateAndProcessBlock({}, CScript(script.begin(), script.end()));
    }
    BOOST_REQUIRE(hold->WaitUntilHeld(std::chrono::seconds{20}));
    const auto start = std::chrono::steady_clock::now();
    const Thrown thrown = Catch([&] { ListAnswer(*record, ListParams("asc")); });
    const auto waited = std::chrono::steady_clock::now() - start;
    BOOST_CHECK_EQUAL(thrown.code, RPC_MISC_ERROR);
    BOOST_CHECK_EQUAL(thrown.message, "The chain changed while reading, try again");
    // All its waits together take at most the budget: here the whole of it, as the worker stays held.
    BOOST_CHECK_LT(std::chrono::duration_cast<std::chrono::milliseconds>(waited).count(),
                   (WAIT_BUDGET + std::chrono::seconds{2}).count());

    hold->Open();
    BOOST_REQUIRE(WaitFor(written));
    answer = ListAnswer(*record, ListParams("desc", NullUniValue, UniValue(2)));
    BOOST_CHECK_EQUAL(answer["rows"].size(), 2U);
    for (size_t i = 0; i < answer["rows"].size(); ++i) {
        BOOST_CHECK_EQUAL(answer["rows"][i]["blockhash"].get_str(), HashAt(answer["rows"][i]["height"].get_int()).GetHex());
        BOOST_CHECK_EQUAL(answer["rows"][i]["data"].get_str(), HexStr(std::string(i == 0 ? "new 2" : "new 1")));
    }
    record->stop();
}

BOOST_FIXTURE_TEST_CASE(calls_write_nothing, ChainSetup)
{
    // With the real index: the calls change nothing of it. After each call, with arguments of every kind and wrong
    // ones, its status is the same, and once its worker is idle again its files are the same byte for byte and it
    // has written no batch.
    std::atomic<size_t> batches{0};
    RecordTestHooks hooks;
    hooks.before_write = [&](const BatchInfo&) { ++batches; };
    Options options;
    options.record = true;
    options.explicit_options = EXPLICIT_RECORD;
    const fs::path dir = GetDataDir() / "rpc_tests_index";
    const auto record = std::make_shared<Record>(dir, options, hooks);
    record->load();
    record->start();
    for (const char* text : {"one", "two", "three"}) {
        const std::vector<unsigned char> script = TextScript(text);
        CreateAndProcessBlock({}, CScript(script.begin(), script.end()));
    }
    const auto idle = [&] { return InfoAnswer(*record)["synced"].get_bool(); };
    BOOST_REQUIRE(WaitFor(idle));
    const auto files = [&] {
        std::map<std::string, std::string> contents;
        for (const fs::directory_entry& entry : fs::directory_iterator(dir)) {
            fsbridge::ifstream file(entry.path(), std::ios::binary);
            contents[entry.path().filename().string()] = std::string(std::istreambuf_iterator<char>(file), {});
        }
        return contents;
    };
    const std::map<std::string, std::string> files_before = files();
    const std::string info_before = InfoAnswer(*record).write();
    const size_t batches_before = batches.load();
    const std::vector<UniValue> calls{
        ListParams("asc"), ListParams("desc"),
        ListParams("asc", NullUniValue, UniValue(1), NullUniValue, NullUniValue, UniValue(2)),
        ListParams("desc", NullUniValue, UniValue(2), UniValue(10), UniValue(42), UniValue(0)),
        ListParams("asc", UniValue(HashAt(41).GetHex())), ListParams("desc", UniValue(HashAt(42).GetHex())),
        ListParams("ascending"), ListParams("asc", UniValue("<b>")), ListParams("asc", NullUniValue, UniValue(0))};
    for (const UniValue& params : calls) {
        Catch([&] { ListAnswer(*record, params); });
        BOOST_CHECK_EQUAL(InfoAnswer(*record).write(), info_before);
    }
    BOOST_REQUIRE(WaitFor(idle));
    BOOST_CHECK(files() == files_before);
    BOOST_CHECK_EQUAL(batches.load(), batches_before);
    record->stop();
}

BOOST_FIXTURE_TEST_CASE(record_behind_waits, ChainSetup)
{
    // A page that reaches the index's tip while the node has the next block says "waiting" pending at that
    // height, with or without a to_height above the tip, and not when to_height ends the page first.
    index.Show({{0, 38}});
    UniValue answer = List(ListParams("asc"));
    BOOST_CHECK_EQUAL(answer["waiting"].write(), "{\"reason\":\"pending\",\"height\":39}");
    BOOST_CHECK(!answer["more"].get_bool());
    BOOST_CHECK_EQUAL(NextOf(answer).height, 38);
    BOOST_CHECK_EQUAL(List(ListParams("asc", NullUniValue, NullUniValue, NullUniValue, UniValue(100)))["waiting"]["height"].get_int(), 39);
    BOOST_CHECK(!List(ListParams("asc", NullUniValue, NullUniValue, NullUniValue, UniValue(38))).exists("waiting"));
    // A cursor ahead of the index on the node's chain: the page starts beyond the bounds and waits at its start.
    answer = List(ListParams("asc", UniValue(EncodeCursor({false, 39, CURSOR_ROW_ASC_DONE, HashAt(39)}))));
    BOOST_CHECK_EQUAL(answer["waiting"]["height"].get_int(), 40);
    // Order "desc" never waits.
    BOOST_CHECK(!List(ListParams("desc")).exists("waiting"));
    index.Show({{0, 40}});
    BOOST_CHECK(!List(ListParams("asc")).exists("waiting"));
}

BOOST_FIXTURE_TEST_CASE(no_cs_main_while_reading, ChainSetup)
{
    // The call never holds cs_main while it reads the index: from inside every read, another thread can take it.
    for (uint32_t n = 0; n < 70; ++n) Message({30, n}, "read");
    index.AddRow({31, 0}, opreturn::test::MakeScript(5000, 's'), Brief(TxidOf({31, 0})));
    index.Show({{0, 40}});
    size_t reads = 0;
    bool held = false;
    index.BeforeRead([&](const VisibilityRef&) {
        ++reads;
        std::thread other([&] {
            TRY_LOCK(cs_main, locked);
            if (!locked) held = true;
        });
        other.join();
    });
    for (const char* order : {"asc", "desc"}) List(ListParams(order, NullUniValue, UniValue(1000), NullUniValue, NullUniValue, UniValue(2)));
    index.BeforeRead(nullptr);
    BOOST_CHECK_GE(reads, 4U);
    BOOST_CHECK(!held);
}

BOOST_FIXTURE_TEST_CASE(list_errors_are_constants, ChainSetup)
{
    // Every wrong argument of listopreturns, of every shape, gets its one constant message, and no answer or error
    // holds what was sent; the first wrong argument decides. The calls ask the index for no switch.
    Message({30, 0}, "x");
    index.Show({{0, 40}});
    const std::string cursor_message{"cursor is not valid"};
    for (const UniValue& value : WrongShapes()) {
        if (value.isStr() && value.get_str().empty()) continue;
        const Thrown thrown = ListError(ListParams("asc", value));
        BOOST_CHECK_EQUAL(thrown.code, RPC_INVALID_PARAMETER);
        BOOST_CHECK_EQUAL(thrown.message, cursor_message);
    }
    for (const UniValue& value : WrongNumbers()) BOOST_CHECK_EQUAL(ListError(ListParams("asc", value)).message, cursor_message);
    for (const std::string& text : {std::string(83, '0'), std::string(85, '0'), std::string(63, 'a'), std::string(65, 'a'),
                                    "02" + std::string(82, '0'), "0102" + std::string(80, '0'), "0100ffffffff00000000" + std::string(64, '0')}) {
        BOOST_CHECK_EQUAL(ListError(ListParams("asc", UniValue(text))).message, cursor_message);
    }
    // Several wrong arguments: the first one's message.
    BOOST_CHECK_EQUAL(ListError(ListParams("up", UniValue("bad"), UniValue(0))).message, "order must be \"asc\" or \"desc\"");
    BOOST_CHECK_EQUAL(ListError(ListParams("asc", UniValue("bad"), UniValue(0))).message, cursor_message);
    BOOST_CHECK_EQUAL(ListError(ListParams("asc", NullUniValue, UniValue(0), UniValue(-1))).message, "count must be a whole number from 1 to 1000");
    BOOST_CHECK_EQUAL(ListError(ListParams("asc", NullUniValue, UniValue(1), UniValue(-1), NullUniValue, UniValue(3))).message,
                      "from_height and to_height must be whole numbers from 0 to 2147483647, and from_height must not be above to_height");
    BOOST_CHECK_EQUAL(ListError(ListParams("asc", NullUniValue, UniValue(1), UniValue(1), NullUniValue, UniValue(3))).message, "verbosity must be 0, 1 or 2");
    // Null for every optional argument is "not given", as a call with named arguments sends it; and "" for the cursor.
    BOOST_CHECK(Keys(List(ListParams("asc", UniValue("")))) == std::vector<std::string>{"30:0"});

    // No echo: a marker in any argument is in no answer and no error.
    for (const opreturn::test::HostileSample& sample : opreturn::test::HostileCorpus()) {
        const UniValue value{std::string(sample.bytes.begin(), sample.bytes.end())};
        for (const UniValue& params : {ListParams(value.get_str()), ListParams("asc", value), ListParams("asc", NullUniValue, value),
                                       ListParams("asc", NullUniValue, NullUniValue, value), ListParams("asc", NullUniValue, NullUniValue, NullUniValue, value),
                                       ListParams("asc", NullUniValue, NullUniValue, NullUniValue, NullUniValue, value)}) {
            const Thrown thrown = ListError(params);
            BOOST_CHECK_EQUAL(thrown.code, RPC_INVALID_PARAMETER);
            BOOST_CHECK(thrown.message.find(opreturn::test::HOSTILE_MARKER) == std::string::npos);
            BOOST_CHECK(IsPrintableAscii(thrown.message));
        }
    }
    BOOST_CHECK(index.Requests().empty());
}

// ---- getblockopreturns ----

namespace {

//! The params of a call of getblockopreturns.
UniValue BlockParams(const UniValue& hash, const UniValue& verbosity = NullUniValue)
{
    UniValue params(UniValue::VARR);
    params.push_back(hash);
    params.push_back(verbosity);
    return params;
}

//! The call with a short budget for waiting, as ChainSetup::List.
UniValue Block(interfaces::OpReturnRecord& index, const uint256& hash, const UniValue& verbosity = NullUniValue)
{
    return BlockAnswer(index, BlockParams(UniValue(hash.GetHex()), verbosity), std::chrono::milliseconds{50});
}

/**
 * How much the heap grew at most while `call` ran and its answer was written, as far as the test can see: sampled
 * before each read of the index, after the reads (in getRemovals, with what was read still held), after the call
 * (its answer) and after the answer was written. What was read is held while the answer is made from it, so their
 * sum counts too. 0 where the C library does not say. `answer` is the call's answer.
 */
size_t HeapGrowth(FakeRecord& index, const std::function<UniValue()>& call, UniValue& answer)
{
    answer.setNull();
    const size_t before = HeapInUse();
    const auto grew = [&](size_t now) { return now > before ? now - before : 0; };
    size_t peak = 0;
    size_t read = 0;
    index.BeforeRead([&](const VisibilityRef&) { peak = std::max(peak, grew(HeapInUse())); });
    index.BeforeGetRemovals([&] { read = std::max(read, grew(HeapInUse())); });
    answer = call();
    const size_t answered = grew(HeapInUse());
    const std::string written = answer.write();
    peak = std::max({peak, read + answered, grew(HeapInUse())});
    index.BeforeRead(nullptr);
    index.BeforeGetRemovals(nullptr);
    return before > 0 ? peak : 0;
}

//! A call of the node's own rpc table, for the calls of the tree that check an answer (verifytxoutproof).
UniValue CallNode(const std::string& method, const UniValue& params)
{
    const util::Ref context;
    JSONRPCRequest request(context);
    request.strMethod = method;
    request.params = params;
    return tableRPC.execute(request);
}

//! A transaction that spends the first output of a coinbase of TestChain100Setup (a coin of its key) and has
//! `rows` OP_RETURN outputs and one output that is not one.
CMutableTransaction Spend(const CTransactionRef& coinbase, const CKey& key, int rows)
{
    CMutableTransaction tx;
    tx.vin.emplace_back(COutPoint(coinbase->GetHash(), 0));
    for (int i = 0; i < rows; ++i) {
        const std::vector<unsigned char> script = TextScript(strprintf("row %d", i));
        tx.vout.emplace_back(0, CScript(script.begin(), script.end()));
    }
    tx.vout.emplace_back(coinbase->vout[0].nValue - 10000, CScript() << OP_TRUE);
    const uint256 hash = SignatureHash(coinbase->vout[0].scriptPubKey, tx, 0, SIGHASH_ALL, coinbase->vout[0].nValue, SigVersion::BASE);
    std::vector<unsigned char> signature;
    BOOST_REQUIRE(key.Sign(hash, signature));
    signature.push_back(uint8_t(SIGHASH_ALL));
    tx.vin[0].scriptSig = CScript() << signature;
    return tx;
}

} // namespace

BOOST_FIXTURE_TEST_CASE(block_rows_and_fields, ChainSetup)
{
    // A block's rows in block order, with the facts of the block from the block index, at each verbosity; each row as
    // listopreturns writes it; and a block that the index shows without rows.
    Message({30, 0}, "first");
    Message({30, 1}, "second", /* pending */ true);
    Message({31, 0}, "next block");
    index.Show({{0, 35}});
    const uint256 hash = HashAt(30);
    const CBlockIndex* const block = WITH_LOCK(cs_main, return ::ChainActive()[30]);
    for (const int verbosity : {0, 1, 2}) {
        const UniValue answer = Block(index, hash, UniValue(verbosity));
        WriteChecked(answer);
        BOOST_CHECK_EQUAL(answer["hash"].get_str(), hash.GetHex());
        BOOST_CHECK_EQUAL(answer["height"].get_int(), 30);
        BOOST_CHECK_EQUAL(answer["time"].get_int64(), block->GetBlockTime());
        BOOST_CHECK_EQUAL(answer["confirmations"].get_int(), Tip()->nHeight - 30 + 1);
        BOOST_CHECK_EQUAL(answer["nTx"].get_int64(), int64_t(block->nTx));
        BOOST_CHECK(answer["recorded"].get_bool());
        BOOST_CHECK(!answer.exists("reason"));
        BOOST_CHECK_EQUAL(answer["opreturns"].get_int(), 2);
        // Also the row whose payer is still being looked up: the block as it is now.
        BOOST_CHECK(Keys(answer) == (std::vector<std::string>{"30:0", "30:1"}));
        BOOST_CHECK_EQUAL(answer["rows"][1]["paid_by"]["type"].get_str(), "pending");
        BOOST_CHECK(!answer["more"].get_bool());
        BOOST_CHECK(!answer.exists("next"));
        BOOST_CHECK_EQUAL(answer.exists("proof"), verbosity == 2);
        const UniValue list = List(ListParams("desc", NullUniValue, NullUniValue, UniValue(30), UniValue(30), UniValue(verbosity)));
        BOOST_REQUIRE_EQUAL(list["rows"].size(), 2U);
        BOOST_CHECK_EQUAL(answer["rows"][0].write(), list["rows"][1].write());
        BOOST_CHECK_EQUAL(answer["rows"][1].write(), list["rows"][0].write());
        BOOST_CHECK_EQUAL(answer["rows"][0].exists("data"), verbosity >= 1);
        BOOST_CHECK_EQUAL(answer["rows"][0].exists("script"), verbosity == 2);
    }
    // A height the index shows without rows: recorded, no rows and no proof. The hash may be in upper case.
    const UniValue empty = BlockAnswer(index, BlockParams(UniValue(ToUpper(HashAt(32).GetHex())), UniValue(2)), std::chrono::milliseconds{50});
    BOOST_CHECK(empty["recorded"].get_bool());
    BOOST_CHECK_EQUAL(empty["opreturns"].get_int(), 0);
    BOOST_CHECK(empty["rows"].empty());
    BOOST_CHECK(!empty["more"].get_bool());
    BOOST_CHECK(!empty.exists("proof"));
    BOOST_CHECK(index.Requests().empty());
}

BOOST_FIXTURE_TEST_CASE(block_not_recorded, ChainSetup)
{
    // A block the index does not show: "recorded" false with the reason of its height, as getopreturninfo names the
    // gaps, no "opreturns", and no rows although the index holds some at that height.
    for (const int32_t height : {5, 21, 23, 24, 26, 38}) Message({height, 0}, "hidden");
    index.SetGapReason({21, 22}, GapReason::PRUNED);
    index.SetGapReason({23, 23}, GapReason::UNREADABLE);
    index.SetGapReason({24, 24}, GapReason::SKIPPED);
    index.Show({{0, 20}, {27, 35}}, /* floor */ 8);
    for (const auto& expected : std::vector<std::pair<int32_t, std::string>>{
             {5, "trimmed"}, {21, "pruned"}, {23, "unreadable"}, {24, "skipped"}, {26, "pending"}, {38, "pending"}}) {
        const UniValue answer = Block(index, HashAt(expected.first), UniValue(2));
        WriteChecked(answer);
        BOOST_CHECK_EQUAL(answer["height"].get_int(), expected.first);
        BOOST_CHECK(!answer["recorded"].get_bool());
        BOOST_CHECK_EQUAL(answer["reason"].get_str(), expected.second);
        BOOST_CHECK(!answer.exists("opreturns"));
        BOOST_CHECK(answer["rows"].empty());
        BOOST_CHECK(!answer["more"].get_bool());
        BOOST_CHECK(!answer.exists("next"));
        BOOST_CHECK(!answer.exists("proof"));
    }
    // An index without a tip yet: every block is pending.
    FakeRecord empty;
    BOOST_CHECK_EQUAL(Block(empty, HashAt(5))["reason"].get_str(), "pending");
}

BOOST_FIXTURE_TEST_CASE(block_next_stays_in_block, ChainSetup)
{
    // A block of more rows than an answer holds: 1000 rows, "more", and a cursor with which listopreturns returns the
    // rest of the block and stops at its end when from_height and to_height are the block's. "more" is exact: a block
    // of exactly 1000 rows has none. The byte budget of listopreturns ends a page too.
    for (uint32_t n = 0; n < 1500; ++n) index.AddRow({30, n}, TextScript("b"), Brief(TxidOf({30, n})));
    for (uint32_t n = 0; n < 3; ++n) Message({31, n}, "after");
    for (uint32_t n = 0; n < 1000; ++n) index.AddRow({32, n}, TextScript("c"), Brief(TxidOf({32, n})));
    for (uint32_t n = 0; n < 12; ++n) index.AddRow({33, n}, opreturn::test::MakeScript(100000, 'd'), Brief(TxidOf({33, n})));
    index.Show({{0, 35}});

    const UniValue first = Block(index, HashAt(30), UniValue(0));
    BOOST_CHECK_EQUAL(first["rows"].size(), 1000U);
    BOOST_CHECK_EQUAL(first["opreturns"].get_int(), 1500);
    BOOST_CHECK(first["more"].get_bool());
    const Cursor next = NextOf(first);
    BOOST_CHECK(!next.desc);
    BOOST_CHECK_EQUAL(next.height, 30);
    BOOST_CHECK_EQUAL(next.row, 999U);
    BOOST_CHECK(next.block_hash == HashAt(30));
    const UniValue rest = List(ListParams("asc", first["next"], UniValue(1000), UniValue(30), UniValue(30), UniValue(0)));
    std::vector<std::string> expected;
    for (uint32_t n = 1000; n < 1500; ++n) expected.push_back(strprintf("30:%d", n));
    BOOST_CHECK(Keys(rest) == expected);
    BOOST_CHECK(!rest["more"].get_bool());

    const UniValue exact = Block(index, HashAt(32), UniValue(0));
    BOOST_CHECK_EQUAL(exact["rows"].size(), 1000U);
    BOOST_CHECK(!exact["more"].get_bool());
    BOOST_CHECK(!exact.exists("next"));

    // At verbosity 1 each row counts its script and its payer's: ten rows fit, the eleventh does not.
    const UniValue budget = Block(index, HashAt(33), UniValue(1));
    BOOST_CHECK_EQUAL(budget["rows"].size(), 10U);
    BOOST_CHECK_EQUAL(budget["opreturns"].get_int(), 12);
    BOOST_CHECK(budget["more"].get_bool());
    BOOST_CHECK_EQUAL(NextOf(budget).row, 9U);
}

BOOST_FIXTURE_TEST_CASE(block_many_rows_cost, ChainSetup)
{
    // A block with very many rows costs one answer's worth: at most 1000 rows are read and returned, in at most
    // 16 ranges of READ_RANGE_ROWS rows, besides the one read of the block's entry.
    for (uint32_t n = 0; n < 50000; ++n) index.AddRow({30, n}, TextScript("m"), Brief(TxidOf({30, n})));
    index.Show({{0, 35}});
    size_t reads = 0;
    index.BeforeRead([&](const VisibilityRef&) { ++reads; });
    const UniValue answer = Block(index, HashAt(30), UniValue(2));
    index.BeforeRead(nullptr);
    BOOST_CHECK_EQUAL(answer["rows"].size(), size_t(MAX_COUNT));
    BOOST_CHECK_EQUAL(answer["opreturns"].get_int(), 50000);
    BOOST_CHECK(answer["more"].get_bool());
    BOOST_CHECK_LE(reads, 1 + (size_t(MAX_COUNT) + opreturn::rpc::READ_RANGE_ROWS - 1) / opreturn::rpc::READ_RANGE_ROWS);
    BOOST_CHECK_LT(WriteChecked(answer).size(), 2U << 20);
}

BOOST_FIXTURE_TEST_CASE(block_peak_memory, ChainSetup)
{
    // The blocks that make getblockopreturns read the most for what it returns, with its peak memory: 320 outputs of
    // 100,000 bytes without data at verbosity 1, of which it returns 10, about 1 MB, under 8 MB as listopreturns'
    // page of the same rows; and one output of 998,000 bytes at verbosity 2, its data and script in hex and the
    // proof, under 17 MB (listopreturns' 16 MB for such an output, and the proof).
    const std::vector<unsigned char> no_data = NoDataScript(100000);
    for (uint32_t n = 0; n < 320; ++n) index.AddRow({30, n}, no_data, Brief(TxidOf({30, n})));
    index.AddRow({31, 0}, opreturn::test::MakeScript(998000, 'b'), Brief(TxidOf({31, 0})));
    index.Show({{0, 40}});
    UniValue many;
    const size_t many_grew = HeapGrowth(index, [&] { return Block(index, HashAt(30), UniValue(1)); }, many);
    BOOST_CHECK_EQUAL(many["rows"].size(), 10U);
    BOOST_CHECK(many["more"].get_bool());
    UniValue large;
    const size_t large_grew = HeapGrowth(index, [&] { return Block(index, HashAt(31), UniValue(2)); }, large);
    BOOST_CHECK_EQUAL(large["rows"].size(), 1U);
    BOOST_CHECK(large.exists("proof"));
    BOOST_TEST_MESSAGE(strprintf("getblockopreturns: 320 outputs without data: heap grew by at most %u bytes; one output "
                                 "of 998,000 bytes: %u bytes", many_grew, large_grew));
    BOOST_CHECK_LT(many_grew, 8U << 20);
    BOOST_CHECK_LT(large_grew, 17U << 20);
}

BOOST_FIXTURE_TEST_CASE(block_errors, ChainSetup)
{
    // The errors of getblockopreturns: the argument checks in the order of the positions, a block the node does not
    // know, a block that is not on the active chain (left it, or only a header), and an index that cannot answer.
    Message({30, 0}, "x");
    index.Show({{0, 35}});
    const auto error = [&](const UniValue& params) {
        return Catch([&] { BlockAnswer(index, params, std::chrono::milliseconds{50}); });
    };
    const Thrown no_hash = error(BlockParams(NullUniValue));
    BOOST_CHECK_EQUAL(no_hash.code, RPC_INVALID_PARAMETER);
    BOOST_CHECK_EQUAL(no_hash.message, "blockhash must be 64 hex digits");
    BOOST_CHECK_EQUAL(error(BlockParams(UniValue("bad"), UniValue(3))).message, "blockhash must be 64 hex digits");
    const Thrown verbosity = error(BlockParams(UniValue(HashAt(30).GetHex()), UniValue(3)));
    BOOST_CHECK_EQUAL(verbosity.code, RPC_INVALID_PARAMETER);
    BOOST_CHECK_EQUAL(verbosity.message, "verbosity must be 0, 1 or 2");

    const Thrown unknown = error(BlockParams(UniValue(std::string(64, 'a'))));
    BOOST_CHECK_EQUAL(unknown.code, RPC_INVALID_ADDRESS_OR_KEY);
    BOOST_CHECK_EQUAL(unknown.message, "Block not found");
    const CBlockIndex* const header = HeaderOnly();
    const Thrown header_only = error(BlockParams(UniValue(header->GetBlockHash().GetHex())));
    BOOST_CHECK_EQUAL(header_only.code, RPC_INVALID_ADDRESS_OR_KEY);
    BOOST_CHECK_EQUAL(header_only.message, "Block is not in the active chain");
    const uint256 left = Tip()->GetBlockHash();
    Invalidate(Tip());
    BOOST_CHECK_EQUAL(error(BlockParams(UniValue(left.GetHex()))).message, "Block is not in the active chain");

    for (const auto& state : std::vector<std::pair<State, std::string>>{
             {State::OFF, "The OP_RETURN index is off"}, {State::OPENING, "The OP_RETURN index is starting, try again"},
             {State::FAILED, "The OP_RETURN index has failed, see getopreturninfo"}}) {
        index.SetState(state.first, state.first == State::FAILED ? FailReason::READ_FAILED : FailReason::NONE);
        const Thrown thrown = error(BlockParams(UniValue(HashAt(30).GetHex())));
        BOOST_CHECK_EQUAL(thrown.code, RPC_MISC_ERROR);
        BOOST_CHECK_EQUAL(thrown.message, state.second);
    }
    index.SetState(State::RUNNING);
    index.Show({{0, 35}});
    // A read that fails: error -20; the next call answers.
    index.FailNext(FakeRecord::Read::BLOCK);
    const Thrown unreadable = error(BlockParams(UniValue(HashAt(30).GetHex())));
    BOOST_CHECK_EQUAL(unreadable.code, RPC_DATABASE_ERROR);
    BOOST_CHECK_EQUAL(unreadable.message, "The OP_RETURN index could not be read");
    BOOST_CHECK_EQUAL(Block(index, HashAt(30))["rows"].size(), 1U);

    // No echo: a marker in either argument is in no error.
    for (const opreturn::test::HostileSample& sample : opreturn::test::HostileCorpus()) {
        const UniValue value{std::string(sample.bytes.begin(), sample.bytes.end())};
        for (const UniValue& params : {BlockParams(value), BlockParams(UniValue(HashAt(30).GetHex()), value)}) {
            const Thrown thrown = error(params);
            BOOST_CHECK_EQUAL(thrown.code, RPC_INVALID_PARAMETER);
            BOOST_CHECK(thrown.message.find(opreturn::test::HOSTILE_MARKER) == std::string::npos);
        }
    }
    BOOST_CHECK(index.Requests().empty());
}

BOOST_FIXTURE_TEST_CASE(block_no_cs_main_while_reading, ChainSetup)
{
    // getblockopreturns never holds cs_main while it reads the index: from inside every read, another thread can
    // take it.
    for (uint32_t n = 0; n < 70; ++n) Message({30, n}, "read");
    index.Show({{0, 40}});
    size_t reads = 0;
    bool held = false;
    index.BeforeRead([&](const VisibilityRef&) {
        ++reads;
        std::thread other([&] {
            TRY_LOCK(cs_main, locked);
            if (!locked) held = true;
        });
        other.join();
    });
    Block(index, HashAt(30), UniValue(2));
    index.BeforeRead(nullptr);
    BOOST_CHECK_GE(reads, 3U);
    BOOST_CHECK(!held);
}

BOOST_FIXTURE_TEST_CASE(block_checks_against_chain, ChainSetup)
{
    // What getblockopreturns answers is of the block asked for. A block above the index's tip that leaves the active
    // chain after the read, between the call's two holds of cs_main, gets no answer from that build; the next one
    // finds it off the chain: -5. An entry of the index that names another block at that height means a damaged
    // index: -20.
    index.Show({{0, 38}});
    const CBlockIndex* const block = Tip();
    BOOST_REQUIRE_EQUAL(block->nHeight, 40);
    const uint256 hash = block->GetBlockHash();
    size_t hooked = 0;
    index.BeforeGetRemovals([&] {
        if (hooked++ > 0) return;
        Invalidate(block);
        CreateAndProcessBlock({}, CScript() << OP_TRUE << OP_TRUE);
    });
    const Thrown left = Catch([&] { Block(index, hash); });
    index.BeforeGetRemovals(nullptr);
    BOOST_CHECK_EQUAL(hooked, 1U);
    BOOST_CHECK_EQUAL(left.code, RPC_INVALID_ADDRESS_OR_KEY);
    BOOST_CHECK_EQUAL(left.message, "Block is not in the active chain");

    Align();
    Message({30, 0}, "in block 30");
    index.Show({{0, 40}});
    BOOST_CHECK_EQUAL(Block(index, HashAt(30))["rows"].size(), 1U);
    index.SetBlock(30, uint256S("0bad"), 0);
    const Thrown damaged = Catch([&] { Block(index, HashAt(30)); });
    BOOST_CHECK_EQUAL(damaged.code, RPC_DATABASE_ERROR);
    BOOST_CHECK_EQUAL(damaged.message, "The OP_RETURN index could not be read");
}

BOOST_FIXTURE_TEST_CASE(proof_accepted_by_verifytxoutproof, ChainSetup)
{
    // With the real index: for every block with rows, verifytxoutproof accepts the proof and returns exactly the
    // txids of the rows' transactions, and the proof is the one gettxoutproof makes for them; a block without rows
    // has none. The blocks hold transactions with one, none and several OP_RETURN outputs.
    Options options;
    options.record = true;
    options.explicit_options = EXPLICIT_RECORD;
    const auto record = std::make_shared<Record>(GetDataDir() / "rpc_tests_proof", options);
    record->load();
    record->start();
    size_t coin = 0;
    for (const std::vector<int>& counts : std::vector<std::vector<int>>{{1, 0, 2}, {0, 0}, {0, 3, 1}, {1}}) {
        std::vector<CMutableTransaction> txs;
        for (const int rows : counts) txs.push_back(Spend(m_coinbase_txns[coin++], coinbaseKey, rows));
        CreateAndProcessBlock(txs, m_coinbase_script);
    }
    BOOST_REQUIRE(WaitFor([&] { return record->getVisibility()->live_tip_hash == Tip()->GetBlockHash(); }));
    size_t proofs = 0;
    for (int32_t height = Tip()->nHeight - 3; height <= Tip()->nHeight; ++height) {
        const UniValue answer = BlockAnswer(*record, BlockParams(UniValue(HashAt(height).GetHex()), UniValue(2)));
        BOOST_CHECK(answer["recorded"].get_bool());
        std::set<std::string> txids;
        for (size_t i = 0; i < answer["rows"].size(); ++i) txids.insert(answer["rows"][i]["txid"].get_str());
        BOOST_CHECK_EQUAL(size_t(answer["opreturns"].get_int()), answer["rows"].size());
        if (txids.empty()) {
            BOOST_CHECK(!answer.exists("proof"));
            continue;
        }
        UniValue proof(UniValue::VARR);
        proof.push_back(answer["proof"]);
        const UniValue verified = CallNode("verifytxoutproof", proof);
        std::set<std::string> proved;
        for (size_t i = 0; i < verified.size(); ++i) proved.insert(verified[i].get_str());
        BOOST_CHECK(proved == txids);
        UniValue wanted(UniValue::VARR);
        for (const std::string& txid : txids) wanted.push_back(txid);
        UniValue params(UniValue::VARR);
        params.push_back(wanted);
        params.push_back(HashAt(height).GetHex());
        BOOST_CHECK_EQUAL(CallNode("gettxoutproof", params).get_str(), answer["proof"].get_str());
        ++proofs;
    }
    BOOST_CHECK_EQUAL(proofs, 3U);

    // A block whose data the node no longer has, as after pruning: gettxoutproof cannot prove its transaction, the
    // index still gives the same proof, and verifytxoutproof accepts it.
    const int32_t height = Tip()->nHeight;
    const UniValue kept = BlockAnswer(*record, BlockParams(UniValue(HashAt(height).GetHex()), UniValue(2)));
    BOOST_REQUIRE_EQUAL(kept["rows"].size(), 1U);
    WITH_LOCK(cs_main, ::ChainActive()[height]->nStatus &= ~BLOCK_HAVE_DATA);
    UniValue txid(UniValue::VARR);
    txid.push_back(kept["rows"][0]["txid"]);
    UniValue params(UniValue::VARR);
    params.push_back(txid);
    params.push_back(HashAt(height).GetHex());
    BOOST_CHECK_THROW(CallNode("gettxoutproof", params), UniValue);
    const UniValue gone = BlockAnswer(*record, BlockParams(UniValue(HashAt(height).GetHex()), UniValue(2)));
    BOOST_CHECK_EQUAL(gone["proof"].get_str(), kept["proof"].get_str());
    UniValue proof(UniValue::VARR);
    proof.push_back(gone["proof"]);
    BOOST_CHECK_EQUAL(CallNode("verifytxoutproof", proof).write(), txid.write());
    WITH_LOCK(cs_main, ::ChainActive()[height]->nStatus |= BLOCK_HAVE_DATA);
    record->stop();
}

BOOST_AUTO_TEST_SUITE_END()
