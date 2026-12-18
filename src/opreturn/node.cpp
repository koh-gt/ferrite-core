// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <opreturn/node.h>

#include <chainparams.h>
#include <interfaces/chain.h>
#include <interfaces/handler.h>
#include <node/context.h>
#include <node/ui_interface.h>
#include <opreturn/log.h>
#include <opreturn/names.h>
#include <opreturn/record.h>
#include <opreturn/registry.h>
#include <rpc/opreturn.h>
#include <rpc/server.h>
#include <tinyformat.h>
#include <util/memory.h>
#include <util/strencodings.h>
#include <util/system.h>
#include <util/translation.h>
#include <validation.h>
#include <warnings.h>

#include <algorithm>
#include <atomic>
#include <exception>
#include <memory>
#include <string>
#include <utility>

namespace opreturn {
namespace {

std::atomic<bool> g_gui_host{false};

// Two options for the functional tests of the index, read on regtest only and shown in no help: the free space, in
// MiB, that the index takes the disk to have, and the lowest height its backfill reads (it waits there, as during
// the node's initial download). They let a test pause the index for lack of disk space, and stop the backfill in the
// middle, without filling a disk or racing the backfill. Every chain accepts them; on any but regtest they do
// nothing.
constexpr const char* TEST_FREE_SPACE_OPTION{"-opreturntestfreespace"};
constexpr const char* TEST_BACKFILL_LOW_OPTION{"-opreturntestbackfilllow"};

//! What the two test options ask for, as the index's test hooks; nothing outside regtest.
RecordTestHooks TestHooks(const ArgsManager& args)
{
    RecordTestHooks hooks;
    if (!Params().MineBlocksOnDemand()) return hooks;
    if (args.IsArgSet(TEST_FREE_SPACE_OPTION)) {
        const uint64_t free = uint64_t(std::max<int64_t>(args.GetArg(TEST_FREE_SPACE_OPTION, 0), 0)) << 20;
        hooks.free_space = [free] { return free; };
    }
    if (args.IsArgSet(TEST_BACKFILL_LOW_OPTION)) {
        const int64_t low = args.GetArg(TEST_BACKFILL_LOW_OPTION, 0);
        hooks.backfill_gate = [low](int32_t height) { return height >= low; };
    }
    return hooks;
}

//! The index's noun at the start of a sentence.
std::string CapitalizedNoun()
{
    std::string noun{RECORD_NOUN};
    if (!noun.empty()) noun[0] = ToUpper(noun[0]);
    return noun;
}

std::string HelpText(Option option)
{
    switch (option) {
    case Option::INDEX:
        // The help is made after SetGuiHost, so it states the default of the program that prints it.
        // The rpc calls are named by what they do, not listed, so that the text stays true as calls are added.
        return strprintf("Keep %s: every OP_RETURN output of the chain, for the FEXT tab of ferrite-qt-fext and the rpc "
                         "calls that read it. It works on pruned nodes and keeps outputs after their blocks are "
                         "deleted, up to %s (default: %s)",
                         RECORD_NOUN, OptionName(Option::MAX_SIZE), g_gui_host ? "1; 0 with -disablewallet" : "0");
    case Option::MAX_SIZE:
        return strprintf("Keep %s under <n> MiB by removing its oldest outputs: 0 for no limit, or from %d to %d "
                         "(default: on a pruned node the larger of the prune target and %u, and %u with manual "
                         "pruning; otherwise 0)",
                         RECORD_NOUN, MIN_MAX_SIZE_MIB, MAX_MAX_SIZE_MIB, PRUNED_MAX_SIZE_MIB, PRUNED_MAX_SIZE_MIB);
    case Option::REINDEX:
        return strprintf("Delete %s at start and build it again from the blocks on disk. On a pruned node the outputs "
                         "of deleted blocks are lost (default: 0)",
                         RECORD_NOUN);
    case Option::MEMPOOL:
        // Each program prints what is true in it: the GUI host's tab keeps the list also while the index is off
        // (it then shows unconfirmed messages only), but not without a wallet, where it shows no tab; in the other
        // programs only the index's readers read the list. The one rpc call that returns the list is named, so that
        // the operator of a service that follows it learns which option feeds it.
        return strprintf("Keep the unconfirmed OP_RETURN outputs of this node's mempool in memory, for the FEXT tab of "
                         "ferrite-qt-fext and the rpc call getmempoolopreturns, which returns them%s (default: 1)",
                         g_gui_host ? strprintf(", also while %s is off; with -disablewallet only while it is kept", RECORD_NOUN) :
                                      strprintf(". It has an effect only while %s is kept", RECORD_NOUN));
    }
    return "";
}

/**
 * Sets the node's warning once the index has failed: a node program shows the index nowhere else, so an operator who
 * does not read the log would not learn that the index stopped. The node shows it in the "warnings" field of
 * getnetworkinfo, getblockchaininfo and getmininginfo, and ferrite-qt on its Overview page and in its debug window.
 * The node keeps one such warning (SetMiscWarning): this one replaces an earlier one, a later one (the clock check,
 * unknown new rules) replaces it, and a fork warning hides it in the RPC fields; it is not set again.
 * Called by the index on the thread that changed its state, never under the index's lock; it waits for nothing.
 */
void WarnWhenFailed(interfaces::OpReturnRecord& record, std::atomic<bool>& warned)
{
    if (record.getStatus().state != State::FAILED || warned.exchange(true)) return;
    SetMiscWarning(Untranslated(strprintf("%s has failed and is no longer updated. See getopreturninfo.", CapitalizedNoun())));
    uiInterface.NotifyAlertChanged();
}

/**
 * The index's chain client: init calls it as it calls the wallet's, and it passes each call to the index. A client
 * made for an option value that may not be set holds no index and only reports the error at verify().
 */
class RecordClient final : public interfaces::ChainClient
{
public:
    //! A client whose verify() stops start-up with `error`.
    explicit RecordClient(std::string error) : m_error(std::move(error)) {}

    //! The client of `record`. In a program that is not the GUI host it sets the node's warning when the index fails.
    RecordClient(std::shared_ptr<Record> record, NodeContext& node, const ArgsManager& args, bool gui_host)
        : m_record(std::move(record)), m_node(&node), m_args(&args), m_gui_host(gui_host)
    {
        if (m_gui_host) return;
        // The index calls this on its own threads. A call can be running while init lets go of the client (letting
        // go does not stop the index), so the function holds nothing of the client: the index it is given is the one
        // that calls it, and the flag is shared. Once the client is gone, a later failure sets no warning.
        interfaces::OpReturnRecord* const index = m_record.get();
        std::shared_ptr<std::atomic<bool>> warned = std::make_shared<std::atomic<bool>>(false);
        m_failure_handler = m_record->handleChanged([index, warned](const RecordChange&) { WarnWhenFailed(*index, *warned); });
    }

    //! The index's rpc calls exist exactly while the node keeps the index: init calls this before the rpc server
    //! starts, for every chain client, and a client without an index (one that only reports an error) adds none.
    void registerRpcs() override
    {
        if (m_record) RegisterOpReturnRPCCommands(tableRPC);
    }
    bool verify() override
    {
        if (!m_error.empty()) return InitError(Untranslated(m_error));
        // The GUI's extension resolves the options of the GUI host with the tab's stored choices and hands them over
        // after the node's base initialization. When it did not (its hook failed), they are resolved here, from the
        // arguments alone, so that the program always starts with a decision.
        if (m_gui_host && !m_record->HasStartOptions()) {
            Options options;
            std::string error;
            if (!ResolveOptions(*m_args, StoredChoices{}, ReadNodeFacts(*m_args), /*gui_host=*/true, options, error)) {
                return InitError(Untranslated(error));
            }
            m_record->setStartOptions(options);
        }
        return true;
    }
    bool load() override
    {
        // An index that fails stops alone, never the node.
        if (m_record) m_record->load();
        return true;
    }
    void start(CScheduler&) override
    {
        // The node's mempool exists from AppInitMain on, after load() and before start(): the list of unconfirmed
        // outputs reads it from here.
        if (m_record) m_record->start(m_node->mempool.get());
    }
    void flush() override
    {
        if (m_record) m_record->flush();
    }
    void stop() override
    {
        if (m_record) m_record->stop();
    }
    void setMockTime(int64_t) override {}

private:
    const std::shared_ptr<Record> m_record;
    //! The node's context, which lives as long as init's node; null in a client without an index.
    NodeContext* const m_node{nullptr};
    //! The node's arguments, which live as long as the process; null in a client without an index.
    const ArgsManager* const m_args{nullptr};
    const bool m_gui_host{false};
    const std::string m_error;
    //! Declared after m_record, so that it is let go of first.
    std::unique_ptr<interfaces::Handler> m_failure_handler;
};

//! Makes the index and its chain client as Construct describes. It throws only when the system fails it (no memory,
//! a data directory that cannot be read); Construct catches that.
void MakeClient(NodeContext& node, const ArgsManager& args)
{
    const bool gui_host = g_gui_host;
    Options options;
    if (!gui_host) {
        std::string error;
        if (!ResolveOptions(args, StoredChoices{}, ReadNodeFacts(args), /*gui_host=*/false, options, error)) {
            node.chain_clients.push_back(MakeUnique<RecordClient>(std::move(error)));
            return;
        }
        if (!options.record) return;
    }
    // In the GUI host `options` are placeholders until setStartOptions replaces them, before load() reads them.
    auto record = std::make_shared<Record>(GetDataDir() / "indexes" / INDEX_DIR_NAME, options, TestHooks(args));
    node.chain_clients.push_back(MakeUnique<RecordClient>(record, node, args, gui_host));
    SetRecord(record);
}

} // namespace

void AddArgs(ArgsManager& args)
{
    for (const Option option : {Option::INDEX, Option::MAX_SIZE, Option::REINDEX, Option::MEMPOOL}) {
        const std::string name{OptionName(option)};
        // Each text names the second spelling, which -help does not list, so that an operator who finds it in an older
        // ferrite.conf can look it up.
        const std::string help{HelpText(option) + strprintf(". %s is another name for it", OptionAlias(option))};
        args.AddArg(option == Option::MAX_SIZE ? name + "=<n>" : name, help, ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
        args.AddArg(OptionAlias(option), "", ArgsManager::ALLOW_ANY, OptionsCategory::HIDDEN);
    }
    for (const char* name : {TEST_FREE_SPACE_OPTION, TEST_BACKFILL_LOW_OPTION}) {
        args.AddArg(std::string{name} + "=<n>", "", ArgsManager::ALLOW_INT, OptionsCategory::HIDDEN);
    }
}

void SetGuiHost(bool gui_host)
{
    g_gui_host = gui_host;
}

NodeFacts ReadNodeFacts(const ArgsManager& args)
{
    NodeFacts facts;
    // The wallet's default: a wallet unless -disablewallet is set.
    facts.disable_wallet = args.GetBoolArg("-disablewallet", false);
    // As AppInitParameterInteraction has set them from -prune.
    facts.prune_mode = fPruneMode;
    facts.prune_target_bytes = nPruneTarget;
    return facts;
}

bool Construct(NodeContext& node)
{
    try {
        if (node.args) {
            MakeClient(node, *node.args);
            return true;
        }
    } catch (const std::exception& e) {
        // The text is the system's (no memory, a data directory that cannot be read), never data of the chain or of a
        // caller, so it is logged as it is: the one line of the index that carries a free text.
        LogNotMade(e.what());
    } catch (...) {
        // Nothing else is thrown here; start-up stops below all the same, rather than go on without the decision.
    }
    return InitError(Untranslated(strprintf("%s could not be made.", CapitalizedNoun())));
}

} // namespace opreturn
