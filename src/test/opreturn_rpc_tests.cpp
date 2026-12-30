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
#include <core_io.h>
#include <crypto/common.h>
#include <fs.h>
#include <interfaces/opreturn.h>
#include <key_io.h>
#include <miner.h>
#include <opreturn/coverage.h>
#include <opreturn/cursor.h>
#include <opreturn/filter.h>
#include <opreturn/format.h>
#include <opreturn/names.h>
#include <opreturn/options.h>
#include <opreturn/record.h>
#include <opreturn/registry.h>
#include <opreturn/script.h>
#include <pow.h>
#include <rpc/protocol.h>
#include <rpc/request.h>
#include <rpc/server.h>
#include <script/interpreter.h>
#include <script/script.h>
#include <script/standard.h>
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
    expected.push_back("searchopreturns");
    expected.push_back("getblockopreturns");
    expected.push_back("gettxopreturns");
    expected.push_back("getmempoolopreturns");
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

    // gettxopreturns: the same rules, and the option of the list of unconfirmed outputs by its name.
    request.strMethod = "gettxopreturns";
    const Thrown tx_help = Catch([&] { table.execute(request); });
    BOOST_CHECK(tx_help.message.rfind("gettxopreturns \"txid\" ( verbosity )\n\n"
                                      "EXPERIMENTAL warning: this call may be removed or changed in future releases.\n\n"
                                      "Returns one transaction that has OP_RETURN outputs, with those outputs, from the OP_RETURN index\n", 0) == 0);
    for (const char c : tx_help.message) BOOST_CHECK(c == '\n' || (c >= 0x20 && c <= 0x7e));
    BOOST_CHECK(tx_help.message.find("-fext") == std::string::npos);
    BOOST_CHECK(tx_help.message.find("the record") == std::string::npos);
    BOOST_CHECK(tx_help.message.find(std::string("(") + OptionName(Option::MEMPOOL) + ") is off") != std::string::npos);
    // When "not found" adds that the index has not read every block yet: the reasons of gaps that count, and those
    // that do not.
    BOOST_CHECK(tx_help.message.find("a \"pending\", \"unreadable\" or \"skipped\" range") != std::string::npos);
    BOOST_CHECK(tx_help.message.find("A \"pruned\" or \"trimmed\" range does not count") != std::string::npos);
    // The witness commitment is no OP_RETURN output for the call, and the rule for the coins' long scripts.
    BOOST_CHECK(tx_help.message.find("The witness commitment of a coinbase is not included and not counted; a coinbase without "
                                     "other OP_RETURN\noutputs is not found.") != std::string::npos);
    BOOST_CHECK(tx_help.message.find("Scripts longer than 67 bytes are given, in input order, while they come to at most "
                                     "1048576 bytes in all; after that they are left out (see script_size)") != std::string::npos);
    // A coin that an unconfirmed transaction made has no height.
    BOOST_CHECK(tx_help.message.find("(known only; absent when an unconfirmed transaction created the coin)") != std::string::npos);
    // What the byte budget of the rows counts: the paying script once, and only the rows are bounded so.
    BOOST_CHECK(tx_help.message.find("The rows also end before the bytes they count would pass 1048576: the paying script, "
                                     "once; at verbosity 1 and 2 the whole output script of each output") != std::string::npos);

    // getmempoolopreturns: the same rules, the option of the list by its name, and the promises a poller builds on.
    request.strMethod = "getmempoolopreturns";
    const Thrown mempool_help = Catch([&] { table.execute(request); });
    BOOST_CHECK(mempool_help.message.rfind("getmempoolopreturns ( since count verbosity )\n\n"
                                           "EXPERIMENTAL warning: this call may be removed or changed in future releases.\n\n"
                                           "Returns the unconfirmed OP_RETURN outputs that this node keeps in memory (-opreturnmempool), "
                                           "as a list of changes:\n", 0) == 0);
    for (const char c : mempool_help.message) BOOST_CHECK(c == '\n' || (c >= 0x20 && c <= 0x7e));
    BOOST_CHECK(mempool_help.message.find("-fext") == std::string::npos);
    BOOST_CHECK(mempool_help.message.find("the record") == std::string::npos);
    BOOST_CHECK(mempool_help.message.find("OP_RETURN record") == std::string::npos);
    BOOST_CHECK(mempool_help.message.find("With since 0 it returns the whole list in one answer, without removals.") != std::string::npos);
    BOOST_CHECK(mempool_help.message.find("To follow the list, call with since 0 (the whole list), then with the \"next\"") != std::string::npos);
    // A notification may bring a call forward, but some changes come without one: the timer stays.
    BOOST_CHECK(mempool_help.message.find("otherwise after a second. A notification of -zmqpubsequence may bring the next call "
                                          "forward, but\ndoes not replace the timer: the list shows a change up to 250 ms after "
                                          "it, and a fee or payer that becomes known,\n\"full\", \"confirmed\", \"mined\" and "
                                          "\"gone\" come without one.") != std::string::npos);
    // The answer to since 0 is never cut: what it can hold, and how a client keeps it small.
    BOOST_CHECK(mempool_help.message.find("An answer also ends at 1000 removals. These limits do not apply to since 0: that "
                                          "answer holds the whole list, up to 5024 outputs and 12 MiB of kept scripts, which "
                                          "verbosity 1 writes once in hex and verbosity 2 twice. Call with since 0 at verbosity 0 "
                                          "for a small first answer, and use gettxopreturns for the data of a transaction.") !=
                std::string::npos);
    BOOST_CHECK(mempool_help.message.find("call again at once. Always false when since is 0") != std::string::npos);
    BOOST_CHECK(mempool_help.message.find("Apply an answer's removals before its rows") != std::string::npos);
    // The client's rule: the answer to since 0 starts the copy whatever its epoch, so that a client reads the whole list
    // once at its start; only after a since above 0 do "resync" and another epoch send it back to 0.
    BOOST_CHECK(mempool_help.message.find("An answer to\nsince 0 is always complete and starts your copy of the list, whatever "
                                          "its \"epoch\". Forget what you hold and call\nwith since 0 only when an answer to a "
                                          "since above 0 has \"resync\" true or another \"epoch\" than the answer before.\n") !=
                std::string::npos);
    BOOST_CHECK(mempool_help.message.find("The list keeps up to 1000 transactions, 4000 OP_RETURN outputs and 8 MiB of scripts, "
                                          "and up to 356 transactions,\n1024 outputs and 4 MiB more") != std::string::npos);
    BOOST_CHECK(mempool_help.message.find("From 0 to 9007199254740991.") != std::string::npos);
    BOOST_CHECK(mempool_help.message.find("an answer ends before a transaction that would take it above count or above 1048576 "
                                          "bytes of scripts") != std::string::npos);
    BOOST_CHECK(mempool_help.message.find("and holds its first transaction whatever its number of outputs and size. An answer also "
                                          "ends at 1000 removals.") != std::string::npos);
    BOOST_CHECK(mempool_help.message.find("(the last 4096)") != std::string::npos);
    // What "more" is in an answer that says resync.
    BOOST_CHECK(mempool_help.message.find("It then holds no change, \"next\" is 0, and \"more\" is true when the list has "
                                          "changed since it started, so whenever it holds anything: forget what you hold "
                                          "and call with since 0") != std::string::npos);
    BOOST_CHECK(mempool_help.message.find("(about 30 seconds after the block came at the latest)") != std::string::npos);
    BOOST_CHECK(mempool_help.message.find("\"unavailable\" (the node does not have the coin)") != std::string::npos);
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

    // since: 0 to 9007199254740991, 0 when not given.
    const std::string since_message{"since must be a whole number from 0 to 9007199254740991"};
    BOOST_CHECK_EQUAL(ParseSince(NullUniValue), 0U);
    BOOST_CHECK_EQUAL(ParseSince(Number("0")), 0U);
    BOOST_CHECK_EQUAL(ParseSince(Number("9007199254740991")), uint64_t{9007199254740991});
    for (const char* number : {"-1", "-0.0", "9007199254740992", "18446744073709551615"}) refuses([&] { ParseSince(Number(number)); }, since_message);
    for (const UniValue& value : WrongShapes()) refuses([&] { ParseSince(value); }, since_message);
    for (const UniValue& value : WrongNumbers()) refuses([&] { ParseSince(value); }, since_message);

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
    // txid: the same check, with its own message.
    BOOST_CHECK_EQUAL(ParseHash(UniValue(hex), Failure::TXID).GetHex(), hex);
    for (const UniValue& value : WrongShapes()) refuses([&] { ParseHash(value, Failure::TXID); }, "txid must be 64 hex digits");

    // The table: each failure has its code, and every message is printable ASCII.
    for (const Failure failure : {Failure::ORDER, Failure::COUNT, Failure::HEIGHTS, Failure::VERBOSITY, Failure::OFF,
                                  Failure::STARTING, Failure::FAILED, Failure::BLOCK_HASH, Failure::BLOCK_NOT_FOUND,
                                  Failure::BLOCK_NOT_ACTIVE, Failure::TXID, Failure::TX_NOT_FOUND, Failure::TX_NOT_FOUND_YET,
                                  Failure::SLOW_CALLS, Failure::MEMPOOL_TIMEOUT, Failure::TX_DAMAGED, Failure::SINCE,
                                  Failure::MEMPOOL_OFF}) {
        const FailureText& text = Describe(failure);
        BOOST_CHECK(IsPrintableAscii(text.message));
        BOOST_CHECK(text.code == RPC_INVALID_PARAMETER || text.code == RPC_MISC_ERROR || text.code == RPC_INVALID_ADDRESS_OR_KEY ||
                    text.code == RPC_INTERNAL_ERROR);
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
                 [&] { ParseHash(value, Failure::BLOCK_HASH); }, [&] { ParseHash(value, Failure::TXID); },
                 [&] { ParseSince(value); }}) {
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
        BOOST_REQUIRE(m_node.chainman->ProcessNewBlockHeaders({block.GetBlockHeader()}, /* min_pow_checked= */ true, state, Params(), &index));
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

    //! Makes a block that Invalidate marked valid again; the node then goes back to the chain with the most work.
    void Reconsider(const CBlockIndex* index)
    {
        {
            LOCK(cs_main);
            ResetBlockFailureFlags(const_cast<CBlockIndex*>(index));
        }
        BlockValidationState state;
        BOOST_REQUIRE(ActivateBestChain(state, Params()));
    }
};

} // namespace

namespace {

/**
 * A follower as the help of listopreturns tells one to work: order "asc", the same from_height on every call, the
 * `next` of the answer before; rows stored under (block hash, txid, vout) together with that `next`; after error -5,
 * calls with the block hashes of its stored rows, newest first but never that of its newest stored block, until one
 * is accepted, and then drops the rows above that block. It keeps the gaps it was told of.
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
        if (thrown.code == RPC_INVALID_ADDRESS_OR_KEY) {
            if (m_between_calls) m_between_calls();
            return Recover();
        }
        BOOST_REQUIRE_MESSAGE(thrown.code == 0, thrown.message);
        Store(answer);
        return answer;
    }

    //! What the test lets happen between a call that failed with error -5 and the follower's next call: a client
    //! and the node do not act in step, so the chain can change again in between.
    void BetweenCalls(std::function<void()> happens) { m_between_calls = std::move(happens); }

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
     * twice and none is pending, and it holds exactly the test's rows from its from_height up to its cursor's
     * position, but those at the heights of the gaps it was told of.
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
            if (key.first < m_from) continue;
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
        // The newest stored block may be stored in part, since an answer can end inside a block, and a block hash
        // as the cursor means "after all of that block": that block is never tried.
        if (!blocks.empty()) blocks.pop_back();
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
        // What the documents tell a service that acts on whole blocks: an answer that has a "range" ends in the block
        // at its "range.to" or at that block's end, so every block below it is whole; and at that block's end when the
        // answer has neither "more" nor "waiting". An answer without "range" hands back the position it was given,
        // which can be inside a block when to_height lies below it (bounds_and_clamping). This follower never passes
        // to_height: every answer it gets with neither "more" nor "waiting" ends at the end of a block.
        Cursor next;
        if (!answer.exists("next") || !DecodeCursor(answer["next"].get_str(), next)) return;
        if (answer.exists("range")) BOOST_CHECK_EQUAL(next.height, answer["range"]["to"].get_int());
        if (!answer["more"].get_bool() && !answer.exists("waiting")) BOOST_CHECK_EQUAL(next.row, CURSOR_ROW_ASC_DONE);
    }

    ChainSetup& m_setup;
    const int32_t m_from;
    UniValue m_cursor{""};
    std::vector<Stored> m_rows;
    std::vector<AnswerGap> m_gaps;
    std::function<void()> m_between_calls;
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
    // The same for a cursor that stands inside a block beyond to_height. The answer has "more" false and no
    // "waiting", as one that ends at the end of a block has, but no "range": it dealt with no height, so it does not
    // say that the block its cursor stands in is whole. With to_height at that block, the answer deals with the rest
    // of the block and says so.
    Message({30, 1}, "bounded");
    index.Show({{0, 40}});
    const std::string inside = EncodeCursor({false, 30, 0, HashAt(30)});
    answer = List(ListParams("asc", UniValue(inside), NullUniValue, NullUniValue, UniValue(25)));
    BOOST_CHECK_EQUAL(answer["rows"].size(), 0U);
    BOOST_CHECK(!answer.exists("range"));
    BOOST_CHECK(!answer["more"].get_bool());
    BOOST_CHECK(!answer.exists("waiting"));
    BOOST_CHECK_EQUAL(answer["next"].get_str(), inside);
    answer = List(ListParams("asc", UniValue(inside), NullUniValue, NullUniValue, UniValue(30)));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"30:1"});
    BOOST_CHECK_EQUAL(answer["range"].write(), "{\"from\":30,\"to\":30}");
    BOOST_CHECK(!answer["more"].get_bool());
    BOOST_CHECK(!answer.exists("waiting"));
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 30, CURSOR_ROW_ASC_DONE, HashAt(30)}));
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

BOOST_FIXTURE_TEST_CASE(long_paying_script_is_given_by_its_size, ChainSetup)
{
    // Each output of a transaction repeats its paying script. A row gives one of up to MAX_PAID_BY_SCRIPT bytes. Of a
    // longer one it gives the size, and the byte budget does not count it: the outputs below fit into one answer.
    constexpr uint32_t OUTPUTS{300};
    TxBrief tx = Brief(TxidOf({30, 0}));
    for (const size_t size : {MAX_PAID_BY_SCRIPT, MAX_PAID_BY_SCRIPT + 1, size_t(MAX_SCRIPT_SIZE)}) {
        const std::vector<unsigned char> script(size, OP_NOP);
        tx.paid_by = CScript(script.begin(), script.end());
        for (uint32_t n = 0; n < OUTPUTS; ++n) index.AddRow({30, n}, TextScript("x"), tx);
        index.Show({{0, 40}});
        const std::string expected = size <= MAX_PAID_BY_SCRIPT ? "{\"type\":\"script\",\"script\":\"" + HexStr(script) + "\"}" :
                                                                 "{\"type\":\"script\",\"script_size\":" + std::to_string(size) + "}";
        for (const int verbosity : {0, 1, 2}) {
            const UniValue answer = List(ListParams("asc", NullUniValue, UniValue(1000), NullUniValue, NullUniValue, UniValue(verbosity)));
            BOOST_REQUIRE_EQUAL(answer["rows"].size(), OUTPUTS);
            BOOST_CHECK(!answer["more"].get_bool());
            for (const UniValue& row : answer["rows"].getValues()) BOOST_CHECK_EQUAL(row["paid_by"].write(), expected);
        }
        Erase(30, 30);
    }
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
    // "range" names height 43 although the answer holds only a part of that block: only "next" says where it ended.
    BOOST_CHECK_EQUAL(answer["range"].write(), "{\"from\":43,\"to\":43}");
    follower.Check("page boundary inside a block, first page");
    answer = follower.Run();
    BOOST_CHECK_EQUAL(answer["rows"].size(), 500U);
    BOOST_CHECK_EQUAL(answer["range"].write(), "{\"from\":43,\"to\":43}");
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

BOOST_FIXTURE_TEST_CASE(follow_block_back_before_recovery, ChainSetup)
{
    // An answer ended inside block 43, at count, so the follower holds that block in part. The block leaves the
    // active chain, the follower's next call fails with -5, and the block is on the chain again before the follower
    // calls with a block hash. A block hash means "after all of that block": a follower that passed the hash of
    // block 43, its newest stored block, would be answered, and the block's other rows would never reach it. The
    // follower goes back to block 41, which it holds whole, and gets all of block 43 again.
    Message({41, 0}, "below");
    MineTo(43);
    Align();
    for (uint32_t n = 0; n < 1500; ++n) Message({43, n}, "many");
    index.Show({{0, 43}});
    const CBlockIndex* const block = Tip();
    for (const int32_t from : {0, 43}) {
        // From height 43 the follower holds rows of block 43 only: it has no whole block to go back to, and starts again.
        Follower follower(*this, from);
        const UniValue first = follower.Step();
        BOOST_CHECK(first["more"].get_bool());
        BOOST_CHECK_EQUAL(NextOf(first).height, 43);
        BOOST_CHECK(NextOf(first).row != CURSOR_ROW_ASC_DONE);
        follower.Check("an answer that ends inside a block");

        Invalidate(block);
        BOOST_REQUIRE_EQUAL(Tip()->nHeight, 42);
        bool came_back{false};
        follower.BetweenCalls([&] {
            Reconsider(block);
            came_back = true;
        });
        follower.Run();
        BOOST_CHECK(came_back);
        BOOST_REQUIRE(Tip() == block);
        BOOST_CHECK(NextOf(follower.Run()) == (Cursor{false, 43, CURSOR_ROW_ASC_DONE, HashAt(43)}));
        follower.Check("the block came back before the follower's next call");
    }
}

BOOST_FIXTURE_TEST_CASE(cursor_above_tip_leaves_during_call, ChainSetup)
{
    // A follower's cursor stands inside block 40, and the index's tip is block 39: the block left the active chain and
    // is back, and the index has not written it again yet. The answer hands the cursor back and waits for height 40.
    // When the block leaves the chain again between the call's two holds of cs_main, the tip check does not see it,
    // as the block lies above the index's tip. An answer that handed the cursor back then would have "more" false and
    // no "waiting", as one that has nothing left to read: a follower that takes that for "I hold everything up to the
    // tip" would act on a part of block 40. The call drops that build, and its next build finds the cursor's block
    // off the chain: error -5.
    for (uint32_t n = 0; n < 3; ++n) Message({40, n}, "three");
    index.Show({{0, 40}});
    const CBlockIndex* const block = Tip();
    BOOST_REQUIRE_EQUAL(block->nHeight, 40);
    const UniValue first = List(ListParams("asc", NullUniValue, UniValue(2), UniValue(40)));
    BOOST_REQUIRE(first["more"].get_bool());
    BOOST_CHECK(NextOf(first) == (Cursor{false, 40, 1, HashAt(40)}));
    const UniValue inside = first["next"];
    Erase(40, 40);
    index.Show({{0, 39}});
    const UniValue waits = List(ListParams("asc", inside, UniValue(1000), UniValue(40)));
    BOOST_CHECK_EQUAL(waits["rows"].size(), 0U);
    BOOST_CHECK_EQUAL(waits["waiting"].write(), "{\"reason\":\"pending\",\"height\":40}");
    BOOST_CHECK_EQUAL(waits["next"].get_str(), inside.get_str());
    size_t hooked = 0;
    index.BeforeGetRemovals([&] {
        if (hooked++ == 0) Invalidate(block);
    });
    const Thrown left = Catch([&] { List(ListParams("asc", inside, UniValue(1000), UniValue(40))); });
    index.BeforeGetRemovals(nullptr);
    BOOST_CHECK_EQUAL(hooked, 1U);
    BOOST_CHECK_EQUAL(left.code, RPC_INVALID_ADDRESS_OR_KEY);
    BOOST_CHECK_EQUAL(left.message, "Cursor block is not in the active chain");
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

// ---- gettxopreturns ----

namespace {

//! The params of a call of gettxopreturns.
UniValue TxParams(const uint256& txid, const UniValue& verbosity = NullUniValue)
{
    UniValue params(UniValue::VARR);
    params.push_back(txid.GetHex());
    params.push_back(verbosity);
    return params;
}

//! A key-hash script, which has an address.
CScript KeyHashScript(unsigned char fill)
{
    return CScript() << OP_DUP << OP_HASH160 << std::vector<unsigned char>(20, fill) << OP_EQUALVERIFY << OP_CHECKSIG;
}

//! The view the index gives of a transaction at `key`: its fields and outputs, its OP_RETURN outputs as rows, and
//! each input's coin known, of 0.5 FEC with a key-hash script, made at height 7.
TxView ViewOf(const CTransaction& tx, const TxKey& key)
{
    TxView view;
    view.key = key;
    view.txid = tx.GetHash();
    view.version = tx.nVersion;
    view.locktime = tx.nLockTime;
    view.size = uint32_t(::GetSerializeSize(tx, PROTOCOL_VERSION));
    view.weight = uint32_t(GetTransactionWeight(tx));
    view.vsize = (view.weight + 3) / 4;
    view.fee = 1000;
    for (const CTxIn& in : tx.vin) {
        TxInView input;
        input.prevout = in.prevout;
        input.script_sig = in.scriptSig;
        input.sequence = in.nSequence;
        input.spent_state = SpentState::KNOWN;
        input.spent = Coin(CTxOut(COIN / 2, KeyHashScript(0x42)), 7, false, /* pegout */ false);
        input.spent_script_size = uint32_t(input.spent.out.scriptPubKey.size());
        view.vin.push_back(input);
    }
    uint32_t row_n{0};
    for (const CTxOut& out : tx.vout) {
        TxOutView output;
        output.value = out.nValue;
        output.script = out.scriptPubKey;
        output.script_size = uint32_t(out.scriptPubKey.size());
        output.is_row = !out.scriptPubKey.empty() && out.scriptPubKey[0] == OP_RETURN;
        if (output.is_row) output.row_n = row_n++;
        view.vout.push_back(output);
    }
    return view;
}

//! A transaction with one input and these outputs.
CMutableTransaction TxWith(const std::vector<CScript>& scripts)
{
    CMutableTransaction tx;
    tx.vin.emplace_back(COutPoint(uint256S("01"), 0), CScript() << std::vector<unsigned char>(71, 0x30));
    for (const CScript& script : scripts) tx.vout.emplace_back(0, script);
    return tx;
}

//! An OP_RETURN script holding `text`.
CScript TextOutput(const std::string& text)
{
    const std::vector<unsigned char> script = TextScript(text);
    return CScript(script.begin(), script.end());
}

struct TxSetup : public ChainSetup {
    //! Puts a transaction into the fake index at the first position of the block at `height`, with a row of its first
    //! OP_RETURN output (by which the index finds its txid), and shows heights 0 to 40, the node's tip.
    TxView Confirm(const TxView& view, int32_t height = 30)
    {
        TxView placed = view;
        placed.key = {height, 0};
        const auto row = std::find_if(view.vout.begin(), view.vout.end(), [](const TxOutView& out) { return out.is_row; });
        BOOST_REQUIRE(row != view.vout.end());
        index.AddRow({height, 0}, std::vector<unsigned char>(row->script.begin(), row->script.end()), Brief(view.txid));
        index.AddTransaction(placed);
        index.Show({{0, 40}});
        return placed;
    }
    UniValue Tx(const uint256& txid, const UniValue& verbosity = NullUniValue)
    {
        return TxAnswer(index, TxParams(txid, verbosity), std::chrono::milliseconds{50}, std::chrono::seconds{20});
    }
    Thrown TxError(const uint256& txid, std::chrono::milliseconds mempool_wait = std::chrono::seconds{20})
    {
        return Catch([&] { TxAnswer(index, TxParams(txid), std::chrono::milliseconds{50}, mempool_wait); });
    }
    //! The call on another thread, while this one answers the fake's requests for unconfirmed transactions, as the
    //! index's thread does, until the call has asked.
    Thrown TxAsked(const uint256& txid, UniValue& answer, const std::function<void()>& while_asked = {})
    {
        Thrown thrown;
        std::thread call([&] { thrown = Catch([&] { answer = Tx(txid, UniValue(2)); }); });
        BOOST_CHECK(WaitFor([&] { return SlowCallsRunning() == 1; }));
        if (while_asked) while_asked();
        BOOST_CHECK(WaitFor([&] { return index.AnswerRequests() == 1; }));
        call.join();
        return thrown;
    }
};

} // namespace

BOOST_FIXTURE_TEST_CASE(tx_fields, TxSetup)
{
    // A confirmed transaction: its block and place from the active chain, its own fields, its OP_RETURN outputs in
    // output order with the facts the index makes from their scripts, at each verbosity; at verbosity 2 its hex, which
    // hashes to the txid, and the coins it spends, with their addresses.
    CMutableTransaction mtx = TxWith({TextOutput("one"), KeyHashScript(0x11), TextOutput("two")});
    mtx.vin.emplace_back(COutPoint(uint256S("02"), 3), CScript());
    mtx.nLockTime = 25;
    const CTransaction tx(mtx);
    TxView view = ViewOf(tx, {});
    view.vin[1].spent = Coin(CTxOut(COIN, CScript() << OP_TRUE), 12, true, /* pegout */ false);
    view.vin[1].spent_script_size = 1;
    Confirm(view);
    for (const int verbosity : {0, 1, 2}) {
        const UniValue answer = Tx(tx.GetHash(), UniValue(verbosity));
        WriteChecked(answer);
        BOOST_CHECK_EQUAL(answer["txid"].get_str(), tx.GetHash().GetHex());
        BOOST_CHECK_EQUAL(answer["confirmations"].get_int(), Tip()->nHeight - 30 + 1);
        BOOST_CHECK_EQUAL(answer["height"].get_int(), 30);
        BOOST_CHECK_EQUAL(answer["blockhash"].get_str(), HashAt(30).GetHex());
        BOOST_CHECK_EQUAL(answer["blocktime"].get_int64(), int64_t(WITH_LOCK(cs_main, return ::ChainActive()[30]->nTime)));
        BOOST_CHECK_EQUAL(answer["blockindex"].get_int(), 0);
        BOOST_CHECK_EQUAL(answer["locktime"].get_int(), 25);
        BOOST_CHECK_EQUAL(answer["weight"].get_int64(), int64_t(view.weight));
        BOOST_CHECK(!answer["coinbase"].get_bool() && !answer["hogex"].get_bool() && !answer["pegin"].get_bool());
        BOOST_CHECK_EQUAL(answer["inputs"].get_int(), 2);
        BOOST_CHECK_EQUAL(answer["outputs"].get_int(), 3);
        BOOST_CHECK_EQUAL(answer["opreturns"].get_int(), 2);
        BOOST_CHECK_EQUAL(answer["fee"].getValStr(), "0.00001000");
        BOOST_CHECK_EQUAL(answer["paid_by"]["type"].get_str(), "script");
        BOOST_CHECK_EQUAL(answer["paid_by"]["script"].get_str(), HexStr(KeyHashScript(0x42)));
        BOOST_CHECK(answer["paid_by"].exists("address"));
        BOOST_REQUIRE_EQUAL(answer["rows"].size(), 2U);
        BOOST_CHECK_EQUAL(answer["rows"][0]["vout"].get_int(), 0);
        BOOST_CHECK_EQUAL(answer["rows"][1]["vout"].get_int(), 2);
        BOOST_CHECK_EQUAL(answer["rows"][1]["data_size"].get_int(), 3);
        BOOST_CHECK_EQUAL(answer["rows"][1]["flags"].write(), "[\"push_only\",\"utf8\"]");
        BOOST_CHECK_EQUAL(answer["rows"][1].exists("data"), verbosity >= 1);
        if (verbosity >= 1) BOOST_CHECK_EQUAL(answer["rows"][1]["data"].get_str(), HexStr(std::string("two")));
        BOOST_CHECK_EQUAL(answer["rows"][1].exists("script"), verbosity == 2);
        BOOST_CHECK(!answer["more"].get_bool());
        BOOST_CHECK_EQUAL(answer.exists("hex"), verbosity == 2);
        BOOST_CHECK_EQUAL(answer.exists("prevouts"), verbosity == 2);
    }
    const UniValue answer = Tx(tx.GetHash(), UniValue(2));
    CMutableTransaction decoded;
    BOOST_REQUIRE(DecodeHexTx(decoded, answer["hex"].get_str()));
    BOOST_CHECK(CTransaction(decoded).GetHash() == tx.GetHash());
    const UniValue& prevouts = answer["prevouts"];
    BOOST_REQUIRE_EQUAL(prevouts.size(), 2U);
    BOOST_CHECK_EQUAL(prevouts[0]["state"].get_str(), "known");
    BOOST_CHECK_EQUAL(prevouts[0]["value"].getValStr(), "0.50000000");
    BOOST_CHECK_EQUAL(prevouts[0]["address"].get_str(), answer["paid_by"]["address"].get_str());
    BOOST_CHECK_EQUAL(prevouts[0]["height"].get_int(), 7);
    BOOST_CHECK(!prevouts[0]["coinbase"].get_bool());
    // A script without an address: none is given.
    BOOST_CHECK(!prevouts[1].exists("address"));
    BOOST_CHECK_EQUAL(prevouts[1]["script"].get_str(), "51");
    BOOST_CHECK_EQUAL(prevouts[1]["script_size"].get_int(), 1);
    BOOST_CHECK(prevouts[1]["coinbase"].get_bool());
    BOOST_CHECK(index.Requests().empty());
}

BOOST_FIXTURE_TEST_CASE(tx_version_is_unsigned, TxSetup)
{
    // A transaction's version is four bytes that the consensus rules read as an unsigned number, and the node's
    // other calls (getrawtransaction, decoderawtransaction, getblock) print it so: a version whose highest bit is
    // set is 2147483648 or more, never a negative number. gettxopreturns gives the number those calls give.
    int32_t height{30};
    for (const uint32_t version : {uint32_t{2}, uint32_t{0x7fffffff}, uint32_t{0x80000000}, uint32_t{0xffffffff}}) {
        CMutableTransaction mtx = TxWith({TextOutput("version")});
        mtx.nVersion = int32_t(version);
        const CTransaction tx(mtx);
        Confirm(ViewOf(tx, {}), height++);
        const UniValue answer = Tx(tx.GetHash(), UniValue(2));
        BOOST_CHECK_EQUAL(answer["version"].get_int64(), int64_t{version});
        // The same transaction as decoderawtransaction shows it, read from the hex that the call returned.
        CMutableTransaction decoded;
        BOOST_REQUIRE(DecodeHexTx(decoded, answer["hex"].get_str()));
        UniValue shown(UniValue::VOBJ);
        TxToUniv(CTransaction(decoded), uint256(), shown, /* include_hex */ false);
        BOOST_CHECK_EQUAL(answer["version"].write(), shown["version"].write());
    }
}

BOOST_FIXTURE_TEST_CASE(tx_hex_hashes_to_txid, TxSetup)
{
    // The hex of every kind of transaction hashes to its txid: inputs of each kind (their witnesses are not part of
    // it), a coinbase, the HogEx transaction and a transaction with a peg-in output; and a transaction the index holds
    // damaged is refused with -32603.
    std::vector<CMutableTransaction> kinds;
    CMutableTransaction legacy = TxWith({TextOutput("legacy")});
    kinds.push_back(legacy);
    CMutableTransaction native = TxWith({TextOutput("native")});
    native.vin[0].scriptSig = CScript();
    native.vin[0].scriptWitness.stack = {std::vector<unsigned char>(71, 0x30), std::vector<unsigned char>(33, 0x02)};
    kinds.push_back(native);
    CMutableTransaction wrapped = TxWith({TextOutput("wrapped")});
    wrapped.vin[0].scriptSig = CScript() << std::vector<unsigned char>(22, 0x00);
    wrapped.vin[0].scriptWitness.stack = {std::vector<unsigned char>(71, 0x30), std::vector<unsigned char>(33, 0x03)};
    kinds.push_back(wrapped);
    CMutableTransaction coinbase;
    coinbase.vin.emplace_back(COutPoint(), CScript() << 30 << OP_0);
    coinbase.vout.emplace_back(0, TextOutput("coinbase"));
    coinbase.vout.emplace_back(50 * COIN, CScript() << OP_TRUE);
    kinds.push_back(coinbase);
    CMutableTransaction hogex = TxWith({CScript() << OP_8 << std::vector<unsigned char>(32, 0x08), TextOutput("hogex")});
    hogex.m_hogEx = true;
    kinds.push_back(hogex);
    kinds.push_back(TxWith({TextOutput("pegin"), CScript() << OP_9 << std::vector<unsigned char>(32, 0x09)}));
    int32_t height = 20;
    for (const CMutableTransaction& mtx : kinds) {
        const CTransaction tx(mtx);
        TxView view = ViewOf(tx, {});
        if (tx.IsCoinBase()) {
            view.tx_flags = TX_COINBASE;
            view.vin[0].spent_state = SpentState::NONE;
        }
        if (tx.IsHogEx()) view.tx_flags = TX_HOGEX;
        Confirm(view, height++);
        const UniValue answer = Tx(tx.GetHash(), UniValue(2));
        CMutableTransaction decoded;
        BOOST_REQUIRE(DecodeHexTx(decoded, answer["hex"].get_str()));
        BOOST_CHECK(CTransaction(decoded).GetHash() == tx.GetHash());
        BOOST_CHECK_EQUAL(answer["hex"].get_str(), EncodeHexTx(tx, SERIALIZE_TRANSACTION_NO_WITNESS | SERIALIZE_NO_MWEB));
        BOOST_CHECK_EQUAL(answer["coinbase"].get_bool(), tx.IsCoinBase());
        BOOST_CHECK_EQUAL(answer["hogex"].get_bool(), tx.IsHogEx());
        BOOST_CHECK_EQUAL(answer["paid_by"]["type"].get_str(), tx.IsCoinBase() ? "coinbase" : tx.IsHogEx() ? "hogex" : "script");
        if (tx.IsCoinBase()) BOOST_CHECK_EQUAL(answer["prevouts"][0]["state"].get_str(), "none");
    }
    // Damaged: the index's record of the transaction does not hash to the txid it is kept under.
    const CTransaction tx(TxWith({TextOutput("damaged")}));
    TxView view = ViewOf(tx, {});
    view.locktime = 1;
    Confirm(view, height);
    BOOST_CHECK_EQUAL(Tx(tx.GetHash(), UniValue(1))["rows"].size(), 1U);
    const Thrown damaged = Catch([&] { Tx(tx.GetHash(), UniValue(2)); });
    BOOST_CHECK_EQUAL(damaged.code, RPC_INTERNAL_ERROR);
    BOOST_CHECK_EQUAL(damaged.message, "Transaction does not hash to its txid. This error is unexpected and indicates that "
                                       "the OP_RETURN index is damaged.");
}

BOOST_FIXTURE_TEST_CASE(pegin_has_no_fee, TxSetup)
{
    // A transaction that moves coins into MWEB pays part of its fee there: no fee is given for it, although the index
    // knows the part paid here.
    const CTransaction tx(TxWith({TextOutput("pegin"), CScript() << OP_9 << std::vector<unsigned char>(32, 0x09)}));
    TxView view = ViewOf(tx, {});
    view.tx_flags = TX_HAS_PEGIN;
    Confirm(view);
    const UniValue answer = Tx(tx.GetHash());
    BOOST_CHECK(answer["pegin"].get_bool());
    BOOST_CHECK(!answer.exists("fee"));
}

BOOST_FIXTURE_TEST_CASE(prevouts_states, TxSetup)
{
    // Each state of a spent coin; an address only for a script that has one (none for a script of MWEB, of several
    // keys or one that is not standard); the payer from the first input; the coins of the first 1000 inputs only; and
    // the scripts longer than 67 bytes left out, with their sizes, once they would pass 1048576 bytes.
    CMutableTransaction mtx = TxWith({TextOutput("coins")});
    for (int i = 1; i < 1200; ++i) mtx.vin.emplace_back(COutPoint(uint256S("03"), uint32_t(i)), CScript());
    const CTransaction tx(mtx);
    TxView view = ViewOf(tx, {});
    const CScript hog_addr = CScript() << OP_8 << std::vector<unsigned char>(32, 0x08);
    const CScript multisig = CScript() << OP_1 << std::vector<unsigned char>(33, 0x02) << std::vector<unsigned char>(33, 0x03) << OP_2 << OP_CHECKMULTISIG;
    const CScript long_script = CScript() << std::vector<unsigned char>(9996, 0x4c) << OP_DROP << OP_TRUE;
    view.vin[1].spent = Coin(CTxOut(COIN, hog_addr), 9, false, /* pegout */ false);
    view.vin[2].spent = Coin(CTxOut(COIN, multisig), 9, false, /* pegout */ false);
    view.vin[3].spent_state = SpentState::PENDING;
    view.vin[4].spent_state = SpentState::UNAVAILABLE;
    for (size_t i = 5; i < view.vin.size(); ++i) view.vin[i].spent = Coin(CTxOut(COIN, long_script), 9, false, /* pegout */ false);
    for (TxInView& in : view.vin) in.spent_script_size = uint32_t(in.spent.out.scriptPubKey.size());
    Confirm(view);
    const UniValue answer = Tx(tx.GetHash(), UniValue(2));
    const UniValue& prevouts = answer["prevouts"];
    BOOST_REQUIRE_EQUAL(prevouts.size(), size_t(MAX_PREVOUTS));
    BOOST_CHECK(prevouts[0].exists("address"));
    for (const size_t i : {1, 2, 5}) {
        BOOST_CHECK_EQUAL(prevouts[i]["state"].get_str(), "known");
        BOOST_CHECK(!prevouts[i].exists("address"));
        BOOST_CHECK(prevouts[i].exists("script"));
    }
    BOOST_CHECK_EQUAL(prevouts[3].write(), "{\"state\":\"pending\"}");
    BOOST_CHECK_EQUAL(prevouts[4].write(), "{\"state\":\"unavailable\"}");
    // 104 scripts of 10,000 bytes fit, the 105th does not: from it on none is given.
    const size_t last_kept = 5 + MAX_ANSWER_BYTES / long_script.size() - 1;
    BOOST_CHECK(prevouts[last_kept].exists("script"));
    for (const size_t i : {last_kept + 1, size_t(MAX_PREVOUTS) - 1}) {
        BOOST_CHECK(!prevouts[i].exists("script"));
        BOOST_CHECK_EQUAL(prevouts[i]["script_size"].get_int(), int(long_script.size()));
        BOOST_CHECK_EQUAL(prevouts[i]["state"].get_str(), "known");
    }
    // The payer: pending, and unavailable, from the first input.
    for (const SpentState state : {SpentState::PENDING, SpentState::UNAVAILABLE}) {
        const CTransaction other(TxWith({TextOutput(state == SpentState::PENDING ? "p" : "u")}));
        TxView first = ViewOf(other, {});
        first.vin[0].spent_state = state;
        Confirm(first, state == SpentState::PENDING ? 31 : 32);
        BOOST_CHECK_EQUAL(Tx(other.GetHash())["paid_by"].write(), state == SpentState::PENDING ? "{\"type\":\"pending\"}" : "{\"type\":\"unavailable\"}");
    }
}

BOOST_FIXTURE_TEST_CASE(tx_many_rows, TxSetup)
{
    // A transaction with 50,000 OP_RETURN outputs: 1000 are returned, and "more"; and at verbosity 1 the byte budget
    // ends the rows of long scripts, counted with the paying script.
    std::vector<CScript> scripts(50000, CScript() << OP_RETURN);
    const CTransaction tx(TxWith(scripts));
    Confirm(ViewOf(tx, {}));
    const UniValue answer = Tx(tx.GetHash(), UniValue(2));
    BOOST_CHECK_EQUAL(answer["rows"].size(), size_t(MAX_COUNT));
    BOOST_CHECK_EQUAL(answer["opreturns"].get_int(), 50000);
    BOOST_CHECK(answer["more"].get_bool());
    BOOST_CHECK_EQUAL(answer["rows"][999]["vout"].get_int(), 999);
    BOOST_CHECK_EQUAL(answer["rows"][0]["flags"].write(), "[\"push_only\",\"empty\",\"utf8\"]");

    const std::vector<unsigned char> long_row = opreturn::test::MakeScript(100000, 'l');
    const CTransaction big(TxWith(std::vector<CScript>(12, CScript(long_row.begin(), long_row.end()))));
    Confirm(ViewOf(big, {}), 31);
    const UniValue budget = Tx(big.GetHash(), UniValue(1));
    BOOST_CHECK_EQUAL(budget["rows"].size(), 10U);
    BOOST_CHECK(budget["more"].get_bool());
    BOOST_CHECK_EQUAL(Tx(big.GetHash(), UniValue(0))["rows"].size(), 12U);
}

BOOST_FIXTURE_TEST_CASE(tx_rows_byte_budget, TxSetup)
{
    // The rows end at the byte budget as listopreturns' pages do, with the paying script counted once: at verbosity
    // 1 each row counts its whole script, at verbosity 2 also its data, at verbosity 0 nothing. Each transaction
    // below has six OP_RETURN outputs, and its first four fill the budget exactly where the expected count is four;
    // with each script one byte longer, the answer holds three.
    const size_t paying = KeyHashScript(0x42).size();
    const size_t quarter = MAX_ANSWER_BYTES / 4;
    // Outputs of one long push, which at verbosity 2 count their data too, after an output without data that takes
    // up the rest of the budget.
    const std::vector<unsigned char> pushed = opreturn::test::MakeScript(quarter / 2, 'd');
    const size_t pushed_counts = pushed.size() + ParseOpReturn(pushed).data_size;
    int32_t height = 31;
    for (const size_t extra : {size_t{0}, size_t{1}}) {
        for (const bool with_data : {false, true}) {
            std::vector<CScript> scripts;
            for (size_t i = 0; i < 6; ++i) {
                std::vector<unsigned char> script;
                if (!with_data) {
                    script = NoDataScript((i == 0 ? quarter - paying : quarter) + extra);
                } else if (i == 0) {
                    script = NoDataScript(MAX_ANSWER_BYTES - paying - 3 * pushed_counts + extra);
                } else {
                    script = opreturn::test::MakeScript(pushed.size() + extra, 'd');
                }
                scripts.emplace_back(script.begin(), script.end());
            }
            const CTransaction tx(TxWith(scripts));
            Confirm(ViewOf(tx, {}), height++);
            // {verbosity, rows}
            const std::vector<std::array<size_t, 2>> expected{{0, 6}, {1, with_data ? 6 : 4 - extra}, {2, 4 - extra}};
            for (const std::array<size_t, 2>& want : expected) {
                const UniValue answer = Tx(tx.GetHash(), UniValue(uint64_t(want[0])));
                BOOST_CHECK_MESSAGE(answer["rows"].size() == want[1], strprintf("extra %u, data %d, verbosity %u: %u rows",
                                    extra, with_data, want[0], answer["rows"].size()));
                BOOST_CHECK_EQUAL(answer["more"].get_bool(), want[1] < 6);
            }
        }
    }
}

BOOST_FIXTURE_TEST_CASE(payer_read_whole, TxSetup)
{
    // The paying coin is read whole at every verbosity, also when its script is longer than 67 bytes: below verbosity
    // 2 the read may take MAX_SCRIPT_SIZE bytes of long coin scripts, enough for the first input's coin and no more
    // (no coin with a longer script can be spent); at verbosity 2, which lists the coins, MAX_ANSWER_BYTES.
    const CScript multisig = CScript() << OP_1 << std::vector<unsigned char>(33, 0x02) << std::vector<unsigned char>(33, 0x03) << OP_2 << OP_CHECKMULTISIG;
    const CScript longest = CScript() << std::vector<unsigned char>(MAX_SCRIPT_SIZE - 5, 0x4c) << OP_DROP << OP_TRUE;
    BOOST_REQUIRE_EQUAL(longest.size(), size_t(MAX_SCRIPT_SIZE));
    int32_t height = 31;
    for (const CScript& payer : {multisig, longest}) {
        CMutableTransaction mtx = TxWith({TextOutput(strprintf("paid by %u bytes", payer.size()))});
        mtx.vin.emplace_back(COutPoint(uint256S("07"), 1), CScript());
        const CTransaction tx(mtx);
        TxView view = ViewOf(tx, {});
        view.vin[0].spent.out.scriptPubKey = payer;
        view.vin[1].spent.out.scriptPubKey = longest;
        for (TxInView& in : view.vin) in.spent_script_size = uint32_t(in.spent.out.scriptPubKey.size());
        Confirm(view, height++);
        for (const int verbosity : {0, 1, 2}) {
            const size_t reads = index.SpentScriptLimits().size();
            const UniValue answer = Tx(tx.GetHash(), UniValue(verbosity));
            const bool given{payer.size() <= MAX_PAID_BY_SCRIPT};
            BOOST_CHECK_EQUAL(answer["paid_by"].write(), given ? "{\"type\":\"script\",\"script\":\"" + HexStr(payer) + "\"}" :
                                                                 "{\"type\":\"script\",\"script_size\":" + std::to_string(payer.size()) + "}");
            const std::vector<size_t> limits = index.SpentScriptLimits();
            BOOST_REQUIRE_EQUAL(limits.size(), reads + 1);
            BOOST_CHECK_EQUAL(limits.back(), verbosity >= 2 ? MAX_ANSWER_BYTES : size_t(MAX_SCRIPT_SIZE));
            if (verbosity >= 2) {
                BOOST_CHECK_EQUAL(answer["prevouts"][0]["script"].get_str(), HexStr(payer));
                BOOST_CHECK_EQUAL(answer["prevouts"][1]["script"].get_str(), HexStr(longest));
            }
        }
    }
}

BOOST_FIXTURE_TEST_CASE(tx_reads_checked, TxSetup)
{
    // What a read gives is checked before it is answered: an index that finds a txid but reads another transaction
    // there is damaged (-20), and so is a view from the mempool without the whole script of an output.
    const CTransaction tx(TxWith({TextOutput("stored")}));
    const uint256 asked = uint256S("0a5c");
    TxView elsewhere = ViewOf(tx, {33, 0});
    index.AddRow({33, 0}, TextScript("stored"), Brief(asked));
    index.AddTransaction(elsewhere);
    index.Show({{0, 40}});
    const Thrown other = TxError(asked);
    BOOST_CHECK_EQUAL(other.code, RPC_DATABASE_ERROR);
    BOOST_CHECK_EQUAL(other.message, "The OP_RETURN index could not be read");

    const CTransaction unconfirmed(TxWith({TextOutput("cut")}));
    TxView cut = ViewOf(unconfirmed, {-1, 0});
    cut.vout[0].script_size += 1;
    index.SetMempool(true);
    index.SetMempoolTransaction(unconfirmed.GetHash(), cut);
    UniValue answer;
    const Thrown thrown = TxAsked(unconfirmed.GetHash(), answer);
    BOOST_CHECK_EQUAL(thrown.code, RPC_DATABASE_ERROR);
    BOOST_CHECK_EQUAL(thrown.message, "The OP_RETURN index could not be read");
    BOOST_CHECK(answer.isNull());
}

BOOST_FIXTURE_TEST_CASE(block_and_tx_answers_are_ascii, TxSetup)
{
    // As for listopreturns (answers_are_ascii): whatever bytes the outputs, the paying script and the coins' scripts
    // hold, every answer of getblockopreturns and gettxopreturns, at every verbosity, holds only the bytes 0x20 to
    // 0x7e and reads back to itself; the bytes are there only as hex.
    std::vector<std::vector<unsigned char>> scripts;
    for (const opreturn::test::HostileSample& sample : opreturn::test::HostileCorpus()) {
        scripts.push_back(TextScript(std::string(sample.bytes.begin(), sample.bytes.end())));
        std::vector<unsigned char> raw{OP_RETURN};
        raw.insert(raw.end(), sample.bytes.begin(), sample.bytes.end());
        scripts.push_back(raw);
    }
    std::vector<CScript> outputs;
    for (uint32_t n = 0; n < scripts.size(); ++n) {
        TxBrief brief = Brief(TxidOf({20, n}));
        brief.paid_by = CScript(scripts[n].begin(), scripts[n].end());
        index.AddRow({20, n}, scripts[n], brief);
        outputs.emplace_back(scripts[n].begin(), scripts[n].end());
    }
    CMutableTransaction mtx = TxWith(outputs);
    for (uint32_t n = 1; n < scripts.size(); ++n) mtx.vin.emplace_back(COutPoint(uint256S("08"), n), CScript());
    const CTransaction tx(mtx);
    TxView view = ViewOf(tx, {});
    for (size_t n = 0; n < view.vin.size(); ++n) {
        view.vin[n].spent.out.scriptPubKey = CScript(scripts[n].begin(), scripts[n].end());
        view.vin[n].spent_script_size = uint32_t(scripts[n].size());
    }
    Confirm(view);
    for (const int verbosity : {0, 1, 2}) {
        const UniValue block = Block(index, HashAt(20), UniValue(verbosity));
        BOOST_CHECK(WriteChecked(block).find(opreturn::test::HOSTILE_MARKER) == std::string::npos);
        BOOST_REQUIRE_EQUAL(block["rows"].size(), scripts.size());
        const UniValue answer = Tx(tx.GetHash(), UniValue(verbosity));
        BOOST_CHECK(WriteChecked(answer).find(opreturn::test::HOSTILE_MARKER) == std::string::npos);
        BOOST_REQUIRE_EQUAL(answer["rows"].size(), scripts.size());
        BOOST_CHECK_EQUAL(answer["paid_by"]["script"].get_str(), HexStr(scripts[0]));
        for (size_t i = 0; i < scripts.size(); ++i) {
            for (const UniValue* row : {&block["rows"][i], &answer["rows"][i]}) {
                BOOST_CHECK_EQUAL(row->exists("data"), verbosity >= 1);
                if (verbosity >= 1) BOOST_CHECK_EQUAL((*row)["data"].get_str(), HexStr(ParseOpReturn(scripts[i]).data));
                if (verbosity >= 2) BOOST_CHECK_EQUAL((*row)["script"].get_str(), HexStr(scripts[i]));
            }
            if (verbosity >= 2) BOOST_CHECK_EQUAL(answer["prevouts"][i]["script"].get_str(), HexStr(scripts[i]));
        }
    }
}

BOOST_FIXTURE_TEST_CASE(tx_peak_memory, TxSetup)
{
    // A transaction near the consensus size at verbosity 2, with its peak memory: nine OP_RETURN outputs of 99,000
    // bytes and 1000 inputs, the first 200 of which spend coins with scripts of 10,000 bytes. Its rows end at the
    // byte budget (five), the coins' long scripts at theirs (104), and the call stays under 16 MB: listopreturns'
    // 10 MB and 6 MB for the transaction, its hex and its coins.
    const std::vector<unsigned char> row = opreturn::test::MakeScript(99000, 'x');
    CMutableTransaction mtx = TxWith(std::vector<CScript>(9, CScript(row.begin(), row.end())));
    for (uint32_t n = 1; n < MAX_PREVOUTS; ++n) mtx.vin.emplace_back(COutPoint(uint256S("09"), n), CScript());
    const CTransaction tx(mtx);
    BOOST_CHECK_LT(::GetSerializeSize(tx, PROTOCOL_VERSION), size_t(MAX_OUTPUT_SCRIPT_SIZE));
    const CScript longest = CScript() << std::vector<unsigned char>(MAX_SCRIPT_SIZE - 5, 0x4c) << OP_DROP << OP_TRUE;
    TxView view = ViewOf(tx, {});
    for (size_t n = 0; n < 200; ++n) {
        view.vin[n].spent.out.scriptPubKey = longest;
        view.vin[n].spent_script_size = uint32_t(longest.size());
    }
    Confirm(view);
    UniValue answer;
    const size_t grew = HeapGrowth(index, [&] { return Tx(tx.GetHash(), UniValue(2)); }, answer);
    BOOST_CHECK_EQUAL(answer["rows"].size(), 5U);
    BOOST_CHECK(answer["more"].get_bool());
    BOOST_REQUIRE_EQUAL(answer["prevouts"].size(), size_t(MAX_PREVOUTS));
    BOOST_CHECK(answer["prevouts"][103].exists("script"));
    BOOST_CHECK(!answer["prevouts"][104].exists("script"));
    BOOST_TEST_MESSAGE(strprintf("gettxopreturns: a transaction of %u bytes at verbosity 2: heap grew by at most %u bytes",
                                 ::GetSerializeSize(tx, PROTOCOL_VERSION), grew));
    BOOST_CHECK_LT(grew, 16U << 20);
}

BOOST_FIXTURE_TEST_CASE(unconfirmed_tx, TxSetup)
{
    // A transaction the index does not hold, while the list of unconfirmed outputs is kept: the mempool's view of it,
    // with 0 confirmations and no block; a coin it spends that another unconfirmed transaction made has no height
    // (the mempool gives it MEMPOOL_HEIGHT), and a coin of a block has its block's; and none asked for while the
    // list is off.
    index.Show({{0, 40}});
    CMutableTransaction mtx = TxWith({TextOutput("unconfirmed")});
    mtx.vin.emplace_back(COutPoint(uint256S("04"), 1), CScript());
    mtx.vin.emplace_back(COutPoint(uint256S("05"), 2), CScript());
    const CTransaction tx(mtx);
    TxView view = ViewOf(tx, {-1, 0});
    view.vin[0].spent_state = SpentState::UNAVAILABLE;
    view.vin[1].spent.nHeight = MEMPOOL_HEIGHT;
    view.fee = -1;
    index.SetMempool(true);
    index.SetMempoolTransaction(tx.GetHash(), view);
    UniValue answer;
    const Thrown thrown = TxAsked(tx.GetHash(), answer);
    BOOST_CHECK_EQUAL(thrown.code, 0);
    WriteChecked(answer);
    BOOST_CHECK_EQUAL(answer["confirmations"].get_int(), 0);
    for (const char* key : {"height", "blockhash", "blocktime", "blockindex", "fee"}) BOOST_CHECK(!answer.exists(key));
    BOOST_CHECK_EQUAL(answer["paid_by"]["type"].get_str(), "unavailable");
    BOOST_CHECK_EQUAL(answer["rows"][0]["data"].get_str(), HexStr(std::string("unconfirmed")));
    const UniValue& prevouts = answer["prevouts"];
    BOOST_REQUIRE_EQUAL(prevouts.size(), 3U);
    BOOST_CHECK_EQUAL(prevouts[1]["state"].get_str(), "known");
    BOOST_CHECK(!prevouts[1].exists("height"));
    BOOST_CHECK(!prevouts[1]["coinbase"].get_bool());
    BOOST_CHECK_EQUAL(prevouts[2]["height"].get_int(), 7);
    BOOST_CHECK_EQUAL(SlowCallsRunning(), 0);

    index.SetMempool(false);
    BOOST_CHECK_EQUAL(TxError(tx.GetHash()).message, "No such transaction with OP_RETURN outputs in the OP_RETURN index or the mempool");
    BOOST_CHECK_EQUAL(index.AnswerRequests(), 0U);
}

BOOST_FIXTURE_TEST_CASE(not_found_two_messages, TxSetup)
{
    // A transaction found nowhere: the first message only when the index had read every block of the active chain
    // that it will read on its own; the second while a height is still to be read, now ("pending") or after a restart
    // ("skipped", "unreadable"), while the index is a block behind the node, and when a block came while the mempool
    // was asked; a mempool that does not hold it answers "not found" too. A height the index does not read again on
    // its own ("pruned", and "trimmed" below its floor) leaves the first message.
    const std::string complete{"No such transaction with OP_RETURN outputs in the OP_RETURN index or the mempool"};
    const std::string not_yet{complete + "; the OP_RETURN index has not read every block yet, see getopreturninfo"};
    const uint256 txid = uint256S("0abc");
    index.Show({{0, 40}});
    const Thrown first = TxError(txid);
    BOOST_CHECK_EQUAL(first.code, RPC_INVALID_ADDRESS_OR_KEY);
    BOOST_CHECK_EQUAL(first.message, complete);
    index.Show({{0, 20}, {25, 40}});
    BOOST_CHECK_EQUAL(TxError(txid).message, not_yet);
    index.Show({{0, 39}});
    BOOST_CHECK_EQUAL(TxError(txid).message, not_yet);
    for (const GapReason reason : {GapReason::SKIPPED, GapReason::UNREADABLE, GapReason::PRUNED}) {
        index.SetGapReason({21, 22}, reason);
        index.Show({{0, 20}, {23, 40}});
        BOOST_CHECK_EQUAL(TxError(txid).message, reason == GapReason::PRUNED ? complete : not_yet);
    }
    index.SetGapReason({21, 22}, GapReason::PENDING);
    index.Show({{10, 40}}, 10);
    BOOST_CHECK_EQUAL(TxError(txid).message, complete);

    index.Show({{0, 40}});
    index.SetMempool(true);
    UniValue answer;
    BOOST_CHECK_EQUAL(TxAsked(txid, answer).message, complete);
    BOOST_CHECK_EQUAL(TxAsked(txid, answer, [&] { MineTo(41); }).message, not_yet);
}

BOOST_FIXTURE_TEST_CASE(slow_slots, TxSetup)
{
    // Two calls wait for the mempool, with a wait longer than the test; a third is refused with -1 by the count of
    // slots alone: given a slot, it would wait and time out. The two end when the index's thread answers them (neither
    // transaction is in the mempool). A call whose wait runs out ends with -1 and withdraws its request: the index's
    // thread finds none to answer. Nothing here depends on how long a step takes.
    index.Show({{0, 40}});
    index.SetMempool(true);
    std::vector<Thrown> waited(2);
    std::vector<std::thread> calls;
    for (size_t i = 0; i < 2; ++i) {
        calls.emplace_back([&, i] {
            waited[i] = Catch([&] { TxAnswer(index, TxParams(uint256S(strprintf("%x", i + 1))), std::chrono::milliseconds{50}, std::chrono::minutes{2}); });
        });
    }
    BOOST_CHECK(WaitFor([&] { return SlowCallsRunning() == 2; }));
    const Thrown third = TxError(uint256S("3"), std::chrono::milliseconds{1});
    BOOST_CHECK_EQUAL(third.code, RPC_MISC_ERROR);
    BOOST_CHECK_EQUAL(third.message, "Too many slow OP_RETURN calls are running, try again");
    size_t answered = 0;
    BOOST_CHECK(WaitFor([&] { return (answered += index.AnswerRequests()) == 2; }));
    for (std::thread& call : calls) call.join();
    for (size_t i = 0; i < 2; ++i) {
        BOOST_CHECK_EQUAL(waited[i].code, RPC_INVALID_ADDRESS_OR_KEY);
        BOOST_CHECK_EQUAL(waited[i].message, "No such transaction with OP_RETURN outputs in the OP_RETURN index or the mempool");
    }
    BOOST_CHECK_EQUAL(SlowCallsRunning(), 0);

    const auto start = std::chrono::steady_clock::now();
    const Thrown timed_out = TxError(uint256S("4"), std::chrono::milliseconds{50});
    BOOST_CHECK_GE(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count(), 50);
    BOOST_CHECK_EQUAL(timed_out.code, RPC_MISC_ERROR);
    BOOST_CHECK_EQUAL(timed_out.message, "Timed out reading the transaction from the mempool, try again");
    BOOST_CHECK_EQUAL(SlowCallsRunning(), 0);
    BOOST_CHECK_EQUAL(index.AnswerRequests(), 0U);
}

BOOST_FIXTURE_TEST_CASE(tx_errors, TxSetup)
{
    // The argument checks in the order of their positions, an index that cannot answer, a read that fails, and no
    // echo of either argument; no cs_main while the index is read.
    const CTransaction tx(TxWith({TextOutput("x")}));
    Confirm(ViewOf(tx, {}));
    const auto error = [&](const UniValue& params) {
        return Catch([&] { TxAnswer(index, params, std::chrono::milliseconds{50}, std::chrono::milliseconds{50}); });
    };
    UniValue params(UniValue::VARR);
    params.push_back(NullUniValue);
    params.push_back(UniValue(3));
    BOOST_CHECK_EQUAL(error(params).message, "txid must be 64 hex digits");
    BOOST_CHECK_EQUAL(error(TxParams(tx.GetHash(), UniValue(3))).message, "verbosity must be 0, 1 or 2");
    index.SetState(State::FAILED, FailReason::READ_FAILED);
    BOOST_CHECK_EQUAL(error(TxParams(tx.GetHash())).message, "The OP_RETURN index has failed, see getopreturninfo");
    index.SetState(State::RUNNING);
    index.Show({{0, 40}});
    for (const FakeRecord::Read read : {FakeRecord::Read::FIND_TRANSACTION, FakeRecord::Read::TRANSACTION}) {
        index.FailNext(read);
        const Thrown failed = error(TxParams(tx.GetHash()));
        BOOST_CHECK_EQUAL(failed.code, RPC_DATABASE_ERROR);
        BOOST_CHECK_EQUAL(failed.message, "The OP_RETURN index could not be read");
    }
    for (const opreturn::test::HostileSample& sample : opreturn::test::HostileCorpus()) {
        const UniValue value{std::string(sample.bytes.begin(), sample.bytes.end())};
        UniValue bad(UniValue::VARR);
        bad.push_back(value);
        const Thrown thrown = error(bad);
        BOOST_CHECK_EQUAL(thrown.code, RPC_INVALID_PARAMETER);
        BOOST_CHECK(thrown.message.find(opreturn::test::HOSTILE_MARKER) == std::string::npos);
        BOOST_CHECK(error(TxParams(tx.GetHash(), value)).message.find(opreturn::test::HOSTILE_MARKER) == std::string::npos);
    }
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
    Tx(tx.GetHash(), UniValue(2));
    index.BeforeRead(nullptr);
    BOOST_CHECK_EQUAL(reads, 2U);
    BOOST_CHECK(!held);
    BOOST_CHECK(index.Requests().empty());
}

// ---- getmempoolopreturns ----
//
// The cases below run the call against the fake index's list of unconfirmed outputs. The call reads only the list's
// snapshot, so no chain is needed: a case puts entries into the list, takes them out with a reason, and publishes
// snapshots, as the list does.

namespace {

//! The arguments of getmempoolopreturns, in order.
UniValue MempoolParams(const UniValue& since, const UniValue& count = NullUniValue, const UniValue& verbosity = NullUniValue)
{
    UniValue params(UniValue::VARR);
    params.push_back(since);
    params.push_back(count);
    params.push_back(verbosity);
    return params;
}

//! The answer for numeric arguments.
UniValue Mempool(FakeRecord& record, uint64_t since, int count = DEFAULT_COUNT, int verbosity = DEFAULT_VERBOSITY)
{
    return MempoolAnswer(record, MempoolParams(UniValue(since), UniValue(count), UniValue(verbosity)));
}

//! An entry as the list makes one for a transaction with `outputs` OP_RETURN outputs whose scripts have `size` bytes
//! each (the list keeps the first SCRIPT_HEAD_SIZE), with its fee and paying script looked up unless `pending`.
MempoolEntry Unconfirmed(const uint256& txid, size_t outputs = 1, size_t size = 20, bool pending = false)
{
    MempoolEntry entry;
    entry.tx = Brief(txid, pending);
    entry.tx.n_rows = outputs;
    entry.tx.n_out = outputs + 1;
    for (size_t vout = 0; vout < outputs; ++vout) {
        const std::vector<unsigned char> script = opreturn::test::MakeScript(size, 'a' + int(vout % 26));
        const ParsedScript parsed = ParseOpReturn(script, PARSE_FACTS);
        MempoolOutput output;
        output.vout = uint32_t(vout);
        output.flags = parsed.flags;
        output.script_size = uint32_t(script.size());
        output.data_size = uint32_t(parsed.data_size);
        output.script_prefix.assign(script.begin(), script.begin() + std::min<size_t>(script.size(), SCRIPT_HEAD_SIZE));
        entry.outputs.push_back(std::move(output));
    }
    return entry;
}

//! The same entry, held by the block `hash` at `height`.
MempoolEntry Confirming(MempoolEntry entry, int32_t height, const uint256& hash)
{
    entry.confirming = true;
    entry.confirming_height = height;
    entry.confirming_hash = hash;
    return entry;
}

//! A txid for the i-th transaction of a case.
uint256 MempoolTxid(size_t i)
{
    return uint256S(strprintf("%x", 0x1000 + i));
}

//! The txids of an answer's rows (one per output) or removals, in their order.
std::vector<std::string> Txids(const UniValue& list)
{
    std::vector<std::string> txids;
    for (size_t i = 0; i < list.size(); ++i) txids.push_back(list[i]["txid"].get_str());
    return txids;
}

//! The sequence numbers of an answer's rows or removals, in their order.
std::vector<int64_t> Sequences(const UniValue& list)
{
    std::vector<int64_t> sequences;
    for (size_t i = 0; i < list.size(); ++i) sequences.push_back(list[i]["sequence"].get_int64());
    return sequences;
}

//! A copy of the list as a client keeps it: one row per txid and vout, as written.
using MempoolCopy = std::map<std::pair<std::string, int64_t>, std::string>;

//! What a client must hold after an answer that says no more: every output of every entry of the snapshot.
MempoolCopy CopyOf(const MempoolSnapshot& snapshot, int verbosity = DEFAULT_VERBOSITY)
{
    MempoolCopy copy;
    for (const std::shared_ptr<const MempoolEntry>& entry : snapshot.entries) {
        for (const MempoolOutput& output : entry->outputs) {
            copy[{entry->tx.txid.GetHex(), int64_t(output.vout)}] = MempoolRowToUniv(*entry, output, verbosity).write();
        }
    }
    return copy;
}

/**
 * A client as the call's help says one works, the loop of a messenger's relay server: it keeps the epoch, `since`
 * and one row per txid and vout; it applies an answer's removals before its rows and calls again with `next` while
 * `more` is true. An answer to since 0 starts its copy, whatever its epoch; only an answer to a since above 0 that
 * says `resync` or names another epoch than the answer before makes it forget its copy and start again from 0. It
 * counts the resyncs, and requires what the help promises: the answer to since 0 is the whole list, and every answer
 * goes on.
 */
class MempoolClient
{
public:
    explicit MempoolClient(FakeRecord& record, int count = MAX_COUNT) : m_record(record), m_count(count) {}

    //! Calls until an answer says no more; returns the number of calls made.
    size_t Follow()
    {
        for (size_t calls = 1; calls <= 100000; ++calls) {
            const UniValue answer = Mempool(m_record, m_since, m_count);
            WriteChecked(answer);
            const bool resync = answer["resync"].get_bool();
            if (resync) ++resyncs;
            if (m_since > 0 && (resync || answer["epoch"].get_str() != m_epoch)) {
                copy.clear();
                m_since = 0;
                continue;
            }
            // The answer to since 0 is the whole list, whatever count says: it starts the copy, whatever its epoch.
            BOOST_REQUIRE(m_since > 0 || (!resync && !answer["more"].get_bool()));
            if (m_since == 0) copy.clear();
            m_epoch = answer["epoch"].get_str();
            const UniValue& removed = answer["removed"];
            for (size_t i = 0; i < removed.size(); ++i) {
                for (auto it = copy.begin(); it != copy.end();) {
                    it = it->first.first == removed[i]["txid"].get_str() ? copy.erase(it) : std::next(it);
                }
            }
            const UniValue& rows = answer["rows"];
            for (size_t i = 0; i < rows.size(); ++i) copy[{rows[i]["txid"].get_str(), rows[i]["vout"].get_int64()}] = rows[i].write();
            // An answer always goes on: it takes a change, or it is the last.
            const uint64_t next = uint64_t(answer["next"].get_int64());
            BOOST_REQUIRE(next > m_since || !answer["more"].get_bool());
            m_since = next;
            if (!answer["more"].get_bool()) return calls;
        }
        BOOST_FAIL("the client never came to the end of the list");
        return 0;
    }

    MempoolCopy copy;
    //! The answers that said resync.
    size_t resyncs{0};

private:
    FakeRecord& m_record;
    const int m_count;
    std::string m_epoch;
    uint64_t m_since{0};
};

//! Puts `count` transactions into the list and takes each out again (EXPIRED) at once: two changes each.
void PutAndExpire(FakeRecord& record, size_t first, size_t count)
{
    for (size_t i = first; i < first + count; ++i) {
        record.PutUnconfirmed(Unconfirmed(MempoolTxid(i)));
        record.RemoveUnconfirmed(MempoolTxid(i), MempoolRemovalReason::EXPIRED);
    }
}

} // namespace

BOOST_AUTO_TEST_CASE(mempool_since_and_next)
{
    // The changes after `since` in sequence order, although the snapshot keeps its entries in the order the list first
    // saw them; the removals among them; `next` is the last change taken, or the snapshot's last change when every
    // change was taken, also one the answer does not show.
    FakeRecord record;
    record.SetMempool(true);
    const uint256 a = MempoolTxid(0), b = MempoolTxid(1), c = MempoolTxid(2);
    record.PutUnconfirmed(Unconfirmed(a));                          // 1
    record.PutUnconfirmed(Unconfirmed(b));                          // 2
    record.PutUnconfirmed(Unconfirmed(c));                          // 3
    record.PutUnconfirmed(Unconfirmed(a));                          // 4: a changed, first in the snapshot's order
    record.RemoveUnconfirmed(b, MempoolRemovalReason::EXPIRED);     // 5
    record.PublishMempool();
    BOOST_REQUIRE_EQUAL(record.getMempoolSnapshot()->entries.front()->tx.txid, a);

    UniValue answer = Mempool(record, 0);
    BOOST_CHECK(Txids(answer["rows"]) == std::vector<std::string>({c.GetHex(), a.GetHex()}));
    BOOST_CHECK(Sequences(answer["rows"]) == std::vector<int64_t>({3, 4}));
    BOOST_CHECK_EQUAL(answer["next"].get_int64(), 5);
    BOOST_CHECK(!answer["more"].get_bool());
    BOOST_CHECK_EQUAL(answer["transactions"].get_int64(), 2);

    answer = Mempool(record, 3);
    BOOST_CHECK(Txids(answer["rows"]) == std::vector<std::string>({a.GetHex()}));
    BOOST_CHECK(Txids(answer["removed"]) == std::vector<std::string>({b.GetHex()}));
    BOOST_CHECK(Sequences(answer["removed"]) == std::vector<int64_t>({5}));
    BOOST_CHECK_EQUAL(answer["next"].get_int64(), 5);
    BOOST_CHECK(!answer["more"].get_bool());

    answer = Mempool(record, 4);
    BOOST_CHECK(answer["rows"].empty());
    BOOST_CHECK(Txids(answer["removed"]) == std::vector<std::string>({b.GetHex()}));

    // Nothing after the last change: an empty answer at the same place.
    answer = Mempool(record, 5);
    BOOST_CHECK(answer["rows"].empty() && answer["removed"].empty());
    BOOST_CHECK_EQUAL(answer["next"].get_int64(), 5);
    BOOST_CHECK(!answer["more"].get_bool());
    BOOST_CHECK(!answer["resync"].get_bool());

    // One output at a time after a since above 0: the answer ends before the next transaction and says where it ended.
    // The answer to since 0 is the whole list whatever count says.
    answer = Mempool(record, 0, 1);
    BOOST_CHECK(Txids(answer["rows"]) == std::vector<std::string>({c.GetHex(), a.GetHex()}));
    BOOST_CHECK_EQUAL(answer["next"].get_int64(), 5);
    BOOST_CHECK(!answer["more"].get_bool());
    answer = Mempool(record, 2, 1);
    BOOST_CHECK(Txids(answer["rows"]) == std::vector<std::string>({c.GetHex()}));
    BOOST_CHECK(answer["removed"].empty());
    BOOST_CHECK_EQUAL(answer["next"].get_int64(), 3);
    BOOST_CHECK(answer["more"].get_bool());
    answer = Mempool(record, 3, 1);
    BOOST_CHECK(Txids(answer["rows"]) == std::vector<std::string>({a.GetHex()}));
    BOOST_CHECK(Txids(answer["removed"]) == std::vector<std::string>({b.GetHex()}));
    BOOST_CHECK_EQUAL(answer["next"].get_int64(), 5);
    BOOST_CHECK(!answer["more"].get_bool());

    // A client that follows the list one output at a time holds exactly the list, after every change. A fresh one
    // holds it after one call: the answer to since 0 starts its copy, whatever count and its epoch.
    MempoolClient client(record, 1);
    BOOST_CHECK_EQUAL(client.Follow(), 1U);
    BOOST_CHECK(client.copy == CopyOf(*record.getMempoolSnapshot()));
    record.PutUnconfirmed(Unconfirmed(b, 2));                       // 6: b comes back, with two outputs
    record.RemoveUnconfirmed(c, MempoolRemovalReason::REPLACED);    // 7
    record.PutUnconfirmed(Unconfirmed(MempoolTxid(3)));             // 8
    record.PublishMempool();
    // b's two outputs need one answer, whose count they pass; then the removal, then the third transaction.
    BOOST_CHECK_EQUAL(client.Follow(), 2U);
    BOOST_CHECK(client.copy == CopyOf(*record.getMempoolSnapshot()));
    BOOST_CHECK_EQUAL(client.copy.size(), 4U);
}

BOOST_AUTO_TEST_CASE(mempool_merge_at_page_end)
{
    // An answer that count cuts after a since above 0 holds every change up to its "next", also a removal that comes
    // before its first row: the entries and the removals are merged by sequence number. Were the rows taken first,
    // the answer would end after the row with a "next" above the removal, which no later answer could give again,
    // and a client would keep a transaction that left.
    FakeRecord record;
    record.SetMempool(true);
    const uint256 a = MempoolTxid(0), b = MempoolTxid(1), c = MempoolTxid(2), d = MempoolTxid(3);
    record.PutUnconfirmed(Unconfirmed(a));                          // 1
    record.PutUnconfirmed(Unconfirmed(b));                          // 2
    record.PublishMempool();
    MempoolClient client(record, 1);
    BOOST_CHECK_EQUAL(client.Follow(), 1U);
    BOOST_REQUIRE_EQUAL(client.copy.size(), 2U);
    record.RemoveUnconfirmed(a, MempoolRemovalReason::REPLACED);    // 3
    record.PutUnconfirmed(Unconfirmed(c));                          // 4
    record.PutUnconfirmed(Unconfirmed(d));                          // 5
    record.PublishMempool();
    const UniValue answer = Mempool(record, 2, 1);
    BOOST_CHECK(Txids(answer["removed"]) == std::vector<std::string>({a.GetHex()}));
    BOOST_CHECK(Txids(answer["rows"]) == std::vector<std::string>({c.GetHex()}));
    BOOST_CHECK_EQUAL(answer["next"].get_int64(), 4);
    BOOST_CHECK(answer["more"].get_bool());
    // The client that held a and b holds exactly the list after two answers.
    BOOST_CHECK_EQUAL(client.Follow(), 2U);
    BOOST_CHECK(client.copy == CopyOf(*record.getMempoolSnapshot()));
}

BOOST_AUTO_TEST_CASE(no_removals_from_zero)
{
    // A client that holds nothing has nothing to remove: since 0 gives the whole list and no removal, also of a
    // transaction that left and came back, and `next` is the last change of the list. The removals after a later
    // `since` are given.
    FakeRecord record;
    record.SetMempool(true);
    const uint256 a = MempoolTxid(0), b = MempoolTxid(1);
    record.PutUnconfirmed(Unconfirmed(a));                          // 1
    record.PutUnconfirmed(Unconfirmed(b));                          // 2
    record.RemoveUnconfirmed(a, MempoolRemovalReason::REPLACED);    // 3
    record.RemoveUnconfirmed(b, MempoolRemovalReason::EXPIRED);     // 4
    record.PutUnconfirmed(Unconfirmed(b));                          // 5: b came back
    record.PublishMempool();
    UniValue answer = Mempool(record, 0);
    BOOST_CHECK(answer["removed"].empty());
    BOOST_CHECK(Txids(answer["rows"]) == std::vector<std::string>({b.GetHex()}));
    BOOST_CHECK_EQUAL(answer["next"].get_int64(), 5);
    BOOST_CHECK(!answer["more"].get_bool());
    // With only removals after the last entry, since 0 still ends at the list's last change.
    record.RemoveUnconfirmed(b, MempoolRemovalReason::CONFLICT);    // 6
    record.PublishMempool();
    answer = Mempool(record, 0);
    BOOST_CHECK(answer["rows"].empty() && answer["removed"].empty());
    BOOST_CHECK_EQUAL(answer["next"].get_int64(), 6);
    BOOST_CHECK(!answer["more"].get_bool());
    // From 1 on, every removal after it, b's first one before its return.
    answer = Mempool(record, 1);
    BOOST_CHECK(Sequences(answer["removed"]) == std::vector<int64_t>({3, 4, 6}));
    BOOST_CHECK(answer["rows"].empty());
}

BOOST_AUTO_TEST_CASE(mempool_entry_returned_again)
{
    // An entry is returned again, with a new sequence number, when its fee and paying coin become known, when a block
    // holds it ("confirming", with the block's height and hash), and when that block is disconnected ("unconfirmed"
    // again); its time stays the time the list first learned.
    FakeRecord record;
    record.SetMempool(true);
    const uint256 txid = MempoolTxid(0);
    record.PutUnconfirmed(Unconfirmed(txid, 1, 20, /*pending=*/true));
    record.PublishMempool();
    UniValue row = Mempool(record, 0)["rows"][0];
    BOOST_CHECK_EQUAL(row["sequence"].get_int64(), 1);
    BOOST_CHECK_EQUAL(row["state"].get_str(), "unconfirmed");
    BOOST_CHECK_EQUAL(row["paid_by"].write(), "{\"type\":\"pending\"}");
    BOOST_CHECK(!row.exists("fee") && !row.exists("height") && !row.exists("blockhash"));
    const int64_t time = row["time"].get_int64();
    BOOST_CHECK(time > 0);

    record.PutUnconfirmed(Unconfirmed(txid));
    record.PublishMempool();
    UniValue answer = Mempool(record, 1);
    BOOST_REQUIRE_EQUAL(answer["rows"].size(), 1U);
    row = answer["rows"][0];
    BOOST_CHECK_EQUAL(row["sequence"].get_int64(), 2);
    BOOST_CHECK_EQUAL(row["fee"].getValStr(), "0.00001500");
    BOOST_CHECK_EQUAL(row["paid_by"]["type"].get_str(), "script");
    BOOST_CHECK_EQUAL(row["time"].get_int64(), time);

    const uint256 block = uint256S("b200");
    record.PutUnconfirmed(Confirming(Unconfirmed(txid), 200, block));
    record.PublishMempool();
    answer = Mempool(record, 2);
    BOOST_REQUIRE_EQUAL(answer["rows"].size(), 1U);
    row = answer["rows"][0];
    BOOST_CHECK_EQUAL(row["sequence"].get_int64(), 3);
    BOOST_CHECK_EQUAL(row["state"].get_str(), "confirming");
    BOOST_CHECK_EQUAL(row["height"].get_int64(), 200);
    BOOST_CHECK_EQUAL(row["blockhash"].get_str(), block.GetHex());

    record.PutUnconfirmed(Unconfirmed(txid));
    record.PublishMempool();
    answer = Mempool(record, 3);
    BOOST_REQUIRE_EQUAL(answer["rows"].size(), 1U);
    row = answer["rows"][0];
    BOOST_CHECK_EQUAL(row["sequence"].get_int64(), 4);
    BOOST_CHECK_EQUAL(row["state"].get_str(), "unconfirmed");
    BOOST_CHECK(!row.exists("height") && !row.exists("blockhash"));
    BOOST_CHECK(answer["removed"].empty());
    BOOST_CHECK_EQUAL(row["time"].get_int64(), time);
}

BOOST_AUTO_TEST_CASE(mempool_removal_reasons)
{
    // Each reason by its name, with the block for "confirmed" (the index shows the transaction's rows in that block)
    // and "mined" (it does not) only; a reason this program does not know reads as "gone", which claims least.
    FakeRecord record;
    record.SetMempool(true);
    const std::vector<std::pair<MempoolRemovalReason, std::string>> reasons{
        {MempoolRemovalReason::REPLACED, "replaced"}, {MempoolRemovalReason::CONFLICT, "conflict"},
        {MempoolRemovalReason::EXPIRED, "expired"}, {MempoolRemovalReason::SIZE_LIMIT, "sizelimit"},
        {MempoolRemovalReason::REORG, "reorg"}, {MempoolRemovalReason::FULL, "full"},
        {MempoolRemovalReason::GONE, "gone"}, {MempoolRemovalReason(99), "gone"},
        {MempoolRemovalReason::MINED, "mined"}, {MempoolRemovalReason::CONFIRMED, "confirmed"}};
    for (size_t i = 0; i < reasons.size(); ++i) record.PutUnconfirmed(Unconfirmed(MempoolTxid(i)));
    const uint64_t since = reasons.size();
    const uint256 mined_in = uint256S("b0b0");
    const uint256 confirmed_in = FakeRecord::BlockHash(7);
    record.AddRow({7, 0}, TextScript("confirmed"), Brief(MempoolTxid(reasons.size() - 1)));
    record.Show({{0, 7}});
    for (size_t i = 0; i < reasons.size(); ++i) {
        const MempoolRemovalReason reason = reasons[i].first;
        const uint256 block = reason == MempoolRemovalReason::MINED ? mined_in :
                              reason == MempoolRemovalReason::CONFIRMED ? confirmed_in : uint256();
        record.RemoveUnconfirmed(MempoolTxid(i), reason, block);
    }
    record.PublishMempool();
    const UniValue answer = Mempool(record, since);
    const UniValue& removed = answer["removed"];
    BOOST_REQUIRE_EQUAL(removed.size(), reasons.size());
    for (size_t i = 0; i < reasons.size(); ++i) {
        BOOST_CHECK_EQUAL(removed[i]["txid"].get_str(), MempoolTxid(i).GetHex());
        BOOST_CHECK_EQUAL(removed[i]["sequence"].get_int64(), int64_t(since + i + 1));
        BOOST_CHECK_EQUAL(removed[i]["reason"].get_str(), reasons[i].second);
        const MempoolRemovalReason reason = reasons[i].first;
        if (reason == MempoolRemovalReason::MINED || reason == MempoolRemovalReason::CONFIRMED) {
            BOOST_CHECK_EQUAL(removed[i]["blockhash"].get_str(), (reason == MempoolRemovalReason::MINED ? mined_in : confirmed_in).GetHex());
            BOOST_CHECK_EQUAL(removed[i].size(), 4U);
        } else {
            BOOST_CHECK(removed[i].getKeys() == std::vector<std::string>({"txid", "sequence", "reason"}));
        }
    }
    BOOST_CHECK(answer["rows"].empty());
    BOOST_CHECK_EQUAL(answer["transactions"].get_int64(), 0);
}

BOOST_AUTO_TEST_CASE(mempool_resync)
{
    // A `since` the list cannot bring up to date: removals after it are forgotten (more than MEMPOOL_REMOVALS_KEPT
    // removals since), or it is above the list's last change. The answer says resync, holds no change and gives next
    // 0; a client then holds exactly the list again. A `since` at the forgotten edge, or 0, needs no resync.
    FakeRecord record;
    record.SetMempool(true);
    PutAndExpire(record, 0, MEMPOOL_REMOVALS_KEPT + 1);
    record.PutUnconfirmed(Unconfirmed(MempoolTxid(MEMPOOL_REMOVALS_KEPT + 1)));
    // The oldest removal, at sequence 2, is forgotten.
    record.ForgetRemovals(2);
    record.PublishMempool();
    const uint64_t last = record.getMempoolSnapshot()->sequence;
    BOOST_REQUIRE_EQUAL(last, 2 * (MEMPOOL_REMOVALS_KEPT + 1) + 1);
    for (const uint64_t since : {uint64_t{1}, last + 1, uint64_t(MAX_SINCE)}) {
        const UniValue answer = Mempool(record, since);
        BOOST_CHECK(answer["resync"].get_bool());
        BOOST_CHECK(answer["rows"].empty() && answer["removed"].empty());
        BOOST_CHECK_EQUAL(answer["next"].get_int64(), 0);
        BOOST_CHECK(answer["more"].get_bool());
        BOOST_CHECK_EQUAL(answer["transactions"].get_int64(), 1);
    }
    for (const uint64_t since : {uint64_t{0}, uint64_t{2}, last}) BOOST_CHECK(!Mempool(record, since)["resync"].get_bool());
    BOOST_CHECK_EQUAL(Mempool(record, 2)["removed"][0]["sequence"].get_int64(), 4);

    MempoolClient client(record);
    BOOST_CHECK_EQUAL(client.Follow(), 1U);
    BOOST_CHECK(client.copy == CopyOf(*record.getMempoolSnapshot()));

    // "more" of a resync answer is true when the list has changed since it started, also once it holds nothing (a
    // list that has not changed in its epoch: mempool_new_epoch).
    record.RemoveUnconfirmed(MempoolTxid(MEMPOOL_REMOVALS_KEPT + 1), MempoolRemovalReason::EXPIRED);
    record.ForgetRemovals(4);
    record.PublishMempool();
    const UniValue emptied = Mempool(record, 1);
    BOOST_CHECK(emptied["resync"].get_bool());
    BOOST_CHECK_EQUAL(emptied["transactions"].get_int64(), 0);
    BOOST_CHECK(emptied["more"].get_bool());
}

BOOST_AUTO_TEST_CASE(mempool_follower_ends)
{
    // A client that follows the help's loop one output at a time comes to the end of the list, also when the entries
    // it reads from 0 last changed before the removals the list still remembers: the answer to since 0 is the whole
    // list. Were it cut, its "next" would lie below the forgotten removals, the next call would ask for a resync, and
    // the client would read from 0 again, for ever. A client in step that falls more than MEMPOOL_REMOVALS_KEPT
    // removals behind gets one resync, and is up to date after the answer to since 0 that follows it.
    FakeRecord record;
    record.SetMempool(true);
    for (size_t i = 0; i < 3; ++i) record.PutUnconfirmed(Unconfirmed(MempoolTxid(i))); // 1 to 3
    PutAndExpire(record, 3, MEMPOOL_REMOVALS_KEPT + 1);
    // The oldest removal, at sequence 5, is forgotten.
    record.ForgetRemovals(5);
    record.PublishMempool();
    MempoolClient client(record, 1);
    BOOST_CHECK_EQUAL(client.Follow(), 1U);
    BOOST_CHECK(client.copy == CopyOf(*record.getMempoolSnapshot()));
    BOOST_CHECK_EQUAL(client.copy.size(), 3U);
    BOOST_CHECK_EQUAL(client.resyncs, 0U);

    const uint64_t since = record.getMempoolSnapshot()->sequence;
    PutAndExpire(record, 4 + MEMPOOL_REMOVALS_KEPT, MEMPOOL_REMOVALS_KEPT + 1);
    // Only the newest MEMPOOL_REMOVALS_KEPT removals are kept: the first one after the client's place is forgotten.
    record.ForgetRemovals(since + 2);
    record.PublishMempool();
    // The resync, then the whole list.
    BOOST_CHECK_EQUAL(client.Follow(), 2U);
    BOOST_CHECK_EQUAL(client.resyncs, 1U);
    BOOST_CHECK(client.copy == CopyOf(*record.getMempoolSnapshot()));
}

BOOST_AUTO_TEST_CASE(mempool_whole_list_from_zero)
{
    // The answer to since 0 is the whole list whatever count and the byte budget say, and holds no removal: every
    // output, in sequence order, "more" false and "next" the list's last change. Here at count 1 and MAX_COUNT, at
    // every verbosity, with three transactions of 100 outputs whose scripts pass MAX_ANSWER_BYTES from verbosity 1 on,
    // after more removals than an answer holds. After a since above 0 the same transactions come in pieces.
    FakeRecord record;
    record.SetMempool(true);
    PutAndExpire(record, 3, MAX_ANSWER_REMOVALS + 1);
    const uint64_t removed_up_to = 2 * (MAX_ANSWER_REMOVALS + 1); // the last change of PutAndExpire
    for (size_t i = 0; i < 3; ++i) record.PutUnconfirmed(Unconfirmed(MempoolTxid(i), 100, SCRIPT_HEAD_SIZE));
    record.PublishMempool();
    const MempoolSnapshotRef snapshot = record.getMempoolSnapshot();
    for (int verbosity = 0; verbosity <= MAX_VERBOSITY; ++verbosity) {
        for (const int count : {1, MAX_COUNT}) {
            const UniValue answer = Mempool(record, 0, count, verbosity);
            const UniValue& rows = answer["rows"];
            BOOST_REQUIRE_EQUAL(rows.size(), 300U);
            MempoolCopy copy;
            for (size_t i = 0; i < rows.size(); ++i) {
                copy[{rows[i]["txid"].get_str(), rows[i]["vout"].get_int64()}] = rows[i].write();
            }
            BOOST_CHECK(copy == CopyOf(*snapshot, verbosity));
            const std::vector<int64_t> sequences = Sequences(rows);
            BOOST_CHECK(std::is_sorted(sequences.begin(), sequences.end()));
            BOOST_CHECK(answer["removed"].empty());
            BOOST_CHECK(!answer["more"].get_bool());
            BOOST_CHECK_EQUAL(answer["next"].get_int64(), int64_t(snapshot->sequence));
        }
    }
    // After a since above 0: one transaction at count 1, and two at verbosity 1, where the third would pass the budget.
    BOOST_CHECK_EQUAL(Mempool(record, removed_up_to, 1)["rows"].size(), 100U);
    BOOST_CHECK_EQUAL(Mempool(record, removed_up_to, MAX_COUNT, 1)["rows"].size(), 200U);
}

BOOST_AUTO_TEST_CASE(mempool_whole_list_at_caps)
{
    // The answer to since 0 with the list as full as it may be: MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN
    // transactions with MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS outputs between them, and scripts as large as
    // MEMPOOL_MAX_BYTES + MEMPOOL_MAX_NEW_BYTES lets them be (the list counts each output's kept script and each
    // transaction's paying script once). At count 1 and every verbosity the answer holds every output once, in sequence
    // order, no removal, "more" false and "next" the list's last change. Its size stays within what the help lets a
    // client compute: each row's fields (taken as ROW_FIELDS bytes) and its paying script in hex, and the kept scripts
    // once in hex at verbosity 1 and twice at verbosity 2.
    constexpr size_t ROW_FIELDS{500};
    FakeRecord record;
    record.SetMempool(true);
    const size_t txs{MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN};
    const size_t outputs{MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS};
    const size_t paying = Unconfirmed(MempoolTxid(0)).tx.paid_by.size();
    const size_t script_size = (MEMPOOL_MAX_BYTES + MEMPOOL_MAX_NEW_BYTES - txs * paying) / outputs;
    BOOST_REQUIRE(script_size <= SCRIPT_HEAD_SIZE); // kept whole
    std::set<std::pair<std::string, int64_t>> all;
    for (size_t i = 0; i < txs; ++i) {
        // The outputs as even as they go: the first outputs % txs transactions have one more.
        const MempoolEntry entry = Unconfirmed(MempoolTxid(i), outputs / txs + (i < outputs % txs ? 1 : 0), script_size);
        for (const MempoolOutput& output : entry.outputs) all.emplace(entry.tx.txid.GetHex(), int64_t(output.vout));
        record.PutUnconfirmed(entry);
    }
    record.PublishMempool();
    const MempoolSnapshotRef snapshot = record.getMempoolSnapshot();
    BOOST_REQUIRE_EQUAL(snapshot->outputs, outputs);
    const size_t kept = outputs * script_size;
    BOOST_REQUIRE_LE(kept + txs * paying, MEMPOOL_MAX_BYTES + MEMPOOL_MAX_NEW_BYTES);
    for (int verbosity = 0; verbosity <= MAX_VERBOSITY; ++verbosity) {
        const UniValue answer = Mempool(record, 0, 1, verbosity);
        const UniValue& rows = answer["rows"];
        BOOST_REQUIRE_EQUAL(rows.size(), outputs);
        std::set<std::pair<std::string, int64_t>> held;
        for (size_t i = 0; i < rows.size(); ++i) held.emplace(rows[i]["txid"].get_str(), rows[i]["vout"].get_int64());
        BOOST_CHECK(held == all);
        const std::vector<int64_t> sequences = Sequences(rows);
        BOOST_CHECK(std::is_sorted(sequences.begin(), sequences.end()));
        BOOST_CHECK(answer["removed"].empty());
        BOOST_CHECK(!answer["more"].get_bool());
        BOOST_CHECK_EQUAL(answer["next"].get_int64(), int64_t(snapshot->sequence));
        BOOST_CHECK_LE(answer.write().size(), outputs * (ROW_FIELDS + 2 * paying) + 2 * size_t(verbosity) * kept);
    }
}

BOOST_AUTO_TEST_CASE(mempool_removals_cut_at_1000)
{
    // An answer holds at most MAX_ANSWER_REMOVALS removals and says there are more; the next answers go on from there.
    FakeRecord record;
    record.SetMempool(true);
    PutAndExpire(record, 0, MEMPOOL_REMOVALS_KEPT);
    record.PublishMempool();
    UniValue answer = Mempool(record, 1);
    BOOST_CHECK_EQUAL(answer["removed"].size(), MAX_ANSWER_REMOVALS);
    BOOST_CHECK(answer["more"].get_bool());
    BOOST_CHECK_EQUAL(answer["next"].get_int64(), int64_t(2 * MAX_ANSWER_REMOVALS));
    answer = Mempool(record, uint64_t(answer["next"].get_int64()));
    BOOST_CHECK_EQUAL(answer["removed"][0]["sequence"].get_int64(), int64_t(2 * MAX_ANSWER_REMOVALS + 2));
    size_t removals = 0;
    uint64_t since = 1;
    for (int calls = 0; calls < 5; ++calls) {
        answer = Mempool(record, since);
        removals += answer["removed"].size();
        since = uint64_t(answer["next"].get_int64());
        if (!answer["more"].get_bool()) break;
    }
    BOOST_CHECK_EQUAL(removals, MEMPOOL_REMOVALS_KEPT);
    BOOST_CHECK(!answer["more"].get_bool());
}

BOOST_AUTO_TEST_CASE(mempool_new_epoch)
{
    // The list switched off and on: a new epoch, and sequence numbers that start again. A `since` of the old epoch
    // above the new list's last change asks for a resync; a client that kept the old epoch starts again from 0.
    FakeRecord record;
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(MempoolTxid(0)));
    record.PutUnconfirmed(Unconfirmed(MempoolTxid(1)));
    record.PublishMempool();
    MempoolClient client(record);
    BOOST_CHECK_EQUAL(client.Follow(), 1U);
    const UniValue before = Mempool(record, 0);
    BOOST_CHECK_EQUAL(before["epoch"].get_str().size(), 16U);
    BOOST_CHECK(IsHex(before["epoch"].get_str()));
    record.SetMempool(false);
    record.SetMempool(true);
    const UniValue after = Mempool(record, 2);
    BOOST_CHECK(after["epoch"].get_str() != before["epoch"].get_str());
    BOOST_CHECK(after["resync"].get_bool());
    BOOST_CHECK(!after["more"].get_bool());
    record.PutUnconfirmed(Unconfirmed(MempoolTxid(2)));
    record.PutUnconfirmed(Unconfirmed(MempoolTxid(3)));
    record.PublishMempool();
    BOOST_CHECK_EQUAL(Mempool(record, 0)["rows"][0]["sequence"].get_int64(), 1);
    // A `since` of the old epoch that is not above the new list's last change gets no resync: the epoch tells. The
    // client stands at 2, the old list's last change and the new one's: another epoch than the answer before sends it
    // to 0.
    BOOST_CHECK(!Mempool(record, 1)["resync"].get_bool());
    BOOST_CHECK_EQUAL(client.Follow(), 2U);
    BOOST_CHECK_EQUAL(client.resyncs, 0U);
    BOOST_CHECK(client.copy == CopyOf(*record.getMempoolSnapshot()));
    BOOST_CHECK_EQUAL(client.copy.size(), 2U);
}

BOOST_AUTO_TEST_CASE(mempool_row_fields)
{
    // Every field of an answer and of a row, in the order of the help, at each verbosity; "dropped" and
    // "transactions" from the snapshot; a peg-in has no fee; the value an output burns.
    FakeRecord record;
    record.SetMempool(true);
    MempoolEntry entry = Unconfirmed(MempoolTxid(0), 2);
    entry.outputs[1].value = 100000;
    record.PutUnconfirmed(entry);
    MempoolEntry pegin = Unconfirmed(MempoolTxid(1));
    pegin.tx.tx_flags |= TX_HAS_PEGIN;
    record.PutUnconfirmed(pegin);
    record.SetDropped(7);
    record.PublishMempool();
    const std::vector<std::string> keys{"epoch", "resync", "transactions", "dropped", "rows", "removed", "more", "next"};
    std::vector<std::string> row_keys{"txid", "vout", "sequence", "time", "state", "pegin", "truncated", "value", "script_size",
                                      "data_size", "flags", "inputs", "outputs", "opreturns", "vsize", "fee", "paid_by"};
    for (int verbosity = 0; verbosity <= MAX_VERBOSITY; ++verbosity) {
        const UniValue answer = Mempool(record, 0, MAX_COUNT, verbosity);
        WriteChecked(answer);
        BOOST_CHECK(answer.getKeys() == keys);
        BOOST_CHECK_EQUAL(answer["epoch"].get_str(), strprintf("%016x", record.getMempoolSnapshot()->epoch));
        BOOST_CHECK_EQUAL(answer["transactions"].get_int64(), 2);
        BOOST_CHECK_EQUAL(answer["dropped"].get_int64(), 7);
        BOOST_REQUIRE_EQUAL(answer["rows"].size(), 3U);
        const UniValue& row = answer["rows"][1];
        if (verbosity >= 1) row_keys.push_back(verbosity == 1 ? "data" : "script");
        BOOST_CHECK(row.getKeys() == row_keys);
        BOOST_CHECK_EQUAL(row["vout"].get_int64(), 1);
        BOOST_CHECK_EQUAL(row["value"].getValStr(), "0.00100000");
        BOOST_CHECK_EQUAL(row["script_size"].get_int64(), 20);
        BOOST_CHECK_EQUAL(row["data_size"].get_int64(), 18);
        BOOST_CHECK_EQUAL(row["flags"].write(), "[\"push_only\",\"utf8\"]");
        BOOST_CHECK_EQUAL(row["inputs"].get_int64(), 1);
        BOOST_CHECK_EQUAL(row["outputs"].get_int64(), 3);
        BOOST_CHECK_EQUAL(row["opreturns"].get_int64(), 2);
        BOOST_CHECK_EQUAL(row["vsize"].get_int64(), 150);
        BOOST_CHECK(!row["pegin"].get_bool() && !row["truncated"].get_bool());
        BOOST_CHECK_EQUAL(row["paid_by"].write(), PaidByToUniv(entry.tx).write());
        if (verbosity >= 1) BOOST_CHECK_EQUAL(row["data"].get_str(), HexStr(std::string(18, 'b')));
        if (verbosity >= 2) BOOST_CHECK_EQUAL(row["script"].get_str(), HexStr(entry.outputs[1].script_prefix));
        const UniValue& pegin_row = answer["rows"][2];
        BOOST_CHECK(pegin_row["pegin"].get_bool());
        BOOST_CHECK(!pegin_row.exists("fee"));
    }
}

BOOST_AUTO_TEST_CASE(mempool_truncated)
{
    // The list keeps the first SCRIPT_HEAD_SIZE bytes of a script: a longer one is "truncated", its data and script
    // are what that head gives, and its sizes and flags are those of the whole script. A script of exactly that size
    // is whole.
    FakeRecord record;
    record.SetMempool(true);
    const MempoolEntry longer = Unconfirmed(MempoolTxid(0), 1, SCRIPT_HEAD_SIZE + 1000);
    const MempoolEntry whole = Unconfirmed(MempoolTxid(1), 1, SCRIPT_HEAD_SIZE);
    record.PutUnconfirmed(longer);
    record.PutUnconfirmed(whole);
    record.PublishMempool();
    const UniValue rows = Mempool(record, 0, MAX_COUNT, 2)["rows"];
    BOOST_REQUIRE_EQUAL(rows.size(), 2U);
    BOOST_CHECK(rows[0]["truncated"].get_bool());
    BOOST_CHECK_EQUAL(rows[0]["script_size"].get_int64(), int64_t(SCRIPT_HEAD_SIZE + 1000));
    // OP_RETURN and OP_PUSHDATA2 with its two bytes of size come before the data.
    BOOST_CHECK_EQUAL(rows[0]["data_size"].get_int64(), int64_t(SCRIPT_HEAD_SIZE + 1000 - 4));
    BOOST_CHECK_EQUAL(rows[0]["script"].get_str(), HexStr(longer.outputs[0].script_prefix));
    BOOST_CHECK_EQUAL(rows[0]["script"].get_str().size(), 2 * size_t(SCRIPT_HEAD_SIZE));
    BOOST_CHECK_EQUAL(rows[0]["data"].get_str(), HexStr(std::string(SCRIPT_HEAD_SIZE - 4, 'a')));
    BOOST_CHECK_EQUAL(rows[0]["flags"].write(), FlagsToUniv(longer.outputs[0].flags).write());
    BOOST_CHECK(!rows[1]["truncated"].get_bool());
    BOOST_CHECK_EQUAL(rows[1]["data"].get_str(), HexStr(std::string(SCRIPT_HEAD_SIZE - 4, 'a')));
    BOOST_CHECK_EQUAL(rows[1]["script_size"].get_int64(), int64_t(SCRIPT_HEAD_SIZE));
}

BOOST_AUTO_TEST_CASE(mempool_transactions_not_split)
{
    // The outputs of a transaction are never split: an answer after a since above 0 ends before a transaction that
    // would take it above count, and holds its first transaction whatever its number of outputs. (The answer to
    // since 0 is the whole list: mempool_whole_list_from_zero.)
    FakeRecord record;
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(MempoolTxid(3)));        // 1: the client holds it
    record.PutUnconfirmed(Unconfirmed(MempoolTxid(0), 3));     // 2
    record.PutUnconfirmed(Unconfirmed(MempoolTxid(1), 1));     // 3
    record.PutUnconfirmed(Unconfirmed(MempoolTxid(2), 2));     // 4
    record.PublishMempool();
    UniValue answer = Mempool(record, 1, 2);
    BOOST_CHECK(Txids(answer["rows"]) == std::vector<std::string>(3, MempoolTxid(0).GetHex()));
    BOOST_CHECK_EQUAL(answer["next"].get_int64(), 2);
    BOOST_CHECK(answer["more"].get_bool());
    answer = Mempool(record, 2, 2);
    BOOST_CHECK(Txids(answer["rows"]) == std::vector<std::string>({MempoolTxid(1).GetHex()}));
    BOOST_CHECK_EQUAL(answer["next"].get_int64(), 3);
    BOOST_CHECK(answer["more"].get_bool());
    answer = Mempool(record, 3, 2);
    BOOST_CHECK(Txids(answer["rows"]) == std::vector<std::string>(2, MempoolTxid(2).GetHex()));
    BOOST_CHECK_EQUAL(answer["next"].get_int64(), 4);
    BOOST_CHECK(!answer["more"].get_bool());
    BOOST_CHECK_EQUAL(Mempool(record, 1, 4)["rows"].size(), 4U);
    BOOST_CHECK_EQUAL(Mempool(record, 1, 6)["rows"].size(), 6U);
}

BOOST_AUTO_TEST_CASE(mempool_byte_budget)
{
    // From verbosity 1 on, an answer after a since above 0 ends before a transaction whose outputs would take it above
    // MAX_ANSWER_BYTES of scripts (each output's paying script and kept script, at verbosity 2 its data once more); its
    // first transaction is returned whole whatever its size. At verbosity 0 only the paying scripts count. (The answer
    // to since 0 is the whole list: mempool_whole_list_from_zero.)
    FakeRecord record;
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(MempoolTxid(3)));        // 1: the client holds it
    // Three transactions of 100 outputs with full script heads: 100 * (25 + 4096) bytes each at verbosity 1, so two fit.
    for (size_t i = 0; i < 3; ++i) record.PutUnconfirmed(Unconfirmed(MempoolTxid(i), 100, SCRIPT_HEAD_SIZE));
    record.PublishMempool();
    BOOST_CHECK_EQUAL(Mempool(record, 1, MAX_COUNT, 0)["rows"].size(), 300U);
    UniValue answer = Mempool(record, 1, MAX_COUNT, 1);
    BOOST_CHECK_EQUAL(answer["rows"].size(), 200U);
    BOOST_CHECK_EQUAL(answer["next"].get_int64(), 3);
    BOOST_CHECK(answer["more"].get_bool());
    // At verbosity 2 the data counts once more: 100 * (25 + 4096 + 4092) bytes each, so one fits.
    answer = Mempool(record, 1, MAX_COUNT, 2);
    BOOST_CHECK_EQUAL(answer["rows"].size(), 100U);
    BOOST_CHECK_EQUAL(answer["next"].get_int64(), 2);

    // A first transaction above the budget is returned whole, and the answer ends after it.
    record.SetMempool(false);
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(MempoolTxid(3)));        // 1
    record.PutUnconfirmed(Unconfirmed(MempoolTxid(0), 300, SCRIPT_HEAD_SIZE));
    record.PutUnconfirmed(Unconfirmed(MempoolTxid(1), 1));
    record.PublishMempool();
    answer = Mempool(record, 1, MAX_COUNT, 2);
    BOOST_CHECK_EQUAL(answer["rows"].size(), 300U);
    BOOST_CHECK(answer["more"].get_bool());
    BOOST_CHECK_GT(WriteChecked(answer).size(), 2 * MAX_ANSWER_BYTES);

    // The edge of the budget: two transactions whose outputs come to exactly MAX_ANSWER_BYTES at verbosity 1 are taken
    // together, and the answer ends before a third. Each output counts its paying script and its whole script, here
    // MAX_ANSWER_BYTES / 256 bytes.
    record.SetMempool(false);
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(MempoolTxid(3)));        // 1
    const size_t outputs{128};
    const size_t script_size = MAX_ANSWER_BYTES / (2 * outputs) - Unconfirmed(MempoolTxid(0)).tx.paid_by.size();
    BOOST_REQUIRE(script_size <= SCRIPT_HEAD_SIZE); // kept whole
    for (size_t i = 0; i < 3; ++i) record.PutUnconfirmed(Unconfirmed(MempoolTxid(i), outputs, script_size));
    record.PublishMempool();
    answer = Mempool(record, 1, MAX_COUNT, 1);
    BOOST_CHECK_EQUAL(answer["rows"].size(), 2 * outputs);
    BOOST_CHECK_EQUAL(answer["next"].get_int64(), 3);
    BOOST_CHECK(answer["more"].get_bool());
}

BOOST_AUTO_TEST_CASE(mempool_off)
{
    // While the list is not kept, error -1 with its constant message, before any argument is looked at; also when the
    // node keeps no index at all, through the call's handler.
    const std::string off{"The list of unconfirmed OP_RETURN outputs is off"};
    FakeRecord record;
    Thrown thrown = Catch([&] { Mempool(record, 0); });
    BOOST_CHECK_EQUAL(thrown.code, RPC_MISC_ERROR);
    BOOST_CHECK_EQUAL(thrown.message, off);
    BOOST_CHECK_EQUAL(Catch([&] { MempoolAnswer(record, MempoolParams(UniValue("x"))); }).message, off);
    record.SetMempool(true);
    BOOST_CHECK_EQUAL(Catch([&] { Mempool(record, 0); }).code, 0);
    record.SetMempool(false);
    BOOST_CHECK_EQUAL(Catch([&] { Mempool(record, 0); }).message, off);

    CRPCTable table;
    RegisterOpReturnRPCCommands(table);
    const util::Ref context;
    JSONRPCRequest request(context);
    request.strMethod = "getmempoolopreturns";
    request.params = UniValue(UniValue::VARR);
    BOOST_REQUIRE(!GetRecord());
    thrown = Catch([&] { table.execute(request); });
    BOOST_CHECK_EQUAL(thrown.code, RPC_MISC_ERROR);
    BOOST_CHECK_EQUAL(thrown.message, off);
}

BOOST_AUTO_TEST_CASE(mempool_whatever_the_index_state)
{
    // The list does not depend on the index: the call answers in every state of the index, also failed or off (the
    // tab of ferrite-qt-fext can switch the index off and keep the list), and asks the index for nothing.
    FakeRecord record;
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(MempoolTxid(0)));
    record.PublishMempool();
    const std::string expected = Mempool(record, 0).write();
    for (const State state : {State::FAILED, State::OFF, State::OPENING, State::PAUSED_LOW_DISK, State::BACKFILLING,
                              State::STOPPING, State::RUNNING}) {
        record.SetState(state, state == State::FAILED ? FailReason::WRITE_FAILED : FailReason::NONE);
        BOOST_CHECK_EQUAL(Mempool(record, 0).write(), expected);
    }
    BOOST_CHECK(record.Requests().empty());
    BOOST_CHECK(record.ReadSnapshots().empty());
}

BOOST_AUTO_TEST_CASE(mempool_errors)
{
    // The arguments are checked in the order of their positions, each with its constant message, after the list's
    // state; nothing a caller sent is repeated.
    FakeRecord record;
    record.SetMempool(true);
    const auto error = [&](const UniValue& params) { return Catch([&] { MempoolAnswer(record, params); }); };
    const std::string since_message{"since must be a whole number from 0 to 9007199254740991"};
    Thrown thrown = error(MempoolParams(Number("-1"), Number("0"), Number("3")));
    BOOST_CHECK_EQUAL(thrown.code, RPC_INVALID_PARAMETER);
    BOOST_CHECK_EQUAL(thrown.message, since_message);
    BOOST_CHECK_EQUAL(error(MempoolParams(Number("9007199254740992"))).message, since_message);
    BOOST_CHECK_EQUAL(error(MempoolParams(Number("0"), Number("0"), Number("3"))).message, "count must be a whole number from 1 to 1000");
    BOOST_CHECK_EQUAL(error(MempoolParams(Number("0"), Number("1"), Number("3"))).message, "verbosity must be 0, 1 or 2");
    BOOST_CHECK_EQUAL(error(MempoolParams(Number("9007199254740991"), Number("1000"), Number("0"))).code, 0);
    // Arguments not given take their defaults: no argument at all, and named arguments passed as null.
    BOOST_CHECK_EQUAL(error(UniValue(UniValue::VARR)).code, 0);
    BOOST_CHECK_EQUAL(error(MempoolParams(NullUniValue, NullUniValue, NullUniValue)).code, 0);
    for (const opreturn::test::HostileSample& sample : opreturn::test::HostileCorpus()) {
        const UniValue value{std::string(sample.bytes.begin(), sample.bytes.end())};
        for (const UniValue& params : {MempoolParams(value), MempoolParams(NullUniValue, value), MempoolParams(NullUniValue, NullUniValue, value)}) {
            thrown = error(params);
            BOOST_CHECK_EQUAL(thrown.code, RPC_INVALID_PARAMETER);
            BOOST_CHECK(thrown.message.find(opreturn::test::HOSTILE_MARKER) == std::string::npos);
        }
    }
}

BOOST_AUTO_TEST_CASE(mempool_answers_are_ascii)
{
    // Whatever bytes a stranger writes into an output, the answer is printable ASCII at every verbosity, and the data
    // and script come back as the hex of those bytes; also for a script that is not push-only and one a push cuts.
    FakeRecord record;
    record.SetMempool(true);
    std::vector<std::vector<unsigned char>> scripts;
    for (const opreturn::test::HostileSample& sample : opreturn::test::HostileCorpus()) scripts.push_back(opreturn::test::OneDataPush(sample.bytes));
    scripts.push_back({OP_RETURN, OP_DUP, 0xff, 0x00, 0x1b});
    scripts.push_back({OP_RETURN, 0x4c, 0x10, 0xe2, 0x80, 0xae});
    for (size_t i = 0; i < scripts.size(); ++i) {
        MempoolEntry entry = Unconfirmed(MempoolTxid(i));
        const ParsedScript parsed = ParseOpReturn(scripts[i], PARSE_FACTS);
        entry.outputs[0].flags = parsed.flags;
        entry.outputs[0].script_size = uint32_t(scripts[i].size());
        entry.outputs[0].data_size = uint32_t(parsed.data_size);
        entry.outputs[0].script_prefix = scripts[i];
        record.PutUnconfirmed(entry);
    }
    record.PublishMempool();
    for (int verbosity = 0; verbosity <= MAX_VERBOSITY; ++verbosity) {
        const UniValue answer = Mempool(record, 0, MAX_COUNT, verbosity);
        const std::string text = WriteChecked(answer);
        BOOST_CHECK(text.find(opreturn::test::HOSTILE_MARKER) == std::string::npos);
        BOOST_REQUIRE_EQUAL(answer["rows"].size(), scripts.size());
        for (size_t i = 0; verbosity >= 1 && i < scripts.size(); ++i) {
            BOOST_CHECK_EQUAL(answer["rows"][i]["data"].get_str(), HexStr(ParseOpReturn(scripts[i]).data));
            if (verbosity == 2) BOOST_CHECK_EQUAL(answer["rows"][i]["script"].get_str(), HexStr(scripts[i]));
        }
    }
}

// ---- searchopreturns ----
//
// A search is a page of listopreturns that keeps the rows its filter matches (the filter is tested in
// opreturn_filter_tests). The cases below check what the call adds: its arguments, its budgets, its counts and its
// slot, on the fake index as the cases of listopreturns do.

namespace {

//! The params of a call of searchopreturns, with the filter as JSON text.
UniValue SearchParams(const std::string& filter, const std::string& order, const UniValue& cursor = NullUniValue,
                      const UniValue& count = NullUniValue, const UniValue& maxscan = NullUniValue,
                      const UniValue& verbosity = NullUniValue, const UniValue& from = NullUniValue)
{
    UniValue parsed;
    BOOST_REQUIRE_MESSAGE(parsed.read(filter), filter);
    UniValue params(UniValue::VARR);
    for (const UniValue& value : {parsed, UniValue(order), cursor, count, from, NullUniValue, verbosity, maxscan}) {
        params.push_back(value);
    }
    return params;
}

//! A clock that stands still: a search under it never runs out of time, however slow the machine is.
std::chrono::steady_clock::time_point Frozen() { return std::chrono::steady_clock::time_point{}; }

//! A clock that moves on by one millisecond each time it is read.
struct StepClock {
    std::chrono::steady_clock::time_point now{};
    SearchClock Clock()
    {
        return [this] { return now += std::chrono::milliseconds{1}; };
    }
};

const std::string NEEDLE{"{\"text\":\"needle\"}"};

struct SearchSetup : public ChainSetup {
    //! The call with a short wait for the index, a clock that stands still unless one is given, and an interruption
    //! point that does nothing unless one is given.
    UniValue Search(const UniValue& params, const SearchClock& now = Frozen, std::chrono::milliseconds budget = SEARCH_BUDGET,
                    const std::function<void()>& interruption_point = [] {})
    {
        return SearchAnswer(index, params, interruption_point, std::chrono::milliseconds{50}, budget, now);
    }
    Thrown SearchError(const UniValue& params)
    {
        return Catch([&] { Search(params); });
    }
};

} // namespace

BOOST_AUTO_TEST_CASE(search_help)
{
    // The help line, the rules of every call's help, and the texts a client relies on.
    CRPCTable table;
    RegisterOpReturnRPCCommands(table);
    const util::Ref context;
    JSONRPCRequest request(context);
    request.strMethod = "searchopreturns";
    request.fHelp = true;
    const Thrown help = Catch([&] { table.execute(request); });
    BOOST_CHECK_EQUAL(help.code, RPC_MISC_ERROR);
    BOOST_CHECK(help.message.rfind("searchopreturns filter \"order\" ( \"cursor\" count from_height to_height verbosity maxscan )\n\n"
                                   "EXPERIMENTAL warning: this call may be removed or changed in future releases.\n\n"
                                   "Searches the OP_RETURN index for outputs that match a filter, a page at a time.\n", 0) == 0);
    for (const char c : help.message) BOOST_CHECK(c == '\n' || (c >= 0x20 && c <= 0x7e));
    BOOST_CHECK(help.message.find("-fext") == std::string::npos);
    BOOST_CHECK(help.message.find("the record") == std::string::npos);
    BOOST_CHECK(help.message.find("it does not fold case and knows nothing about characters") != std::string::npos);
    BOOST_CHECK(help.message.find("searches for at most 2 seconds, after waiting at most 2 seconds for") != std::string::npos);
    BOOST_CHECK(help.message.find("At most 2 slow calls run at a time") != std::string::npos);
    BOOST_CHECK(help.message.find("\"contains\": \"hex\",") != std::string::npos);
    BOOST_CHECK(help.message.find("(1 to 10000 bytes). Not an MWEB address.") != std::string::npos);
    BOOST_CHECK(help.message.find("The output has all of these flags (one or more)") != std::string::npos);
    BOOST_CHECK(help.message.find("The output has none of these flags (one or more)") != std::string::npos);
    BOOST_CHECK(help.message.find("\"scanned\" : n,") != std::string::npos);
    BOOST_CHECK(help.message.find("only the data in the first 65536 bytes of a script is searched") != std::string::npos);
    BOOST_CHECK(help.message.find("Check \"partial\" on every page.") != std::string::npos);
    BOOST_CHECK(help.message.find("use listopreturns with verbosity 1") != std::string::npos);
    BOOST_CHECK(help.message.find("at count, at maxscan, at the answer size, at 100 gaps or at its time limit") != std::string::npos);
    BOOST_CHECK(help.message.find("It names the last output examined, matching or not") != std::string::npos);
    BOOST_CHECK(help.message.find("whenever \"more\" is true, \"next\" is past the cursor given. An answer that does not "
                                  "move past its cursor has \"more\" false") != std::string::npos);
    BOOST_CHECK(help.message.find("An answer also ends before it holds more than 1048576 bytes of scripts") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(search_errors_are_constants)
{
    // Every check of the filter and of maxscan accepts exactly its range and refuses every other value with its one
    // message; the keys are checked before the values, and the values in the order of the help.
    const auto refuses = [](const std::function<void()>& call, int code, const std::string& message) {
        const Thrown thrown = Catch(call);
        BOOST_CHECK_EQUAL(thrown.code, code);
        BOOST_CHECK_EQUAL(thrown.message, message);
    };
    const auto filter = [](const std::string& json) {
        UniValue value;
        BOOST_REQUIRE_MESSAGE(value.read(json), json);
        return ParseFilter(value);
    };
    const std::string filter_message{"filter must be an object with at least one key"};
    const std::string key_message{"filter has an unknown or repeated key"};
    const std::string bytes_message{"contains and prefix must be hex strings of 1 to 256 bytes, and text a string of 1 to 256 bytes"};
    const std::string sizes_message{"min_data_size and max_data_size must be whole numbers from 0 to 1000000, and min_data_size must not be above max_data_size"};
    const std::string flags_message{"flags and not_flags must be non-empty arrays holding only: push_only, parse_error, empty, utf8, multi_push, number_push, over_83"};

    // maxscan: 1 to 1000000, 100000 when not given.
    const std::string maxscan_message{"maxscan must be a whole number from 1 to 1000000"};
    BOOST_CHECK_EQUAL(ParseMaxScan(NullUniValue), 100000);
    BOOST_CHECK_EQUAL(ParseMaxScan(Number("1")), 1);
    BOOST_CHECK_EQUAL(ParseMaxScan(Number("1000000")), 1000000);
    for (const char* number : {"0", "-1", "1000001"}) refuses([&] { ParseMaxScan(Number(number)); }, RPC_INVALID_PARAMETER, maxscan_message);
    for (const UniValue& value : WrongShapes()) refuses([&] { ParseMaxScan(value); }, RPC_INVALID_PARAMETER, maxscan_message);
    for (const UniValue& value : WrongNumbers()) refuses([&] { ParseMaxScan(value); }, RPC_INVALID_PARAMETER, maxscan_message);

    // filter: an object with at least one key; required.
    refuses([] { ParseFilter(NullUniValue); }, RPC_INVALID_PARAMETER, filter_message);
    for (const UniValue& value : WrongShapes()) refuses([&] { ParseFilter(value); }, RPC_INVALID_PARAMETER, filter_message);
    // Its keys: known, each once, checked before any value.
    for (const char* json : {"{\"Text\":\"a\"}", "{\"pattern\":\"a\"}", "{\"text\":\"a\",\"text\":\"b\"}", "{\"contains\":1,\"x\":1}"}) {
        refuses([&] { filter(json); }, RPC_INVALID_PARAMETER, key_message);
    }
    // contains and prefix: 1 to 256 bytes in hex, in either case; text: a string of 1 to 256 bytes.
    BOOST_CHECK(filter("{\"contains\":\"0aFF\"}").contains.front().Needle() == (std::vector<unsigned char>{0x0a, 0xff}));
    BOOST_CHECK(filter("{\"prefix\":\"7b2270223a\"}").prefix == ParseHex("7b2270223a"));
    BOOST_CHECK_EQUAL(filter("{\"contains\":\"" + std::string(512, 'a') + "\"}").contains.front().Needle().size(), 256U);
    BOOST_CHECK_EQUAL(filter("{\"text\":\"" + std::string(256, 'a') + "\"}").contains.front().Needle().size(), 256U);
    // A character of two bytes counts as two.
    BOOST_CHECK_EQUAL(filter("{\"text\":\"\\u00e9\"}").contains.front().Needle().size(), 2U);
    for (const std::string& json : std::vector<std::string>{"{\"contains\":\"\"}", "{\"contains\":\"abc\"}", "{\"contains\":\"zz\"}",
                                    "{\"contains\":\"" + std::string(514, 'a') + "\"}", std::string{"{\"prefix\":\"0x00\"}"},
                                    std::string{"{\"prefix\":12}"}, std::string{"{\"text\":\"\"}"}, std::string{"{\"text\":null}"},
                                    "{\"text\":\"" + std::string(257, 'a') + "\"}", std::string{"{\"text\":[\"a\"]}"},
                                    "{\"text\":\"" + std::string(255, 'a') + "\\u00e9\"}"}) {
        refuses([&] { filter(json); }, RPC_INVALID_PARAMETER, bytes_message);
    }
    // min_data_size and max_data_size: 0 to 1000000, the first not above the second.
    const OutputFilter sizes = filter("{\"min_data_size\":0,\"max_data_size\":1000000}");
    BOOST_CHECK_EQUAL(sizes.min_data_size, 0U);
    BOOST_CHECK_EQUAL(sizes.max_data_size, 1000000U);
    BOOST_CHECK_EQUAL(filter("{\"min_data_size\":7,\"max_data_size\":7}").max_data_size, 7U);
    for (const char* json : {"{\"min_data_size\":-1}", "{\"max_data_size\":1000001}", "{\"min_data_size\":1.5}",
                             "{\"min_data_size\":\"1\"}", "{\"min_data_size\":8,\"max_data_size\":7}", "{\"max_data_size\":null}"}) {
        refuses([&] { filter(json); }, RPC_INVALID_PARAMETER, sizes_message);
    }
    // flags and not_flags: arrays of one or more flag names, each any number of times. An empty array tests nothing:
    // refused, also beside another key.
    BOOST_CHECK_EQUAL(filter("{\"flags\":[\"utf8\",\"over_83\",\"utf8\"]}").flags, ROW_UTF8 | ROW_OVER_83);
    BOOST_CHECK_EQUAL(filter("{\"not_flags\":[\"push_only\",\"parse_error\",\"empty\",\"utf8\",\"multi_push\",\"number_push\",\"over_83\"]}").not_flags,
                      ROW_FLAGS_ALL);
    BOOST_CHECK_EQUAL(filter("{\"not_flags\":[\"empty\"]}").not_flags, ROW_EMPTY);
    for (const char* json : {"{\"flags\":\"utf8\"}", "{\"flags\":[\"UTF8\"]}", "{\"not_flags\":[1]}", "{\"flags\":[\"utf8\",null]}",
                             "{\"flags\":[]}", "{\"not_flags\":[]}", "{\"text\":\"a\",\"flags\":[]}"}) {
        refuses([&] { filter(json); }, RPC_INVALID_PARAMETER, flags_message);
    }
    // paid_by: an address of this chain or a script in hex; not an MWEB address (-5 for both).
    BOOST_CHECK(*filter("{\"paid_by\":\"51\"}").paid_by == (CScript() << OP_TRUE));
    for (const char* json : {"{\"paid_by\":\"\"}", "{\"paid_by\":\"not an address\"}", "{\"paid_by\":5}"}) {
        refuses([&] { filter(json); }, RPC_INVALID_ADDRESS_OR_KEY, "paid_by is not a valid address or hex script");
    }
    refuses([&] { filter("{\"paid_by\":\"" + EncodeDestination(StealthAddress::Random()) + "\"}"); }, RPC_INVALID_ADDRESS_OR_KEY,
            "paid_by is an MWEB address, which no transparent input spends");
    // The values in the order of the help, whatever the order of the keys.
    refuses([&] { filter("{\"not_flags\":1,\"paid_by\":1,\"text\":1}"); }, RPC_INVALID_PARAMETER, bytes_message);
    refuses([&] { filter("{\"flags\":1,\"paid_by\":1}"); }, RPC_INVALID_ADDRESS_OR_KEY, "paid_by is not a valid address or hex script");

    // The table.
    for (const Failure failure : {Failure::MAXSCAN, Failure::FILTER, Failure::FILTER_KEY, Failure::FILTER_BYTES,
                                  Failure::FILTER_SIZES, Failure::FILTER_FLAGS, Failure::PAID_BY, Failure::PAID_BY_MWEB}) {
        const FailureText& text = Describe(failure);
        BOOST_CHECK(IsPrintableAscii(text.message));
        BOOST_CHECK(text.code == RPC_INVALID_PARAMETER || text.code == RPC_INVALID_ADDRESS_OR_KEY);
    }

    // No message holds what the caller sent, as a key, a value or a flag. (Any text of 1 to 256 bytes is a valid
    // `text`.)
    for (const opreturn::test::HostileSample& sample : opreturn::test::HostileCorpus()) {
        const std::string text(sample.bytes.begin(), sample.bytes.end());
        std::vector<UniValue> values;
        for (const char* key : {"contains", "prefix", "paid_by", "min_data_size", "flags", "not_flags"}) {
            UniValue object(UniValue::VOBJ);
            object.pushKV(key, text);
            values.push_back(object);
        }
        UniValue named(UniValue::VOBJ);
        named.pushKV(text, 1);
        values.push_back(named);
        UniValue listed(UniValue::VOBJ);
        UniValue names(UniValue::VARR);
        names.push_back(text);
        listed.pushKV("flags", names);
        values.push_back(listed);
        for (const UniValue& value : values) {
            const Thrown thrown = Catch([&] { ParseFilter(value); });
            BOOST_CHECK(thrown.code == RPC_INVALID_PARAMETER || thrown.code == RPC_INVALID_ADDRESS_OR_KEY);
            BOOST_CHECK(thrown.message.find(opreturn::test::HOSTILE_MARKER) == std::string::npos);
            BOOST_CHECK(IsPrintableAscii(thrown.message));
        }
    }
}

BOOST_FIXTURE_TEST_CASE(search_order_of_checks, SearchSetup)
{
    // The index's state first, then the arguments in their order: filter, order, cursor, count, heights, verbosity,
    // maxscan. A request that is not valid takes no slot of the slow calls.
    index.Show({{0, 40}});
    const auto error = [&](const UniValue& params) { return SearchError(params).message; };
    BOOST_CHECK_EQUAL(error(SearchParams("{}", "up")), "filter must be an object with at least one key");
    BOOST_CHECK_EQUAL(error(SearchParams(NEEDLE, "up", UniValue("x"))), "order must be \"asc\" or \"desc\"");
    BOOST_CHECK_EQUAL(error(SearchParams(NEEDLE, "asc", UniValue("x"), UniValue(0))), "cursor is not valid");
    BOOST_CHECK_EQUAL(error(SearchParams(NEEDLE, "asc", NullUniValue, UniValue(0), UniValue(0))), "count must be a whole number from 1 to 1000");
    BOOST_CHECK_EQUAL(error(SearchParams(NEEDLE, "asc", NullUniValue, NullUniValue, UniValue(0), UniValue(3), UniValue(-1))),
                      "from_height and to_height must be whole numbers from 0 to 2147483647, and from_height must not be above to_height");
    BOOST_CHECK_EQUAL(error(SearchParams(NEEDLE, "asc", NullUniValue, NullUniValue, UniValue(0), UniValue(3))), "verbosity must be 0, 1 or 2");
    BOOST_CHECK_EQUAL(error(SearchParams(NEEDLE, "asc", NullUniValue, NullUniValue, UniValue(0))), "maxscan must be a whole number from 1 to 1000000");
    BOOST_CHECK_EQUAL(SlowCallsRunning(), 0);
    index.SetState(State::OFF);
    BOOST_CHECK_EQUAL(error(SearchParams("{}", "up")), "The OP_RETURN index is off");
}

BOOST_FIXTURE_TEST_CASE(search_next_until_end, SearchSetup)
{
    // Continued with "next" until "more" is false, a search returns exactly the rows that one search of everything
    // returns, each once, in either order, whichever limit ends each call (count, maxscan); and its calls examine
    // every output of the bounds once in all. A call that ends with "more" hands back a cursor past the one it was
    // given, also when it ended at maxscan without a match, so a client's loop always gets further.
    std::vector<std::string> needles;
    int64_t outputs = 0;
    for (int32_t height = 1; height < 40; ++height) {
        for (uint32_t n = 0; n < uint32_t(1 + height % 3); ++n) {
            const bool needle = (height + n) % 3 == 0;
            Message({height, n}, strprintf("%s %d %d", needle ? "a needle" : "hay", height, n));
            if (needle) needles.push_back(strprintf("%d:%d", height, n));
            ++outputs;
        }
    }
    index.Show({{0, 40}});
    const UniValue whole = Search(SearchParams(NEEDLE, "asc", NullUniValue, UniValue(1000)));
    BOOST_CHECK(Keys(whole) == needles);
    BOOST_CHECK_EQUAL(whole["scanned"].get_int64(), outputs);
    BOOST_CHECK_EQUAL(whole["partial"].get_int64(), 0);
    BOOST_CHECK(!whole["more"].get_bool());
    for (const std::string& order : {std::string{"asc"}, std::string{"desc"}}) {
        for (const std::pair<int, int>& limits : std::vector<std::pair<int, int>>{{1, 1000}, {3, 7}, {1000, 5}, {2, 1}}) {
            std::vector<std::string> seen;
            int64_t scanned = 0;
            UniValue cursor;
            for (int call = 0; call < 1000; ++call) {
                const UniValue answer = Search(SearchParams(NEEDLE, order, cursor, UniValue(limits.first), UniValue(limits.second)));
                WriteChecked(answer);
                BOOST_CHECK_LE(answer["rows"].size(), size_t(limits.first));
                BOOST_CHECK_LE(answer["scanned"].get_int64(), limits.second);
                for (const std::string& key : Keys(answer)) seen.push_back(key);
                scanned += answer["scanned"].get_int64();
                if (!answer["more"].get_bool()) break;
                BOOST_CHECK_GE(answer["scanned"].get_int64(), 1);
                BOOST_CHECK(answer["next"].isStr() && answer["next"].write() != cursor.write());
                cursor = answer["next"];
            }
            std::vector<std::string> expected = needles;
            if (order == "desc") std::reverse(expected.begin(), expected.end());
            BOOST_CHECK_MESSAGE(seen == expected, order << " with count " << limits.first << " and maxscan " << limits.second);
            BOOST_CHECK_EQUAL(scanned, outputs);
        }
    }
}

BOOST_FIXTURE_TEST_CASE(search_scan_budget, SearchSetup)
{
    // A call examines at most maxscan outputs, matching or not, and ends there with "more"; "next" names the last
    // output examined, and "range" the heights it examined. count ends a call the same way.
    for (uint32_t n = 0; n < 10; ++n) Message({10, n}, n == 9 ? "needle" : "hay");
    Message({20, 0}, "needle");
    index.Show({{0, 40}});
    UniValue answer = Search(SearchParams(NEEDLE, "asc", NullUniValue, NullUniValue, UniValue(4)));
    BOOST_CHECK(Keys(answer).empty());
    BOOST_CHECK_EQUAL(answer["scanned"].get_int(), 4);
    BOOST_CHECK(answer["more"].get_bool());
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 10, 3, HashAt(10)}));
    BOOST_CHECK_EQUAL(answer["range"]["from"].get_int(), 0);
    BOOST_CHECK_EQUAL(answer["range"]["to"].get_int(), 10);
    answer = Search(SearchParams(NEEDLE, "asc", answer["next"], NullUniValue, UniValue(6)));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"10:9"});
    BOOST_CHECK_EQUAL(answer["scanned"].get_int(), 6);
    BOOST_CHECK(answer["more"].get_bool());
    answer = Search(SearchParams(NEEDLE, "asc", answer["next"]));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"20:0"});
    BOOST_CHECK_EQUAL(answer["scanned"].get_int(), 1);
    BOOST_CHECK(!answer["more"].get_bool());

    answer = Search(SearchParams(NEEDLE, "desc", NullUniValue, UniValue(1)));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"20:0"});
    BOOST_CHECK_EQUAL(answer["scanned"].get_int(), 1);
    BOOST_CHECK(NextOf(answer) == (Cursor{true, 20, 0, HashAt(20)}));
    answer = Search(SearchParams(NEEDLE, "desc", answer["next"], NullUniValue, UniValue(3)));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"10:9"});
    BOOST_CHECK(NextOf(answer) == (Cursor{true, 10, 7, HashAt(10)}));

    // The byte budget of listopreturns: the call ends before a match that would take it past 1048576 bytes, which
    // the next call examines again.
    for (uint32_t n = 0; n < 2; ++n) index.AddRow({30, n}, opreturn::test::MakeScript(600000, 'n'), Brief(TxidOf({30, n})));
    index.Show({{0, 40}});
    answer = Search(SearchParams("{\"prefix\":\"6e6e\"}", "asc", NullUniValue, NullUniValue, NullUniValue, NullUniValue, UniValue(30)));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"30:0"});
    BOOST_CHECK_EQUAL(answer["scanned"].get_int(), 1);
    BOOST_CHECK(answer["more"].get_bool());
    answer = Search(SearchParams("{\"prefix\":\"6e6e\"}", "asc", answer["next"], NullUniValue, NullUniValue, NullUniValue, UniValue(30)));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"30:1"});
}

BOOST_FIXTURE_TEST_CASE(search_time_limit, SearchSetup)
{
    // A call searches for at most its time, here with a clock that moves on one millisecond each time it is read:
    // the search reads it as it begins and after each output, so with 10 ms it examines 10 outputs.
    for (int32_t height = 1; height <= 30; ++height) Message({height, 0}, "hay");
    index.Show({{0, 40}});
    StepClock clock;
    UniValue answer = Search(SearchParams(NEEDLE, "asc"), clock.Clock(), std::chrono::milliseconds{10});
    BOOST_CHECK_EQUAL(answer["scanned"].get_int(), 10);
    BOOST_CHECK(answer["more"].get_bool());
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 10, 0, HashAt(10)}));
    // The next call goes on from there.
    answer = Search(SearchParams(NEEDLE, "asc", answer["next"]), clock.Clock(), std::chrono::milliseconds{10});
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 20, 0, HashAt(20)}));

    // The two builds of an answer share the time: when the chain changed while the first read, the second searches
    // for what is left, and at least one output.
    bool raised = false;
    index.BeforeRead([&](const VisibilityRef&) {
        if (raised) return;
        raised = true;
        index.RaiseRemovals();
        index.Show({{0, 40}});
    });
    answer = Search(SearchParams(NEEDLE, "asc"), clock.Clock(), std::chrono::milliseconds{10});
    BOOST_CHECK(raised);
    BOOST_CHECK_EQUAL(answer["scanned"].get_int(), 1);
    BOOST_CHECK(answer["more"].get_bool());
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 1, 0, HashAt(1)}));
    index.BeforeRead(nullptr);
}

BOOST_FIXTURE_TEST_CASE(search_asc_waits_for_every_coin, SearchSetup)
{
    // Order "asc" returns only rows that will not change: it ends before a row whose transaction still has a coin to
    // look up, whether that row matches or not, says so in "waiting", and hands back the position before it. Order
    // "desc" examines such a row as any other, but no paid_by matches a payer that is not known yet.
    Message({10, 0}, "needle one");
    Message({10, 1}, "hay");
    Message({12, 0}, "hay", /* pending */ true);
    Message({12, 1}, "needle two", /* pending */ true);
    index.Show({{0, 40}});
    UniValue answer = Search(SearchParams(NEEDLE, "asc"));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"10:0"});
    BOOST_CHECK_EQUAL(answer["waiting"]["reason"].get_str(), "pending");
    BOOST_CHECK_EQUAL(answer["waiting"]["height"].get_int(), 12);
    BOOST_CHECK_EQUAL(answer["scanned"].get_int(), 2);
    BOOST_CHECK(!answer["more"].get_bool());
    BOOST_CHECK(NextOf(answer) == (Cursor{false, 11, CURSOR_ROW_ASC_DONE, HashAt(11)}));
    // Called again with that cursor before the coin is looked up, it cannot move past it, and says why: nothing
    // examined, the same cursor back, "more" false and "waiting" with the height.
    const UniValue again = Search(SearchParams(NEEDLE, "asc", answer["next"]));
    BOOST_CHECK(Keys(again).empty());
    BOOST_CHECK_EQUAL(again["scanned"].get_int(), 0);
    BOOST_CHECK(!again["more"].get_bool());
    BOOST_CHECK_EQUAL(again["waiting"]["reason"].get_str(), "pending");
    BOOST_CHECK_EQUAL(again["waiting"]["height"].get_int(), 12);
    BOOST_CHECK_EQUAL(again["next"].get_str(), answer["next"].get_str());

    answer = Search(SearchParams(NEEDLE, "desc"));
    BOOST_CHECK((Keys(answer) == std::vector<std::string>{"12:1", "10:0"}));
    BOOST_CHECK_EQUAL(answer["rows"][0]["paid_by"]["type"].get_str(), "pending");
    answer = Search(SearchParams("{\"paid_by\":\"" + HexStr(Brief(uint256()).paid_by) + "\"}", "desc"));
    BOOST_CHECK((Keys(answer) == std::vector<std::string>{"10:1", "10:0"}));
    BOOST_CHECK_EQUAL(answer["scanned"].get_int(), 4);
}

BOOST_FIXTURE_TEST_CASE(search_partial, SearchSetup)
{
    // The data within the first 65536 bytes of a script is searched: an output whose data goes on after them and
    // does not hold the bytes there is counted in "partial" and not returned; one that holds them there is returned.
    std::vector<unsigned char> late(70000, 'x');
    std::copy_n("needle", 6, late.end() - 100);
    std::vector<unsigned char> early(70000, 'x');
    std::copy_n("needle", 6, early.begin() + 100);
    index.AddRow({10, 0}, opreturn::test::OneDataPush(late), Brief(TxidOf({10, 0})));
    index.AddRow({11, 0}, opreturn::test::OneDataPush(early), Brief(TxidOf({11, 0})));
    Message({12, 0}, "hay");
    index.Show({{0, 40}});
    const UniValue answer = Search(SearchParams(NEEDLE, "asc", NullUniValue, NullUniValue, NullUniValue, UniValue(0)));
    BOOST_CHECK(Keys(answer) == std::vector<std::string>{"11:0"});
    BOOST_CHECK_EQUAL(answer["scanned"].get_int(), 3);
    BOOST_CHECK_EQUAL(answer["partial"].get_int(), 1);
    // With a one-output scan budget the first page is empty but incomplete.
    // Its cursor passes the late match, even at the highest verbosity.
    const UniValue first = Search(SearchParams(NEEDLE, "asc", NullUniValue, NullUniValue, UniValue(1), UniValue(2)));
    BOOST_CHECK(Keys(first).empty());
    BOOST_CHECK_EQUAL(first["partial"].get_int(), 1);
    BOOST_REQUIRE(first["more"].get_bool());
    BOOST_CHECK(NextOf(first) == (Cursor{false, 10, 0, HashAt(10)}));
    const UniValue rest = Search(SearchParams(NEEDLE, "asc", first["next"]));
    BOOST_CHECK(Keys(rest) == std::vector<std::string>{"11:0"});
    BOOST_CHECK_EQUAL(rest["partial"].get_int(), 0);
    // A fresh unfiltered scan can read the full data of the skipped output.
    const UniValue listed = List(ListParams("asc", NullUniValue, NullUniValue, UniValue(10), UniValue(10), UniValue(1)));
    BOOST_REQUIRE(Keys(listed) == std::vector<std::string>{"10:0"});
    BOOST_CHECK(listed["rows"][0]["data"].get_str() == HexStr(late));
    // A read of the piece that fails is error -20.
    index.FailNext(FakeRecord::Read::SCRIPT);
    BOOST_CHECK_EQUAL(SearchError(SearchParams(NEEDLE, "asc")).code, RPC_DATABASE_ERROR);
}

BOOST_FIXTURE_TEST_CASE(search_interruption_point, SearchSetup)
{
    // A search calls the node's interruption point every 5000 outputs it examines. The tree's own one throws
    // "Shutting down" (-9) once the rpc server stops, as it is in a unit test: that ends the call and frees its slot.
    for (uint32_t n = 0; n < 12000; ++n) index.AddRow({20, n}, TextScript("hay"), Brief(TxidOf({20, n})));
    index.Show({{0, 40}});
    int calls = 0;
    const UniValue answer = Search(SearchParams(NEEDLE, "asc", NullUniValue, NullUniValue, UniValue(1000000)), Frozen, SEARCH_BUDGET,
                                   [&] { ++calls; });
    BOOST_CHECK_EQUAL(answer["scanned"].get_int(), 12000);
    BOOST_CHECK_EQUAL(calls, 2);
    BOOST_REQUIRE(!IsRPCRunning());
    const Thrown stopped = Catch([&] { Search(SearchParams(NEEDLE, "asc"), Frozen, SEARCH_BUDGET, RpcInterruptionPoint); });
    BOOST_CHECK_EQUAL(stopped.code, RPC_CLIENT_NOT_CONNECTED);
    BOOST_CHECK_EQUAL(stopped.message, "Shutting down");
    BOOST_CHECK_EQUAL(SlowCallsRunning(), 0);
}

BOOST_FIXTURE_TEST_CASE(search_slots, SearchSetup)
{
    // A search holds one of the two slots of the slow calls, which it shares with gettxopreturns while that waits for
    // the mempool: with a search and such a call running, a third slow call of either kind gets -1 at once, and a
    // request that is not valid its own error. Here the search waits in its first read until the test lets it go on.
    Message({10, 0}, "hay");
    index.Show({{0, 40}});
    index.SetMempool(true);
    std::atomic<int> reads{0};
    std::atomic<bool> go_on{false};
    index.BeforeRead([&](const VisibilityRef&) {
        if (reads++ > 0) return;
        while (!go_on) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    });
    Thrown searched;
    std::thread search([&] { searched = Catch([&] { Search(SearchParams(NEEDLE, "asc")); }); });
    BOOST_CHECK(WaitFor([&] { return reads.load() == 1; }));
    BOOST_CHECK_EQUAL(SlowCallsRunning(), 1);
    Thrown waited;
    std::thread tx([&] {
        waited = Catch([&] { TxAnswer(index, TxParams(uint256S("1")), std::chrono::milliseconds{50}, std::chrono::minutes{2}); });
    });
    BOOST_CHECK(WaitFor([&] { return SlowCallsRunning() == 2; }));
    const Thrown third = SearchError(SearchParams(NEEDLE, "asc"));
    BOOST_CHECK_EQUAL(third.code, RPC_MISC_ERROR);
    BOOST_CHECK_EQUAL(third.message, "Too many slow OP_RETURN calls are running, try again");
    const Thrown fourth = Catch([&] { TxAnswer(index, TxParams(uint256S("2")), std::chrono::milliseconds{50}, std::chrono::milliseconds{1}); });
    BOOST_CHECK_EQUAL(fourth.message, "Too many slow OP_RETURN calls are running, try again");
    BOOST_CHECK_EQUAL(SearchError(SearchParams(NEEDLE, "asc", NullUniValue, UniValue(0))).message, "count must be a whole number from 1 to 1000");
    size_t answered = 0;
    BOOST_CHECK(WaitFor([&] { return (answered += index.AnswerRequests()) == 1; }));
    tx.join();
    BOOST_CHECK_EQUAL(waited.code, RPC_INVALID_ADDRESS_OR_KEY);
    go_on = true;
    search.join();
    BOOST_CHECK_EQUAL(searched.code, 0);
    BOOST_CHECK_EQUAL(SlowCallsRunning(), 0);
    index.BeforeRead(nullptr);
}

BOOST_AUTO_TEST_SUITE_END()
