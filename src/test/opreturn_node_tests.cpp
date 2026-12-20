// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <opreturn/node.h>

#include <interfaces/chain.h>
#include <interfaces/handler.h>
#include <interfaces/opreturn.h>
#include <key.h>
#include <node/context.h>
#include <node/ui_interface.h>
#include <opreturn/names.h>
#include <opreturn/options.h>
#include <opreturn/registry.h>
#include <primitives/transaction.h>
#include <script/interpreter.h>
#include <script/script.h>
#include <sync.h>
#include <test/util/opreturn.h>
#include <test/util/setup_common.h>
#include <tinyformat.h>
#include <util/system.h>
#include <util/translation.h>
#include <validation.h>
#include <validationinterface.h>
#include <warnings.h>

#include <boost/signals2/connection.hpp>
#include <boost/test/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace opreturn;
using opreturn::test::LogLines;

namespace {

using Clock = std::chrono::steady_clock;

template <typename F>
bool WaitUntil(F condition, std::chrono::milliseconds timeout = std::chrono::milliseconds{20000})
{
    const auto end = Clock::now() + timeout;
    while (!condition()) {
        if (Clock::now() > end) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return true;
}

//! The index's options, as SetupServerArgs registers them through AddArgs, with a command line.
struct TestArgs {
    ArgsManager args;

    explicit TestArgs(const std::vector<std::string>& command_line = {})
    {
        AddArgs(args);
        std::vector<const char*> argv{"ferrited"};
        for (const std::string& arg : command_line) argv.push_back(arg.c_str());
        std::string error;
        BOOST_REQUIRE_MESSAGE(args.ParseParameters(int(argv.size()), argv.data(), error), error);
    }
};

//! A chain client that does nothing, standing for the wallet's, which init makes before the index's.
class OtherClient final : public interfaces::ChainClient
{
public:
    void registerRpcs() override {}
    bool verify() override { return true; }
    bool load() override { return true; }
    void start(CScheduler&) override {}
    void flush() override {}
    void stop() override {}
    void setMockTime(int64_t) override {}
};

//! A program's node context with its own options, as AppInitInterfaces gives it to Construct: the wallet's chain
//! client is made first.
struct Host {
    TestArgs test_args;
    NodeContext node;
    interfaces::ChainClient* other{nullptr};

    explicit Host(const std::vector<std::string>& command_line = {}, bool disable_wallet = false) : test_args(command_line)
    {
        if (disable_wallet) test_args.args.ForceSetArg("-disablewallet", "1");
        node.args = &test_args.args;
        node.chain_clients.push_back(MakeUnique<OtherClient>());
        other = node.chain_clients.back().get();
    }
    ~Host()
    {
        // As Shutdown does: flush and stop every client, then let go of them.
        for (const auto& client : node.chain_clients) {
            client->flush();
            client->stop();
        }
        node.chain_clients.clear();
        node.args = nullptr;
    }
    //! The index's chain client: the one Construct appended after the wallet's.
    interfaces::ChainClient& Client()
    {
        BOOST_REQUIRE_EQUAL(node.chain_clients.size(), 2U);
        BOOST_REQUIRE(node.chain_clients.front().get() == other);
        return *node.chain_clients.back();
    }
    //! What the GUI host's extension does after the node's base initialization (FextExtension::attachNode): it works
    //! out the options with the tab's stored choices and hands them to the index. Whether it could.
    bool HandOver(const StoredChoices& stored)
    {
        const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
        BOOST_REQUIRE(record);
        Options options;
        std::string error;
        if (!ResolveOptions(test_args.args, stored, ReadNodeFacts(test_args.args), /*gui_host=*/true, options, error)) return false;
        record->setStartOptions(options);
        return true;
    }
    //! As init: verify(), and when it passes, load() and start().
    bool Start(CScheduler& scheduler)
    {
        interfaces::ChainClient& client = Client();
        if (!client.verify()) return false;
        client.load();
        client.start(scheduler);
        return true;
    }
};

//! Sets the program a GUI host for one test.
struct GuiHost {
    explicit GuiHost(bool gui_host = true) { SetGuiHost(gui_host); }
    ~GuiHost() { SetGuiHost(false); }
};

std::string Set(Option option, const std::string& value) { return std::string(OptionName(option)) + "=" + value; }
std::string SetAlias(Option option, const std::string& value) { return std::string(OptionAlias(option)) + "=" + value; }

//! Whether the index is kept: until it reads older blocks, a new index covers only the blocks connected after its
//! start, so it is BACKFILLING rather than RUNNING.
bool Kept(const std::shared_ptr<interfaces::OpReturnRecord>& record)
{
    if (!record) return false;
    const State state = record->getStatus().state;
    return state == State::RUNNING || state == State::BACKFILLING;
}

CScript OpReturn(const std::string& text)
{
    return CScript() << OP_RETURN << std::vector<unsigned char>(text.begin(), text.end());
}

constexpr uint64_t MIB{1024 * 1024};

//! The index's directory.
fs::path IndexDir()
{
    return GetDataDir() / "indexes" / INDEX_DIR_NAME;
}

//! The texts InitError shows, as the GUI's message box gets them, while it exists.
class MessageBoxes
{
    boost::signals2::connection m_connection;

public:
    std::vector<std::string> texts;

    MessageBoxes()
    {
        m_connection = uiInterface.ThreadSafeMessageBox_connect([this](const bilingual_str& message, const std::string&, unsigned int) {
            texts.push_back(message.original);
            return false;
        });
    }
    ~MessageBoxes() { m_connection.disconnect(); }
};

//! The node's warning about the index, and how often the node told its GUI that its warnings changed, while it
//! exists. It clears the node's warnings of this kind at both ends, so that no test sees another's.
class Warnings
{
    boost::signals2::connection m_connection;
    std::shared_ptr<std::atomic<int>> m_changes{std::make_shared<std::atomic<int>>(0)};

public:
    Warnings()
    {
        SetMiscWarning(Untranslated(""));
        const std::shared_ptr<std::atomic<int>> changes = m_changes;
        m_connection = uiInterface.NotifyAlertChanged_connect([changes] { ++*changes; });
    }
    ~Warnings()
    {
        m_connection.disconnect();
        SetMiscWarning(Untranslated(""));
    }
    //! Whether the node's warnings hold the sentence of a failed index.
    bool Failed() const { return GetWarnings(true).original.find("The OP_RETURN index has failed and is no longer updated. See getopreturninfo.") != std::string::npos; }
    int Changes() const { return *m_changes; }
};

//! Puts a file where the index's directory goes, so that the index cannot open its database and fails at load().
void BlockIndexDir()
{
    fs::remove_all(IndexDir());
    fs::create_directories(IndexDir().parent_path());
    std::ofstream file{IndexDir().string()};
    file << "not a directory\n";
}

/**
 * The prune mode and target as the node's base initialization sets them from -prune=<mib> (AppInitParameterInteraction
 * in src/init.cpp), before AppInitInterfaces, until the end of the scope. This test program cannot start its node
 * with -prune: its earlier set-ups have enabled the compact filters of the -blockfilterindex default, which init
 * then finds enabled and does not allow with -prune.
 */
class Pruning
{
    const bool m_mode{fPruneMode};
    const uint64_t m_target{nPruneTarget};

public:
    explicit Pruning(int64_t mib)
    {
        nPruneTarget = mib == 1 ? std::numeric_limits<uint64_t>::max() : uint64_t(mib) * MIB;
        fPruneMode = true;
    }
    ~Pruning()
    {
        fPruneMode = m_mode;
        nPruneTarget = m_target;
    }
};

//! The facts Construct reads on a pruned node, the default size limit they give, and the index's pruned flag.
void CheckPruned(int64_t mib, uint64_t target_bytes, uint64_t default_bytes)
{
    const Pruning pruning(mib);
    Host host({Set(Option::INDEX, "1")});
    const NodeFacts facts = ReadNodeFacts(*host.node.args);
    BOOST_CHECK(facts.prune_mode);
    BOOST_CHECK_EQUAL(facts.prune_target_bytes, target_bytes);
    BOOST_CHECK_EQUAL(DefaultMaxSizeBytes(facts), default_bytes);
    BOOST_CHECK(Construct(host.node));
    BOOST_REQUIRE(GetRecord());
    BOOST_CHECK(GetRecord()->getStatus().pruned);
}

} // namespace

BOOST_FIXTURE_TEST_SUITE(opreturn_node_tests, TestChain100Setup)

BOOST_AUTO_TEST_CASE(options_registered)
{
    // The options, in the help's first group "Options:", with help texts that are true in every program: each states
    // the default of the program that prints it. Their second names work; -help lists them only at the end of the
    // first name's text, also with -help-debug.
    for (const bool gui_host : {false, true}) {
        const GuiHost program(gui_host);
        ArgsManager args;
        AddArgs(args);
        args.AddArg("-help-debug", "", ArgsManager::ALLOW_ANY, OptionsCategory::DEBUG_TEST);
        std::string error;
        const char* debug[]{"ferrited", "-help-debug"};
        BOOST_REQUIRE(args.ParseParameters(2, debug, error));
        const std::string help = args.GetHelpMessage();
        BOOST_REQUIRE(help.compare(0, 10, "Options:\n\n") == 0);
        // The group ends where the next one begins: at an empty line followed by a line that is not indented.
        size_t end = 0;
        while ((end = help.find("\n\n", end + 1)) != std::string::npos && end + 2 < help.size() && help[end + 2] == ' ') {}
        const std::string group = help.substr(0, end);
        for (const std::string& name : {std::string(OptionName(Option::INDEX)), std::string(OptionName(Option::MAX_SIZE)) + "=<n>",
                                        std::string(OptionName(Option::REINDEX)), std::string(OptionName(Option::MEMPOOL))}) {
            BOOST_CHECK_MESSAGE(group.find("\n  " + name + "\n") != std::string::npos, name);
        }
        // The texts, with the help's line breaks and indents made single spaces.
        std::string text;
        for (const char c : help) {
            if (c != ' ' && c != '\n') {
                text += c;
            } else if (!text.empty() && text.back() != ' ') {
                text += ' ';
            }
        }
        for (const Option option : {Option::INDEX, Option::MAX_SIZE, Option::REINDEX, Option::MEMPOOL}) {
            const std::string alias{OptionAlias(option)};
            BOOST_CHECK_MESSAGE(help.find("\n  " + alias) == std::string::npos, alias);
            size_t count{0};
            for (size_t at = text.find(alias); at != std::string::npos; at = text.find(alias, at + 1)) ++count;
            BOOST_CHECK_MESSAGE(count == 1 && text.find(". " + alias + " is another name for it ") != std::string::npos, alias);
        }
        // Nor the two options of the functional tests.
        BOOST_CHECK(text.find("-opreturntest") == std::string::npos);
        BOOST_CHECK(text.find(std::string("Keep ") + RECORD_NOUN + ": every OP_RETURN output of the chain, for the FEXT tab of ferrite-qt-fext and the rpc calls that read it.") != std::string::npos);
        BOOST_CHECK(text.find(std::string("Keep ") + RECORD_NOUN + " under <n> MiB") != std::string::npos);
        BOOST_CHECK(text.find(std::string("Delete ") + RECORD_NOUN + " at start") != std::string::npos);
        const std::string index_default = gui_host ? "(default: 1; 0 with -disablewallet)" : "(default: 0)";
        BOOST_CHECK_MESSAGE(text.find(std::string(OptionName(Option::MAX_SIZE)) + " " + index_default + ". " + OptionAlias(Option::INDEX) +
                                      " is another name for it " + OptionName(Option::MAX_SIZE) + "=<n>") != std::string::npos,
                            index_default);
        BOOST_CHECK(text.find("from 100 to 4194304") != std::string::npos);
        // The help of the list of unconfirmed outputs is true in the program that prints it: in the GUI host the tab
        // keeps the list also while the index is off, but not without a wallet; elsewhere it is kept only with the
        // index.
        const std::string mempool_text = std::string("Keep the unconfirmed OP_RETURN outputs of this node's mempool in memory, for the FEXT tab of "
                                                     "ferrite-qt-fext and the rpc call getmempoolopreturns, which returns them") +
                                         (gui_host ? std::string(", also while ") + RECORD_NOUN + " is off; with -disablewallet only while it is kept (default: 1). " :
                                                     std::string(". It has an effect only while ") + RECORD_NOUN + " is kept (default: 1). ") +
                                         OptionAlias(Option::MEMPOOL) + " is another name for it ";
        BOOST_CHECK_MESSAGE(text.find(mempool_text) != std::string::npos, mempool_text);
        // The rpc calls that read the index are named by what their names share, not one by one, so that the text
        // stays true as calls are added; only the text of the list of unconfirmed outputs names a call, the one that
        // returns the list. No other text names an rpc call.
        for (const char* word : {"getopreturn", "listopreturns"}) BOOST_CHECK(text.find(word) == std::string::npos);
        size_t mempool_call_count{0};
        for (size_t at = text.find("getmempoolopreturns"); at != std::string::npos; at = text.find("getmempoolopreturns", at + 1)) ++mempool_call_count;
        BOOST_CHECK_EQUAL(mempool_call_count, 1U);
        size_t rpc_count{0};
        for (size_t at = text.find("rpc"); at != std::string::npos; at = text.find("rpc", at + 1)) ++rpc_count;
        BOOST_CHECK_EQUAL(rpc_count, 2U);
    }

    // Every name of every option is accepted.
    for (const Option option : {Option::INDEX, Option::MAX_SIZE, Option::REINDEX, Option::MEMPOOL}) {
        for (const char* name : {OptionName(option), OptionAlias(option)}) {
            ArgsManager a;
            AddArgs(a);
            const std::string arg = std::string(name) + (option == Option::MAX_SIZE ? "=100" : "=1");
            const char* argv[]{"ferrited", arg.c_str()};
            std::string error;
            BOOST_CHECK_MESSAGE(a.ParseParameters(2, argv, error), arg + ": " + error);
        }
    }
}

BOOST_AUTO_TEST_CASE(off_by_default)
{
    // In a program that is not the GUI host, the index is off unless its option is set; while it is off Construct
    // returns true and makes nothing at all: no client after the wallet's, no index, no directory and no log line,
    // also when it is switched off explicitly under either name, and when init then drives the clients.
    for (const std::vector<std::string>& command_line : std::vector<std::vector<std::string>>{
             {}, {Set(Option::INDEX, "0")}, {SetAlias(Option::INDEX, "0")}, {"-noopreturnindex"}, {"-nofextindex"}}) {
        const LogLines lines;
        Host host(command_line);
        BOOST_CHECK(Construct(host.node));
        BOOST_REQUIRE_EQUAL(host.node.chain_clients.size(), 1U);
        BOOST_CHECK(host.node.chain_clients.front().get() == host.other);
        BOOST_CHECK(!GetRecord());
        for (const auto& client : host.node.chain_clients) {
            BOOST_CHECK(client->verify());
            BOOST_CHECK(client->load());
            client->start(*m_node.scheduler);
        }
        BOOST_CHECK(!fs::exists(GetDataDir() / "indexes"));
        BOOST_CHECK(lines.Containing(LOG_PREFIX).empty());
        BOOST_CHECK(lines.Containing("OP_RETURN").empty());
    }
}

BOOST_AUTO_TEST_CASE(on_makes_one_client)
{
    // With the option set, under either name, Construct appends one client, after the wallet's, and its index is the
    // one GetRecord returns; driven as init drives it, the index follows the chain.
    for (const std::string& arg : {Set(Option::INDEX, "1"), SetAlias(Option::INDEX, "1"), std::string("-opreturnindex")}) {
        Host host({arg});
        BOOST_CHECK(Construct(host.node));
        interfaces::ChainClient& client = host.Client();
        const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
        BOOST_REQUIRE(record);
        BOOST_CHECK_EQUAL(record->getStatus().explicit_options, EXPLICIT_RECORD);
        BOOST_CHECK(client.verify());
        BOOST_CHECK(client.load());
        BOOST_CHECK(WaitUntil([&] { return Kept(record); }));
    }
    BOOST_CHECK(!GetRecord());
}

BOOST_AUTO_TEST_CASE(bad_maxsize_stops_start)
{
    // A value that may not be set stops start-up at verify(), in every program and whether or not the index is on,
    // with one error that names the option as it was given; flush() and stop() still work, as Shutdown calls them.
    // In a program that is not the GUI host such a client holds no index; the GUI host's index is never loaded.
    struct Case {
        std::vector<std::string> command_line;
        std::string error;
    };
    const auto range = [](const char* name) { return strprintf("%s must be 0 (no limit) or from 100 to 4194304 MiB", name); };
    const std::string conflict = strprintf("%s is another name for %s, and the two are set to different values: remove %s",
                                           OptionAlias(Option::INDEX), OptionName(Option::INDEX), OptionAlias(Option::INDEX));
    for (const bool gui_host : {false, true}) {
        const GuiHost program(gui_host);
        for (const Case& c : std::vector<Case>{
                 {{Set(Option::MAX_SIZE, "50")}, range(OptionName(Option::MAX_SIZE))},
                 {{SetAlias(Option::MAX_SIZE, "4194305")}, range(OptionAlias(Option::MAX_SIZE))},
                 {{Set(Option::INDEX, "0"), Set(Option::MAX_SIZE, "1")}, range(OptionName(Option::MAX_SIZE))},
                 {{Set(Option::INDEX, "1"), Set(Option::MAX_SIZE, "99")}, range(OptionName(Option::MAX_SIZE))},
                 {{Set(Option::MAX_SIZE, "-100")}, range(OptionName(Option::MAX_SIZE))},
                 {{Set(Option::MAX_SIZE, "1 GiB")}, range(OptionName(Option::MAX_SIZE))},
                 {{Set(Option::INDEX, "1"), SetAlias(Option::INDEX, "0")}, conflict},
             }) {
            Host host(c.command_line);
            BOOST_CHECK(Construct(host.node));
            interfaces::ChainClient& client = host.Client();
            BOOST_CHECK_EQUAL(bool(GetRecord()), gui_host);
            // The GUI host's extension cannot work out the options either, so it hands none over.
            if (gui_host) BOOST_CHECK(!host.HandOver({}));
            const LogLines lines;
            const MessageBoxes boxes;
            BOOST_CHECK(!client.verify());
            // The message box shows the message as it is, and the log line is "Error: " and the message.
            BOOST_REQUIRE_EQUAL(boxes.texts.size(), 1U);
            BOOST_CHECK_EQUAL(boxes.texts[0], c.error);
            const std::vector<std::string> logged = lines.Containing(c.error);
            BOOST_REQUIRE_EQUAL(logged.size(), 1U);
            const std::string tail = "] Error: " + c.error + "\n";
            BOOST_CHECK(logged[0].size() >= tail.size() && logged[0].compare(logged[0].size() - tail.size(), tail.size(), tail) == 0);
            if (gui_host) BOOST_CHECK(GetRecord()->getStatus().state == State::OFF);
            BOOST_CHECK(!fs::exists(IndexDir()));
        }
        // The bounds and good values pass verify(), the same value under both names too.
        for (const std::vector<std::string>& good : std::vector<std::vector<std::string>>{
                 {Set(Option::MAX_SIZE, "100"), SetAlias(Option::MAX_SIZE, "+100")}, {Set(Option::MAX_SIZE, "0")},
                 {Set(Option::MAX_SIZE, "4194304")}, {Set(Option::INDEX, "1"), SetAlias(Option::INDEX, "1")}}) {
            Host host(good);
            BOOST_CHECK(Construct(host.node));
            for (const auto& client : host.node.chain_clients) BOOST_CHECK(client->verify());
        }
    }
}

BOOST_AUTO_TEST_CASE(ignored_options_logged)
{
    // An option set to no effect because the index is off is logged once in a whole start, by its first name,
    // whichever name was set: in a program that is not the GUI host, and in the GUI host without a wallet, whether
    // its extension hands the options over or verify() works them out.
    const auto ignored = [](Option option) { return strprintf("%s off, so %s is ignored", LOG_PREFIX, OptionName(option)); };
    for (const std::string& arg : {Set(Option::REINDEX, "1"), SetAlias(Option::REINDEX, "1")}) {
        const LogLines lines;
        Host host({arg});
        BOOST_CHECK(Construct(host.node));
        for (const auto& client : host.node.chain_clients) {
            BOOST_CHECK(client->verify());
            BOOST_CHECK(client->load());
        }
        BOOST_CHECK_EQUAL(lines.Containing(ignored(Option::REINDEX)).size(), 1U);
        BOOST_CHECK_EQUAL(lines.Containing(LOG_PREFIX).size(), 1U);
    }
    {
        const LogLines lines;
        Host host({Set(Option::MAX_SIZE, "2048"), Set(Option::REINDEX, "0")});
        BOOST_CHECK(Construct(host.node));
        BOOST_CHECK_EQUAL(lines.Containing(ignored(Option::MAX_SIZE)).size(), 1U);
        BOOST_CHECK_EQUAL(lines.Containing(ignored(Option::REINDEX)).size(), 1U);
        BOOST_CHECK_EQUAL(lines.Containing(LOG_PREFIX).size(), 2U);
    }
    const GuiHost gui_host;
    for (const bool hand_over : {false, true}) {
        const LogLines lines;
        Host host({SetAlias(Option::REINDEX, "1")}, /*disable_wallet=*/true);
        BOOST_CHECK(Construct(host.node));
        BOOST_CHECK(lines.Containing(LOG_PREFIX).empty());
        if (hand_over) BOOST_CHECK(host.HandOver({}));
        BOOST_CHECK(host.Start(*m_node.scheduler));
        BOOST_CHECK_EQUAL(lines.Containing(ignored(Option::REINDEX)).size(), 1U);
    }
}

BOOST_AUTO_TEST_CASE(gui_host_always_constructs)
{
    // The GUI host gets the chain client also while the index is off, so that the tab can switch it on; the index is
    // on by default, also when only the second name of a switch is set.
    const GuiHost gui_host;
    {
        Host host({Set(Option::INDEX, "0")});
        BOOST_CHECK(Construct(host.node));
        interfaces::ChainClient& client = host.Client();
        const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
        BOOST_REQUIRE(record);
        BOOST_CHECK(host.HandOver({}));
        BOOST_CHECK(client.verify());
        BOOST_CHECK(client.load());
        client.start(*m_node.scheduler);
        BOOST_CHECK(record->getStatus().state == State::OFF);
        BOOST_CHECK_EQUAL(record->getStatus().explicit_options, EXPLICIT_RECORD);
        // Switched on by the tab.
        record->setRecordEnabled(true);
        BOOST_CHECK(WaitUntil([&] { return Kept(record); }));
    }
    {
        Host host;
        BOOST_CHECK(Construct(host.node));
        BOOST_CHECK(host.HandOver({}));
        BOOST_CHECK(host.Start(*m_node.scheduler));
        BOOST_CHECK(WaitUntil([&] { return Kept(GetRecord()); }));
    }
    {
        Host host({SetAlias(Option::INDEX, "0")});
        BOOST_CHECK(Construct(host.node));
        BOOST_CHECK(host.HandOver({}));
        BOOST_CHECK(host.Start(*m_node.scheduler));
        BOOST_CHECK(GetRecord()->getStatus().state == State::OFF);
        BOOST_CHECK_EQUAL(GetRecord()->getStatus().explicit_options, EXPLICIT_RECORD);
    }
    BOOST_CHECK(!GetRecord());
}

BOOST_AUTO_TEST_CASE(stored_choices_before_verify)
{
    // The GUI host's extension hands over the options it worked out with the tab's stored choices after Construct
    // and before verify(); the index starts with them, and verify() works out nothing more. A second hand-over
    // replaces the first; one made after load() has begun, or after stop(), changes nothing.
    const GuiHost gui_host;
    // Options that no hand-over in this test gives: the index on, and every option set explicitly.
    Options marked;
    marked.record = true;
    marked.explicit_options = EXPLICIT_RECORD | EXPLICIT_MAXSIZE | EXPLICIT_REINDEX;
    {
        StoredChoices off;
        off.record = false;
        const LogLines lines;
        Host host({SetAlias(Option::REINDEX, "1")});
        BOOST_CHECK(Construct(host.node));
        const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
        BOOST_REQUIRE(record);
        BOOST_CHECK(host.HandOver(off));
        BOOST_CHECK(host.Start(*m_node.scheduler));
        BOOST_CHECK(record->getStatus().state == State::OFF);
        BOOST_CHECK_EQUAL(record->getStatus().explicit_options, EXPLICIT_REINDEX);
        BOOST_CHECK(!fs::exists(IndexDir()));
        // verify() worked nothing out again: the option set to no effect is logged once, by the hand-over.
        BOOST_CHECK_EQUAL(lines.Containing(LOG_PREFIX).size(), 1U);
        // After load() a hand-over changes nothing.
        record->setStartOptions(marked);
        BOOST_CHECK_EQUAL(record->getStatus().explicit_options, EXPLICIT_REINDEX);
        std::this_thread::sleep_for(std::chrono::milliseconds{200});
        BOOST_CHECK(record->getStatus().state == State::OFF);
        BOOST_CHECK(!fs::exists(IndexDir()));
    }
    {
        // The last hand-over before verify() counts: off, then on.
        StoredChoices off;
        off.record = false;
        Host host;
        BOOST_CHECK(Construct(host.node));
        BOOST_CHECK(host.HandOver(off));
        BOOST_CHECK(host.HandOver({}));
        BOOST_CHECK(host.Start(*m_node.scheduler));
        BOOST_CHECK(WaitUntil([&] { return Kept(GetRecord()); }));
    }
    {
        // The options set explicitly come with the hand-over: the status reports them before load(). An option set
        // explicitly wins over the stored choice.
        StoredChoices on;
        on.record = true;
        Host host({Set(Option::INDEX, "0")});
        BOOST_CHECK(Construct(host.node));
        BOOST_CHECK_EQUAL(GetRecord()->getStatus().explicit_options, 0);
        BOOST_CHECK(host.HandOver(on));
        BOOST_CHECK_EQUAL(GetRecord()->getStatus().explicit_options, EXPLICIT_RECORD);
        BOOST_CHECK(host.Start(*m_node.scheduler));
        BOOST_CHECK(GetRecord()->getStatus().state == State::OFF);
    }
    {
        // A hand-over after stop() changes nothing.
        Host host;
        BOOST_CHECK(Construct(host.node));
        host.Client().stop();
        GetRecord()->setStartOptions(marked);
        BOOST_CHECK_EQUAL(GetRecord()->getStatus().explicit_options, 0);
    }
}

BOOST_AUTO_TEST_CASE(verify_without_stored_choices)
{
    // When the GUI host's extension hands over nothing (its hook failed), verify() works the options out from the
    // arguments alone, with the GUI host's default: on with a wallet, off without one, and as the option says.
    const GuiHost gui_host;
    struct Case {
        std::vector<std::string> command_line;
        bool disable_wallet;
        bool kept;
    };
    for (const Case& c : std::vector<Case>{
             {{}, false, true},
             {{}, true, false},
             {{Set(Option::INDEX, "0")}, false, false},
             {{SetAlias(Option::INDEX, "1")}, true, true},
         }) {
        Host host(c.command_line, c.disable_wallet);
        BOOST_CHECK(Construct(host.node));
        const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
        BOOST_REQUIRE(record);
        BOOST_CHECK(host.Start(*m_node.scheduler));
        if (c.kept) {
            BOOST_CHECK(WaitUntil([&] { return Kept(record); }));
        } else {
            BOOST_CHECK(record->getStatus().state == State::OFF);
        }
        BOOST_CHECK_EQUAL(record->getStatus().explicit_options, c.command_line.empty() ? 0 : EXPLICIT_RECORD);
    }
}

BOOST_AUTO_TEST_CASE(failure_sets_warning)
{
    // In a program that is not the GUI host, an index that fails sets the node's warning, which RPC clients read in
    // the "warnings" fields and ferrite-qt shows on its Overview page and in its debug window; the node tells its GUI
    // once. An index that runs, and then stops with the node, sets none.
    {
        const Warnings warnings;
        Host host({Set(Option::INDEX, "1")});
        BOOST_CHECK(Construct(host.node));
        BOOST_CHECK(host.Start(*m_node.scheduler));
        BOOST_CHECK(WaitUntil([&] { return Kept(GetRecord()); }));
        BOOST_CHECK(!warnings.Failed());
        host.Client().flush();
        host.Client().stop();
        BOOST_CHECK(GetRecord()->getStatus().state == State::STOPPED);
        BOOST_CHECK(!warnings.Failed());
        BOOST_CHECK_EQUAL(warnings.Changes(), 0);
    }
    const Warnings warnings;
    BlockIndexDir();
    Host host({Set(Option::INDEX, "1")});
    BOOST_CHECK(Construct(host.node));
    const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
    BOOST_REQUIRE(record);
    BOOST_CHECK(host.Start(*m_node.scheduler));
    BOOST_CHECK(record->getStatus().state == State::FAILED);
    BOOST_CHECK(warnings.Failed());
    BOOST_CHECK_EQUAL(warnings.Changes(), 1);
    // Later changes of the failed index's state do not tell the GUI again, and the warning stays.
    host.Client().flush();
    host.Client().stop();
    BOOST_CHECK(warnings.Failed());
    BOOST_CHECK_EQUAL(warnings.Changes(), 1);
    fs::remove(IndexDir());
}

BOOST_AUTO_TEST_CASE(gui_host_sets_no_warning)
{
    // The GUI host shows a failed index in its tab, so its index sets no node warning.
    const GuiHost gui_host;
    const Warnings warnings;
    BlockIndexDir();
    for (const bool hand_over : {false, true}) {
        Host host({Set(Option::INDEX, "1")});
        BOOST_CHECK(Construct(host.node));
        const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
        BOOST_REQUIRE(record);
        if (hand_over) BOOST_CHECK(host.HandOver({}));
        BOOST_CHECK(host.Start(*m_node.scheduler));
        BOOST_CHECK(record->getStatus().state == State::FAILED);
        BOOST_CHECK(!warnings.Failed());
        BOOST_CHECK_EQUAL(warnings.Changes(), 0);
    }
    fs::remove(IndexDir());
}

BOOST_AUTO_TEST_CASE(init_order)
{
    // Driven as init drives it (verify, load, start, then flush and stop), the index follows the chain in its own
    // directory, indexes/opreturn, and stops.
    Host host({Set(Option::INDEX, "1")});
    BOOST_CHECK(Construct(host.node));
    BOOST_CHECK(!fs::exists(IndexDir()));
    interfaces::ChainClient& client = host.Client();
    const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
    BOOST_REQUIRE(record);
    BOOST_CHECK(client.verify());
    BOOST_CHECK(client.load());
    BOOST_CHECK(fs::is_directory(IndexDir()));
    client.start(*m_node.scheduler);
    BOOST_CHECK(record->getStatus().node_known);
    const CBlock block = CreateAndProcessBlock({}, OpReturn("init order"));
    const int height = WITH_LOCK(cs_main, return ::ChainActive().Height());
    SyncWithValidationInterfaceQueue();
    BOOST_CHECK(WaitUntil([&] { return record->getVisibility()->live_tip == height; }));
    RowView row;
    BOOST_CHECK(record->readRow({height, 0}, row, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(row.tx.txid == block.vtx[0]->GetHash());
    client.flush();
    client.stop();
    BOOST_CHECK(record->getStatus().state == State::STOPPED);
    BOOST_CHECK(record->readRow({height, 0}, row, nullptr) == ReadResult::NOT_FOUND);
    // Nothing of the index lies elsewhere in the data directory.
    for (const char* other : {"fext", "record"}) BOOST_CHECK(!fs::exists(GetDataDir() / "indexes" / other));
}

BOOST_AUTO_TEST_CASE(disablewallet)
{
    // Without a wallet the GUI host still gets the client, but the index is off unless its option is set, under
    // either name; a stored choice is not read.
    const GuiHost gui_host;
    for (const bool stored_on : {false, true}) {
        Host host({}, /*disable_wallet=*/true);
        StoredChoices stored;
        stored.record = stored_on;
        BOOST_CHECK(Construct(host.node));
        BOOST_CHECK(host.HandOver(stored));
        BOOST_CHECK(host.Start(*m_node.scheduler));
        BOOST_REQUIRE(GetRecord());
        BOOST_CHECK(GetRecord()->getStatus().state == State::OFF);
    }
    for (const std::string& arg : {Set(Option::INDEX, "1"), SetAlias(Option::INDEX, "1")}) {
        Host host({arg}, /*disable_wallet=*/true);
        BOOST_CHECK(Construct(host.node));
        BOOST_CHECK(host.HandOver({}));
        BOOST_CHECK(host.Start(*m_node.scheduler));
        BOOST_CHECK(WaitUntil([&] { return Kept(GetRecord()); }));
    }
}

BOOST_AUTO_TEST_CASE(construct_needs_arguments)
{
    // Without the node's arguments Construct makes nothing, stops start-up with an error and never throws.
    for (const bool gui_host : {false, true}) {
        const GuiHost program(gui_host);
        Host host;
        host.node.args = nullptr;
        const MessageBoxes boxes;
        BOOST_CHECK(!Construct(host.node));
        BOOST_CHECK_EQUAL(host.node.chain_clients.size(), 1U);
        BOOST_CHECK(!GetRecord());
        BOOST_REQUIRE_EQUAL(boxes.texts.size(), 1U);
        BOOST_CHECK_EQUAL(boxes.texts[0], "The OP_RETURN index could not be made.");
    }
}

BOOST_AUTO_TEST_CASE(release_under_cs_main)
{
    // Letting go of the client neither stops the index nor waits for its worker, here on a thread that holds
    // cs_main: stopping waits for the worker, which may be waiting for cs_main, so only Shutdown stops the index,
    // outside cs_main. The registry holds the index only weakly: once nothing else holds it, it is gone.
    const GuiHost gui_host;
    std::weak_ptr<interfaces::OpReturnRecord> weak;
    {
        // A reader holds the index too.
        Host host({Set(Option::INDEX, "1")});
        BOOST_CHECK(Construct(host.node));
        BOOST_CHECK(host.Start(*m_node.scheduler));
        std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
        BOOST_REQUIRE(record);
        BOOST_CHECK(WaitUntil([&] { return Kept(record); }));
        weak = record;
        {
            LOCK(cs_main);
            const auto begun = Clock::now();
            host.node.chain_clients.clear();
            BOOST_CHECK(Clock::now() - begun < std::chrono::milliseconds{500});
            BOOST_CHECK(Kept(record));
        }
        // This test holds it now; let go, its worker ends it.
        record.reset();
    }
    BOOST_CHECK(WaitUntil([&] { return weak.expired(); }));
    BOOST_CHECK(!GetRecord());
    for (const bool on : {true, false}) {
        // The client is the only owner: of an index that runs, its worker then ends it; of one that is off, which no
        // worker holds, it goes at once.
        Host host({Set(Option::INDEX, on ? "1" : "0")});
        BOOST_CHECK(Construct(host.node));
        BOOST_CHECK(host.Start(*m_node.scheduler));
        weak = GetRecord();
        BOOST_CHECK(WaitUntil([&] {
            const std::shared_ptr<interfaces::OpReturnRecord> record = weak.lock();
            return record && (on ? Kept(record) : record->getStatus().state == State::OFF);
        }));
        {
            LOCK(cs_main);
            const auto begun = Clock::now();
            host.node.chain_clients.clear();
            BOOST_CHECK(Clock::now() - begun < std::chrono::milliseconds{500});
            if (!on) BOOST_CHECK(weak.expired());
        }
        BOOST_CHECK(WaitUntil([&] { return weak.expired(); }));
    }
}

BOOST_AUTO_TEST_CASE(switch_before_load)
{
    // The tab holds the index from the hook on, before init has loaded it: a switch or a rebuild asked then does
    // nothing, and load() starts the index as its options say; from then on the switches work.
    const GuiHost gui_host;
    {
        Host host({Set(Option::INDEX, "0")});
        BOOST_CHECK(Construct(host.node));
        const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
        BOOST_REQUIRE(record);
        BOOST_CHECK(host.HandOver({}));
        record->setRecordEnabled(true);
        record->requestRebuild();
        // Nothing has started: no worker opens the index's files.
        std::this_thread::sleep_for(std::chrono::milliseconds{500});
        BOOST_CHECK(record->getStatus().state == State::OFF);
        BOOST_CHECK(!fs::exists(IndexDir()));
        BOOST_CHECK(host.Start(*m_node.scheduler));
        BOOST_CHECK(record->getStatus().state == State::OFF);
        record->setRecordEnabled(true);
        BOOST_CHECK(WaitUntil([&] { return Kept(record); }, std::chrono::milliseconds{5000}));
    }
    {
        Host host({Set(Option::INDEX, "1")});
        BOOST_CHECK(Construct(host.node));
        const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
        BOOST_REQUIRE(record);
        BOOST_CHECK(host.HandOver({}));
        record->requestRebuild();
        record->setRecordEnabled(false);
        BOOST_CHECK(host.Start(*m_node.scheduler));
        BOOST_CHECK(WaitUntil([&] { return Kept(record); }, std::chrono::milliseconds{5000}));
        CreateAndProcessBlock({}, OpReturn("switch before load"));
        const int height = WITH_LOCK(cs_main, return ::ChainActive().Height());
        SyncWithValidationInterfaceQueue();
        BOOST_CHECK(WaitUntil([&] { return record->getVisibility()->live_tip == height; }, std::chrono::milliseconds{5000}));
        BOOST_CHECK(record->getStatus().state != State::FAILED);
    }
}

BOOST_AUTO_TEST_CASE(flush_reaches_the_record)
{
    // The client's flush() reaches the index, which then reads no more undo data: the coins that a transaction of a
    // later block spends stay to be looked up, while blocks are still written.
    Host host({Set(Option::INDEX, "1")});
    BOOST_CHECK(Construct(host.node));
    interfaces::ChainClient& client = host.Client();
    const std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
    BOOST_REQUIRE(record);
    BOOST_CHECK(host.Start(*m_node.scheduler));
    const CScript coinbase_script = CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG;
    // A transaction spending a mature coinbase, with an OP_RETURN output.
    const auto message = [&](size_t coin, const std::string& text) {
        const CTransactionRef& spent = m_coinbase_txns[coin];
        CMutableTransaction tx;
        tx.vin.emplace_back(COutPoint(spent->GetHash(), 0));
        tx.vout.emplace_back(0, OpReturn(text));
        tx.vout.emplace_back(spent->vout[0].nValue - 10000, coinbase_script);
        const uint256 hash = SignatureHash(spent->vout[0].scriptPubKey, tx, 0, SIGHASH_ALL, spent->vout[0].nValue, SigVersion::BASE);
        std::vector<unsigned char> signature;
        BOOST_REQUIRE(coinbaseKey.Sign(hash, signature));
        signature.push_back(uint8_t(SIGHASH_ALL));
        tx.vin[0].scriptSig = CScript() << signature;
        return tx;
    };
    const auto mine = [&](const CMutableTransaction& tx) {
        CreateAndProcessBlock({tx}, coinbase_script);
        const int height = WITH_LOCK(cs_main, return ::ChainActive().Height());
        SyncWithValidationInterfaceQueue();
        BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->live_tip == height; }));
        return height;
    };
    const auto paid_by = [&](int height) {
        RowView row;
        BOOST_REQUIRE(record->readRow({height, 0}, row, nullptr) == ReadResult::FOUND);
        return row.tx.paid_by_kind;
    };
    // Before the flush the worker looks the coin up.
    const int before = mine(message(0, "before the flush"));
    BOOST_CHECK(WaitUntil([&] { return paid_by(before) == PaidByKind::SCRIPT; }));
    client.flush();
    const int after = mine(message(1, "after the flush"));
    std::this_thread::sleep_for(std::chrono::milliseconds{1500});
    BOOST_CHECK(paid_by(after) == PaidByKind::PENDING);
}

BOOST_AUTO_TEST_CASE(partial_start)
{
    // Shutdown flushes and stops every client also when start-up ended early: before load(), or between load() and
    // start(); and stop() may come twice. The index then ends stopped, with no worker left and nothing opened
    // before load().
    std::weak_ptr<interfaces::OpReturnRecord> weak;
    {
        Host host({Set(Option::INDEX, "1")});
        BOOST_CHECK(Construct(host.node));
        weak = GetRecord();
        host.Client().flush();
        host.Client().stop();
        BOOST_CHECK(weak.lock()->getStatus().state == State::STOPPED);
        BOOST_CHECK(!fs::exists(IndexDir()));
    }
    BOOST_CHECK(weak.expired());
    {
        Host host({Set(Option::INDEX, "1")});
        BOOST_CHECK(Construct(host.node));
        weak = GetRecord();
        BOOST_CHECK(host.Client().verify());
        BOOST_CHECK(host.Client().load());
        BOOST_CHECK(WaitUntil([&] { return Kept(weak.lock()); }));
        host.Client().flush();
        host.Client().stop();
        BOOST_CHECK(weak.lock()->getStatus().state == State::STOPPED);
    }
    BOOST_CHECK(weak.expired());
    const GuiHost gui_host;
    for (const bool on : {true, false}) {
        Host host({Set(Option::INDEX, on ? "1" : "0")});
        BOOST_CHECK(Construct(host.node));
        weak = GetRecord();
        BOOST_CHECK(host.Start(*m_node.scheduler));
        host.Client().stop();
        host.Client().stop();
        BOOST_CHECK(weak.lock()->getStatus().state == State::STOPPED);
        // The Host flushes and stops once more, as Shutdown would.
    }
    BOOST_CHECK(weak.expired());
}

BOOST_AUTO_TEST_CASE(reader_outlives_client)
{
    // A reader that holds the index across flush(), stop() and the end of its client can still call every method:
    // the index is stopped, reads find nothing, switches do nothing, and it goes when the reader lets go of it.
    Host host({Set(Option::INDEX, "1")});
    BOOST_CHECK(Construct(host.node));
    std::shared_ptr<interfaces::OpReturnRecord> record = GetRecord();
    BOOST_REQUIRE(record);
    BOOST_CHECK(host.Start(*m_node.scheduler));
    const CBlock block = CreateAndProcessBlock({}, OpReturn("read after stop"));
    const int height = WITH_LOCK(cs_main, return ::ChainActive().Height());
    SyncWithValidationInterfaceQueue();
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->live_tip == height; }));
    RowView row;
    BOOST_REQUIRE(record->readRow({height, 0}, row, nullptr) == ReadResult::FOUND);
    host.Client().flush();
    host.Client().stop();
    host.node.chain_clients.clear();

    BOOST_CHECK(record->getStatus().state == State::STOPPED);
    const VisibilityRef v = record->getVisibility();
    BOOST_REQUIRE(v && v->coverage);
    BOOST_CHECK(v->coverage->empty());
    record->getRemovals();
    RowRequest request;
    const RowBatch batch = record->readRows(request);
    BOOST_CHECK(batch.rows.empty() && batch.end && !batch.failed);
    BOOST_CHECK(record->readRow({height, 0}, row, nullptr) == ReadResult::NOT_FOUND);
    std::vector<unsigned char> bytes;
    BOOST_CHECK(record->readScript({height, 0}, 0, 100, bytes, nullptr) == ReadResult::NOT_FOUND);
    TxView tx;
    BOOST_CHECK(record->readTransaction({height, 0}, 100, 100, tx, nullptr) == ReadResult::NOT_FOUND);
    BlockView block_view;
    BOOST_CHECK(record->readBlock(height, block_view, nullptr) == ReadResult::NOT_FOUND);
    TxKey key;
    BOOST_CHECK(record->findTransaction(block.vtx[0]->GetHash(), key, nullptr) == ReadResult::NOT_FOUND);
    int32_t found;
    BOOST_CHECK(record->findHeightForTime(0, found, nullptr) == ReadResult::NOT_FOUND);
    BOOST_CHECK(!record->waitForTip(100));
    record->setStartOptions(Options{});
    record->setRecordEnabled(true);
    record->requestRebuild();
    BOOST_CHECK(record->getStatus().state == State::STOPPED);
    std::unique_ptr<interfaces::Handler> handler = record->handleChanged([](const RecordChange&) {});
    BOOST_CHECK(handler);
    handler.reset();
    BOOST_CHECK(record->readRows(request).rows.empty());
    const std::weak_ptr<interfaces::OpReturnRecord> weak = record;
    record.reset();
    BOOST_CHECK(weak.expired());
}

BOOST_AUTO_TEST_CASE(facts_of_the_node)
{
    // The facts Construct reads on a node that does not prune: no default size limit, and -disablewallet.
    Host host({Set(Option::INDEX, "1")});
    NodeFacts facts = ReadNodeFacts(*host.node.args);
    BOOST_CHECK(!facts.prune_mode && facts.prune_target_bytes == 0 && !facts.disable_wallet);
    BOOST_CHECK_EQUAL(DefaultMaxSizeBytes(facts), 0U);
    Host without_wallet({}, /*disable_wallet=*/true);
    facts = ReadNodeFacts(*without_wallet.node.args);
    BOOST_CHECK(facts.disable_wallet);
    BOOST_CHECK(Construct(host.node));
    BOOST_REQUIRE(GetRecord());
    BOOST_CHECK(!GetRecord()->getStatus().pruned);
}

BOOST_AUTO_TEST_CASE(facts_of_a_pruned_node)
{
    // -prune=550: the default size limit is 1 GiB; -prune=1 (pruning by hand): 1 GiB; -prune=2048: the target.
    CheckPruned(550, 550 * MIB, 1024 * MIB);
    CheckPruned(1, std::numeric_limits<uint64_t>::max(), 1024 * MIB);
    CheckPruned(2048, 2048 * MIB, 2048 * MIB);
    BOOST_CHECK(!fPruneMode);
}

BOOST_AUTO_TEST_SUITE_END()
