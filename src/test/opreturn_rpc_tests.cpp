// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/**
 * The tests of the OP_RETURN index's rpc calls (src/rpc/opreturn.h): what each call answers in each state of the
 * index, the checks of the arguments and their constant errors, and that nothing a caller or a stranger wrote leaves
 * the node except as hex. The index is opreturn::test::FakeRecord (test/util/opreturn.h), which a case sets to the
 * state it needs, one step at a time; the calls read it through interfaces::OpReturnRecord, as they read the real
 * index. Single-threaded; nothing here depends on time.
 */

#include <rpc/opreturn.h>

#include <interfaces/opreturn.h>
#include <opreturn/coverage.h>
#include <opreturn/names.h>
#include <rpc/protocol.h>
#include <rpc/request.h>
#include <rpc/server.h>
#include <test/util/opreturn.h>
#include <test/util/setup_common.h>
#include <univalue.h>
#include <util/ref.h>
#include <util/strencodings.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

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

    // The table: each failure has its code, and every message is printable ASCII.
    for (const Failure failure : {Failure::ORDER, Failure::COUNT, Failure::HEIGHTS, Failure::VERBOSITY, Failure::OFF,
                                  Failure::STARTING, Failure::FAILED}) {
        const FailureText& text = Describe(failure);
        BOOST_CHECK(IsPrintableAscii(text.message));
        BOOST_CHECK(text.code == RPC_INVALID_PARAMETER || text.code == RPC_MISC_ERROR);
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
                 [&] { ParseHeights(value, NullUniValue); }, [&] { ParseHeights(NullUniValue, value); }}) {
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

BOOST_AUTO_TEST_SUITE_END()
