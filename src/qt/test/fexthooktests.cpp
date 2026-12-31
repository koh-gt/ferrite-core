// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/test/fexthooktests.h>

#include <fext/log.h>

#include <chainparamsbase.h>
#include <consensus/consensus.h>
#include <interfaces/chain.h>
#include <interfaces/node.h>
#include <interfaces/opreturn.h>
#include <interfaces/wallet.h>
#include <key.h>
#include <key_io.h>
#include <mw/models/wallet/Coin.h>
#include <mweb/mweb_wallet.h>
#include <logging.h>
#include <node/context.h>
#include <node/transaction.h>
#include <opreturn/names.h>
#include <opreturn/node.h>
#include <opreturn/options.h>
#include <opreturn/registry.h>
#include <opreturn/script.h>
#include <policy/policy.h>
#include <qt/askpassphrasedialog.h>
#include <qt/bitcoin.h>
#include <qt/bitcoinamountfield.h>
#include <qt/bitcoinunits.h>
#include <qt/bitcoingui.h>
#include <qt/clientmodel.h>
#include <qt/coincontroldialog.h>
#include <qt/fext/fextbanner.h>
#include <qt/fext/fextbannerarea.h>
#include <qt/fext/fextcoindialog.h>
#include <qt/fext/fextcomposer.h>
#include <qt/fext/fextfeedialog.h>
#include <qt/fext/fextextension.h>
#include <qt/fext/fexthistorydialog.h>
#include <qt/fext/fextloader.h>
#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fextpage.h>
#include <qt/fext/fextsendnote.h>
#include <qt/fext/fextsettings.h>
#include <qt/fext/fexttableview.h>
#include <qt/fext/fextunits.h>
#include <qt/fext/fextunread.h>
#include <qt/fext/fextwalletpublisher.h>
#include <qt/fext/safeconnect.h>
#include <qt/guiconstants.h>
#include <qt/guiextension.h>
#include <qt/modaloverlay.h>
#include <qt/networkstyle.h>
#include <qt/optionsmodel.h>
#include <qt/overviewpage.h>
#include <qt/platformstyle.h>
#include <qt/qvalidatedlineedit.h>
#include <qt/rpcconsole.h>
#include <qt/sendcoinsdialog.h>
#include <qt/sendcoinsentry.h>
#include <qt/transactiontablemodel.h>
#include <qt/utilitydialog.h>
#include <qt/walletframe.h>
#include <qt/walletmodel.h>
#include <qt/walletmodeltransaction.h>
#include <scheduler.h>
#include <script/sign.h>
#include <script/signingprovider.h>
#include <script/standard.h>
#include <test/util/opreturn.h>
#include <util/string.h>
#include <test/util/setup_common.h>
#include <util/moneystr.h>
#include <util/system.h>
#include <util/translation.h>
#include <validation.h>
#include <validationinterface.h>
#include <wallet/coincontrol.h>
#include <wallet/wallet.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <QAbstractButton>
#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollBar>
#include <QStackedWidget>
#include <QScopedPointer>
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>
#include <QTextEdit>
#include <QThread>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QVBoxLayout>
#include <QVariant>
#include <QWidgetAction>

namespace {
using Hook = FextExtension::Hook;

//! The plain main window, as Describe() gives it: the wallet frame in the middle, the four tab actions in their
//! exclusive group and on the toolbar.
const QString PLAIN_WINDOW{"central widget: WalletFrame; exclusive group: &Overview, &Send, &Receive, &Transactions; "
                           "toolbar: &Overview, &Send, &Receive, &Transactions"};

//! The main window of ferrite-qt-fext, as Describe() gives it: the FEXT container in the middle, the FEXT tab action
//! fifth in the exclusive group and on the toolbar, right of Transactions.
const QString FEXT_WINDOW{"central widget: QWidget; exclusive group: &Overview, &Send, &Receive, &Transactions, FEXT; "
                          "toolbar: &Overview, &Send, &Receive, &Transactions, FEXT"};

//! The items of the plain Send page's top-level layout, as LayoutItems() gives them.
const QStringList PLAIN_SEND_PAGE{"frameCoinControl", "frameMWEBFeatures", "scrollArea", "frameFee", "horizontalLayout"};

//! The items of the Send page of ferrite-qt-fext: the field for a public note comes before the fee.
const QStringList FEXT_SEND_PAGE{"frameCoinControl", "frameMWEBFeatures", "scrollArea", "fextSendNote", "frameFee", "horizontalLayout"};

//! Makes a GUI extension the program's for as long as it lives, and then none again.
class ExtensionScope
{
public:
    explicit ExtensionScope(GuiExtension* extension) { g_gui_extension = extension; }
    ~ExtensionScope() { g_gui_extension = nullptr; }
};

//! What a hook of ThrowingExtension throws: not a std::exception, so that only a guard that catches everything
//! stops it.
struct HookTestFailure {
};

//! The extension of ferrite-qt-fext, with one hook armed to throw once from inside its guard.
class ThrowingExtension : public FextExtension
{
public:
    void arm(Hook hook)
    {
        m_armed = true;
        m_hook = hook;
    }
    //! Whether the armed hook has not been called yet.
    bool armed() const { return m_armed; }
    int thrown() const { return m_thrown; }

protected:
    void enterHook(Hook hook) override
    {
        if (m_armed && hook == m_hook) {
            m_armed = false;
            ++m_thrown;
            throw HookTestFailure{};
        }
    }

private:
    bool m_armed{false};
    Hook m_hook{Hook::ATTACH_NODE};
    int m_thrown{0};
};

//! The extension of ferrite-qt-fext, with an attachNode that writes to stdout where GuiMain calls it, the stored
//! choice for the index that it reads there, and whether init has made the index and its chain client by then, and
//! then ends the program at once, so that the node is never started.
class AttachNodeReporter : public FextExtension
{
public:
    void attachNode(NodeContext& node) override
    {
        const bool gui_thread{QThread::currentThread() == QCoreApplication::instance()->thread()};
        // The base initialization ends by making the node's interfaces for its chain clients; starting the node
        // makes its scheduler, mempool, connection manager and chainstate manager.
        const bool base_initialized{node.args == &gArgs && node.chain && node.wallet_client};
        const bool not_started{!node.scheduler && !node.mempool && !node.connman && !node.chainman};
        const opreturn::StoredChoices stored{ReadStoredChoices(QSettings{})};
        // Two chain clients: the wallet's first, then the index's.
        const bool index_made{opreturn::GetRecord() && node.chain_clients.size() == 2 &&
                              node.chain_clients.front().get() == node.wallet_client};
        std::printf("attachNode: %s, %s, %s\nthe stored choice for the record: %s\nthe index: %s\n", gui_thread ? "on the GUI thread" : "NOT on the GUI thread",
            base_initialized ? "after the base initialization" : "NOT after the base initialization",
            not_started ? "before the node starts" : "NOT before the node starts",
            !stored.record ? "none" : *stored.record ? "on" : "off",
            index_made ? "made by init, with its client after the wallet's" : "NOT made by init");
        std::fflush(stdout);
        std::_Exit(EXIT_SUCCESS);
    }
};

//! Runs a function when it goes, however the scope is left (a failed check returns from the case at once): what a
//! case lent the window it made (a wallet, a client model, the record) is taken back before the fixture goes, since
//! the window stays until the last case.
class AtExit
{
public:
    explicit AtExit(std::function<void()> function) : m_function(std::move(function)) {}
    ~AtExit() { m_function(); }

private:
    std::function<void()> m_function;
};

//! Sets -disablewallet while it lives and unsets it after, however the scope is left.
class WalletDisabled
{
public:
    WalletDisabled() { gArgs.ForceSetArg("-disablewallet", "1"); }
    ~WalletDisabled() { gArgs.ForceSetArg("-disablewallet", "0"); }
};

//! Keeps the lines written to the log while it lives.
class LogCapture
{
public:
    LogCapture() : m_callback{LogInstance().PushBackCallback([this](const std::string& line) { add(line); })} {}
    ~LogCapture() { LogInstance().DeleteCallback(m_callback); }
    //! How many of the lines contain text.
    int count(const std::string& text)
    {
        std::lock_guard<std::mutex> lock{m_mutex};
        return std::count_if(m_lines.begin(), m_lines.end(), [&text](const std::string& line) { return line.find(text) != std::string::npos; });
    }

private:
    void add(const std::string& line)
    {
        std::lock_guard<std::mutex> lock{m_mutex};
        m_lines.push_back(line);
    }
    std::mutex m_mutex;
    std::vector<std::string> m_lines;
    std::list<std::function<void(const std::string&)>>::iterator m_callback;
};

//! While it lives, answers every message box that shows: a send confirmation with Yes, or with Cancel when cancel is
//! true, any other with its default button. The texts of the boxes are kept in the order they showed. A wallet that asks
//! for its passphrase gets this one; an empty one cancels.
class BoxAnswerer
{
public:
    explicit BoxAnswerer(bool cancel = false, const QString& passphrase = {})
    {
        QObject::connect(&m_timer, &QTimer::timeout, [this, cancel, passphrase] {
            for (QWidget* widget : QApplication::topLevelWidgets()) {
                if (AskPassphraseDialog* const ask{qobject_cast<AskPassphraseDialog*>(widget)}) {
                    if (!ask->isVisible()) continue;
                    ++asked;
                    if (passphrase.isEmpty()) {
                        ask->reject();
                    } else {
                        ask->findChild<QLineEdit*>("passEdit1")->setText(passphrase);
                        ask->accept();
                    }
                    return;
                }
                QMessageBox* box = qobject_cast<QMessageBox*>(widget);
                if (!box || !box->isVisible()) continue;
                texts << box->text();
                QAbstractButton* button{nullptr};
                if (qobject_cast<SendConfirmationDialog*>(box)) {
                    if (at_confirmation) at_confirmation();
                    informative = box->informativeText();
                    detailed = box->detailedText();
                    if (!shot.isEmpty()) fexttest::Shot(*box, shot);
                    button = box->button(cancel ? QMessageBox::Cancel : QMessageBox::Yes);
                    button->setEnabled(true);
                } else {
                    button = box->defaultButton() ? box->defaultButton() : box->escapeButton();
                    if (!button) button = box->buttons().at(0);
                }
                button->click();
            }
        });
        m_timer.start(10);
    }
    std::function<void()> at_confirmation;
    QStringList texts;
    //! The two other texts of the last send confirmation.
    QString informative;
    QString detailed;
    int asked{0}; //!< How often a wallet asked for its passphrase.
    QString shot; //!< The name of a picture of the send confirmation.

private:
    QTimer m_timer;
};

//! The tests that make windows do not run on macOS with the "minimal" platform, as in the other GUI tests.
bool SkipOnMacMinimal()
{
#ifdef Q_OS_MAC
    if (QApplication::platformName() == "minimal") {
        QWARN("Skipping FextHookTests on mac build with 'minimal' platform set due to Qt bugs (QTBUG-49686).");
        return true;
    }
#endif
    return false;
}

//! A new wallet database in a file of the test's data directory.
std::unique_ptr<WalletDatabase> FileDatabase(const std::string& name)
{
    DatabaseOptions options;
    options.require_create = true;
    DatabaseStatus status;
    bilingual_str error;
    std::unique_ptr<WalletDatabase> database{MakeDatabase(GetDataDir() / name, options, status, error)};
    assert(database);
    return database;
}

//! A legacy wallet that holds the key the test chain's coinbases pay and watches the given scripts, scanned up to the
//! tip. Its database is in memory, or, as encrypting a wallet needs, a file of the test's data directory.
std::shared_ptr<CWallet> MakeWallet(TestChain100Setup& test, const std::string& name, const std::vector<CScript>& watched = {}, bool in_file = false)
{
    const int tip_height{::ChainActive().Height()};
    const uint256 tip_hash{::ChainActive().Tip()->GetBlockHash()};
    auto wallet = std::make_shared<CWallet>(test.m_node.chain.get(), name, in_file ? FileDatabase(name) : CreateMockWalletDatabase());
    bool first_run;
    wallet->LoadWallet(first_run);
    {
        auto spk_man = wallet->GetOrCreateLegacyScriptPubKeyMan();
        LOCK2(wallet->cs_wallet, spk_man->cs_KeyStore);
        wallet->SetAddressBook(GetDestinationForKey(test.coinbaseKey.GetPubKey(), wallet->m_default_address_type, spk_man->GetScanSecret()), "", "receive");
        spk_man->AddKeyPubKey(test.coinbaseKey, test.coinbaseKey.GetPubKey());
        for (const CScript& script : watched) {
            const bool added{spk_man->AddWatchOnly(script, 1 /* creation time: unknown */)};
            assert(added);
        }
        wallet->SetLastBlockProcessed(tip_height, tip_hash);
    }
    WalletRescanReserver reserver(*wallet);
    reserver.reserve();
    const CWallet::ScanResult result = wallet->ScanForWalletTransactions(Params().GetConsensus().hashGenesisBlock, 0 /* block height */, {} /* max height */, reserver, true /* fUpdate */);
    assert(result.status == CWallet::ScanResult::SUCCESS);
    wallet->SetBroadcastTransactions(true);
    return wallet;
}

//! A regtest chain of COINBASE_MATURITY + 5 blocks, all paying the coinbase key, so that a wallet with that key can
//! spend the coinbases of the first five blocks; wallets of that key with the given names, a ClientModel, and a
//! WalletModel for each wallet.
struct WalletFixture {
    TestChain100Setup test;
    OptionsModel options_model;
    std::unique_ptr<ClientModel> client_model;
    std::vector<std::shared_ptr<CWallet>> wallets;
    std::vector<std::unique_ptr<WalletModel>> wallet_models;

    WalletFixture(FextHookTests& tests, const std::vector<std::string>& names, bool in_files = false)
    {
        for (int i = 0; i < 5; ++i) {
            test.CreateAndProcessBlock({}, GetScriptForRawPubKey(test.coinbaseKey.GetPubKey()));
        }
        interfaces::Node& node{tests.node()};
        node.setContext(&test.m_node);
        client_model = std::make_unique<ClientModel>(node, &options_model);
        for (const std::string& name : names) {
            wallets.push_back(MakeWallet(test, name, {}, in_files));
            AddWallet(wallets.back());
            wallet_models.push_back(std::make_unique<WalletModel>(interfaces::MakeWallet(wallets.back()), *client_model, tests.platformStyle()));
            RemoveWallet(wallets.back(), nullopt);
        }
    }
};

//! A main window's title on regtest: program, then the current wallet's name if it has one, then the network.
QString Title(const QString& program, const QString& wallet = {})
{
    return program + (wallet.isEmpty() ? QString{} : " - " + wallet) + " - [regtest]";
}

//! What makes a main window ferrite-qt's: its central widget, the actions of its action groups and those on its
//! toolbars (not counting the widgets there), as text. The groups inside a menu, such as the orders of the FEXT page's
//! table, are left out.
QString Describe(const BitcoinGUI& window)
{
    QStringList parts{QString{"central widget: "} + (window.centralWidget() ? window.centralWidget()->metaObject()->className() : "none")};
    for (const QActionGroup* group : window.findChildren<QActionGroup*>()) {
        if (qobject_cast<const QMenu*>(group->parent())) continue;
        QStringList actions;
        for (const QAction* action : group->actions()) actions << action->text();
        parts << QString{group->isExclusive() ? "exclusive group: " : "group: "} + actions.join(", ");
    }
    for (const QToolBar* toolbar : window.findChildren<QToolBar*>()) {
        QStringList actions;
        for (const QAction* action : toolbar->actions()) {
            if (!qobject_cast<const QWidgetAction*>(action)) actions << action->text();
        }
        parts << "toolbar: " + actions.join(", ");
    }
    return parts.join("; ");
}

//! A main window's title and its make-up (Describe) as made, with the first wallet, after switching to the second,
//! after closing the second and after closing the first.
QStringList WindowStates(FextHookTests& tests, WalletFixture& fixture)
{
    BitcoinGUI& window{tests.makeWindow()};
    QStringList states{window.windowTitle() + " | " + Describe(window)};
    // The ClientModel the window would get when the node has started, as far as the wallet frame needs it.
    WalletFrame* frame{window.findChild<WalletFrame*>()};
    frame->setClientModel(fixture.client_model.get());
    window.addWallet(fixture.wallet_models[0].get());
    states << window.windowTitle() + " | " + Describe(window);
    window.addWallet(fixture.wallet_models[1].get());
    window.setCurrentWallet(fixture.wallet_models[1].get());
    states << window.windowTitle() + " | " + Describe(window);
    window.removeWallet(fixture.wallet_models[1].get());
    states << window.windowTitle() + " | " + Describe(window);
    window.removeWallet(fixture.wallet_models[0].get());
    states << window.windowTitle() + " | " + Describe(window);
    // The window outlives the fixture.
    frame->setClientModel(nullptr);
    return states;
}

//! The command-line help's text, as its dialog shows it.
QString HelpText()
{
    HelpMessageDialog help(nullptr, false);
    return help.findChild<QTextEdit*>("helpMessage")->toPlainText();
}

//! The About box's text.
QString AboutText()
{
    HelpMessageDialog about(nullptr, true);
    return about.findChild<QLabel*>("aboutMessage")->text();
}

//! The object names of the items of the Send page's top-level layout.
QStringList LayoutItems(const SendCoinsDialog& page)
{
    QStringList items;
    for (int i = 0; i < page.layout()->count(); ++i) {
        QLayoutItem* item = page.layout()->itemAt(i);
        items << (item->widget() ? item->widget()->objectName() : item->layout() ? item->layout()->objectName() : QString{"spacer"});
    }
    return items;
}

//! The Send page's entries.
std::vector<SendCoinsEntry*> Entries(const SendCoinsDialog& page)
{
    std::vector<SendCoinsEntry*> entries;
    const QVBoxLayout* layout = page.findChild<QVBoxLayout*>("entries");
    for (int i = 0; i < layout->count(); ++i) {
        if (SendCoinsEntry* entry = qobject_cast<SendCoinsEntry*>(layout->itemAt(i)->widget())) entries.push_back(entry);
    }
    return entries;
}

//! Types a payment into the Send page's first entry.
void FillPayment(SendCoinsDialog& page, const CTxDestination& address, CAmount amount)
{
    SendCoinsEntry* entry = Entries(page).at(0);
    entry->findChild<QValidatedLineEdit*>("payTo")->setText(QString::fromStdString(EncodeDestination(address)));
    entry->findChild<BitcoinAmountField*>("payAmount")->setValue(amount);
}

//! Sets a custom change address in the Send page's coin control section.
void SetChangeAddress(SendCoinsDialog& page, const CTxDestination& address)
{
    page.findChild<QValidatedLineEdit*>("lineEditCoinControlChange")->setText(QString::fromStdString(EncodeDestination(address)));
    page.findChild<QCheckBox*>("checkBoxCoinControlChange")->setChecked(true);
}

//! Sets the Send page's fee section to the recommended fee for a confirmation within target blocks, whatever
//! earlier runs left in the settings.
void UseRecommendedFee(SendCoinsDialog& page, unsigned int target)
{
    page.findChild<QRadioButton*>("radioSmartFee")->setChecked(true);
    QComboBox* targets{page.findChild<QComboBox*>("confTargetSelector")};
    const int index{targets->findText(QString{"(%1 blocks)"}.arg(target), Qt::MatchEndsWith)};
    assert(index >= 0);
    targets->setCurrentIndex(index);
}

//! Opens the Send page's coin control dialog, ticks the coin outpoint there (the first coin if outpoint is null) and
//! closes the dialog with OK. Returns the coin ticked, null if none was.
COutPoint SelectCoin(SendCoinsDialog& page, const COutPoint& outpoint)
{
    COutPoint ticked;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, [&outpoint, &ticked] {
        for (QWidget* widget : QApplication::topLevelWidgets()) {
            CoinControlDialog* dialog = qobject_cast<CoinControlDialog*>(widget);
            if (!dialog || !dialog->isVisible()) continue;
            // An item of a coin holds the coin's txid and output index in the address column (CoinControlDialog's
            // TxHashRole and VOutRole of COLUMN_ADDRESS); its check box is the first column.
            for (QTreeWidgetItemIterator it(dialog->findChild<QTreeWidget*>("treeWidget")); *it && ticked.IsNull(); ++it) {
                const QString txid{(*it)->data(3, Qt::UserRole).toString()};
                if (txid.isEmpty()) continue;
                const COutPoint coin{uint256S(txid.toStdString()), (*it)->data(3, Qt::UserRole + 1).toUInt()};
                if (!outpoint.IsNull() && coin != outpoint) continue;
                (*it)->setCheckState(0, Qt::Checked);
                ticked = coin;
            }
            dialog->findChild<QDialogButtonBox*>("buttonBox")->button(QDialogButtonBox::Ok)->click();
        }
    });
    timer.start(0);
    const bool invoked{QMetaObject::invokeMethod(&page, "coinControlButtonClicked")};
    assert(invoked);
    return ticked;
}

//! Presses Send on the page and answers its boxes as a BoxAnswerer does. Returns the boxes' texts; txid is set to
//! the transaction the wallet took in, null if none.
QStringList PressSend(CWallet& wallet, SendCoinsDialog& page, bool cancel, uint256& txid)
{
    txid.SetNull();
    boost::signals2::scoped_connection connection(wallet.NotifyTransactionChanged.connect([&txid](CWallet*, const uint256& hash, ChangeType status) {
        if (status == CT_NEW) txid = hash;
    }));
    BoxAnswerer answerer{cancel};
    const bool invoked{QMetaObject::invokeMethod(&page, "on_sendButton_clicked")};
    assert(invoked);
    return answerer.texts;
}

//! A transaction's outputs as (script, value) pairs, sorted, so that the place of the change, which the wallet
//! chooses at random, does not count.
std::vector<std::pair<CScript, CAmount>> SortedOutputs(const CTransaction& tx)
{
    std::vector<std::pair<CScript, CAmount>> outputs;
    for (const CTxOut& out : tx.vout) outputs.emplace_back(out.scriptPubKey, out.nValue);
    std::sort(outputs.begin(), outputs.end());
    return outputs;
}

//! A send confirmation's text without the size of the transaction, which differs by a byte between two signings
//! when one signature comes out a byte shorter. The fee does not depend on it.
QString WithoutSize(QString text)
{
    const QString start{"</b> ("};
    const int from{text.indexOf(start)};
    const int to{text.indexOf(" kB): ", from)};
    if (from >= 0 && to > from) text.remove(from + start.size(), to - from - start.size());
    return text;
}

//! The transaction of txid in the wallet, or null.
CTransactionRef WalletTx(CWallet& wallet, const uint256& txid)
{
    LOCK(wallet.cs_wallet);
    const CWalletTx* wtx = wallet.GetWalletTx(txid);
    return wtx ? wtx->tx : nullptr;
}

//! Sets the program up as its main does while it lives: the program is the index's GUI host. It is no longer the GUI
//! host after. Made before a testing setup, so that SetupServerArgs registers the index's options with this program's
//! help texts.
class ProgramScope
{
public:
    ProgramScope() { opreturn::SetGuiHost(); }
    ~ProgramScope() { opreturn::SetGuiHost(false); }
};

//! The FEXT tab's choices for the record in the GUI settings while it lives (an invalid QVariant stores none), and
//! none after.
class StoredChoicesScope
{
public:
    StoredChoicesScope(const QVariant& record, const QVariant& max_size)
    {
        QSettings settings;
        Store(settings, "fext/record", record);
        Store(settings, "fext/maxSize", max_size);
    }
    ~StoredChoicesScope()
    {
        QSettings settings;
        settings.remove("fext/record");
        settings.remove("fext/maxSize");
    }

private:
    static void Store(QSettings& settings, const QString& key, const QVariant& value)
    {
        if (value.isValid()) {
            settings.setValue(key, value);
        } else {
            settings.remove(key);
        }
    }
};

/**
 * A node as GuiMain gives it to the extension's attachNode, with arguments of its own: the index's options, registered
 * as SetupServerArgs registers them, and this command line, in the index's GUI host (or, with gui_host false, in a
 * program that is not). As the node's base initialization does, it has made the index's chain client
 * (opreturn::Construct) before the hook. The chain clients are driven as init drives them, and are flushed, stopped
 * and let go of when it ends, as Shutdown does.
 */
class HookNode
{
    ArgsManager m_args;
    CScheduler m_scheduler;

public:
    NodeContext node;

    explicit HookNode(const std::vector<std::string>& command_line, bool gui_host = true, bool disable_wallet = false)
    {
        opreturn::SetGuiHost(gui_host);
        opreturn::AddArgs(m_args);
        std::vector<const char*> argv{"ferrite-qt-fext"};
        for (const std::string& arg : command_line) argv.push_back(arg.c_str());
        std::string error;
        const bool parsed{m_args.ParseParameters(int(argv.size()), argv.data(), error)};
        assert(parsed);
        if (disable_wallet) m_args.ForceSetArg("-disablewallet", "1");
        node.args = &m_args;
        const bool constructed{opreturn::Construct(node)};
        assert(constructed);
    }
    ~HookNode()
    {
        Stop();
        opreturn::SetGuiHost(false);
    }
    //! As init: verify() of every client, and when each verifies, load() and start() of each.
    bool Start()
    {
        for (const auto& client : node.chain_clients) {
            if (!client->verify()) return false;
        }
        for (const auto& client : node.chain_clients) {
            client->load();
            client->start(m_scheduler);
        }
        return true;
    }
    //! As Shutdown: flush() and stop() of every client, then let go of them.
    void Stop()
    {
        for (const auto& client : node.chain_clients) {
            client->flush();
            client->stop();
        }
        node.chain_clients.clear();
    }
};

//! Whether the record is kept. It reads only the blocks connected after its start, so it is BACKFILLING then.
bool Kept(const std::shared_ptr<interfaces::OpReturnRecord>& record)
{
    if (!record) return false;
    const opreturn::State state{record->getStatus().state};
    return state == opreturn::State::RUNNING || state == opreturn::State::BACKFILLING;
}

//! Waits until the condition holds, at most 20 seconds; whether it holds.
template <typename Condition>
bool WaitFor(Condition condition)
{
    for (int i = 0; i < 20000 && !condition(); ++i) QThread::msleep(1);
    return condition();
}

//! Confirms every message that the FEXT tab asks about while it lives, without the confirmation's wait, types this
//! passphrase when a wallet asks for one (an empty one cancels), and this fee rate and these coins when the tab asks for
//! them. It keeps what the confirmations said.
class MessageConfirmer
{
public:
    explicit MessageConfirmer(const QString& passphrase = {})
    {
        QObject::connect(&m_timer, &QTimer::timeout, [this, passphrase] {
            for (QWidget* const widget : QApplication::topLevelWidgets()) {
                if (!widget->isVisible()) continue;
                if (AskPassphraseDialog* const ask{qobject_cast<AskPassphraseDialog*>(widget)}) {
                    ++asked;
                    if (passphrase.isEmpty()) {
                        ask->reject();
                    } else {
                        ask->findChild<QLineEdit*>("passEdit1")->setText(passphrase);
                        ask->accept();
                    }
                    return;
                } else if (FextFeeDialog* const fees{qobject_cast<FextFeeDialog*>(widget)}) {
                    fees->ownRate()->setChecked(true);
                    fees->rateBox()->setValue(rate);
                    fexttest::Shot(*fees, "window-fee");
                    fees->okButton()->click();
                    return;
                } else if (FextCoinDialog* const coins{qobject_cast<FextCoinDialog*>(widget)}) {
                    coins->onlyTicked()->setChecked(true);
                    FextCoinModel& model{*coins->model()};
                    for (int row = 0; row < model.rowCount(); ++row) {
                        if (model.isTicked(row) != (tick.count(model.coin(row).outpoint) > 0)) model.toggle(row);
                    }
                    coins->changeBack()->setChecked(change_back);
                    fexttest::Shot(*coins, "window-coins");
                    coins->okButton()->click();
                    if (coins->isVisible()) coins->reject();
                    return;
                } else if (FextSendDialog* const dialog{qobject_cast<FextSendDialog*>(widget)}) {
                    ++confirmed;
                    coins_label = dialog->findChild<QLabel*>("coinsLabel")->text();
                    change = dialog->findChild<QLabel*>("changeLabel")->text();
                    unconfirmed = dialog->findChild<QLabel*>("unconfirmedLabel") != nullptr;
                    fee = dialog->findChild<QLabel*>("feeLabel")->text();
                    const QLabel* const payer_label{dialog->findChild<QLabel*>("payerLabel")};
                    payer = payer_label ? payer_label->text() : QString{};
                    const QLabel* const linked_label{dialog->findChild<QLabel*>("linkedLabel")};
                    linked = linked_label ? linked_label->text() : QString{};
                    fexttest::Shot(*dialog->parentWidget()->window(), "window-composer");
                    fexttest::Shot(*dialog, "window-confirmation");
                    if (at_confirmation) at_confirmation();
                    if (dialog->mayNeverConfirm()) dialog->mayNeverConfirm()->setChecked(true);
                    asked_high_fee = dialog->highFee() != nullptr;
                    if (dialog->highFee()) dialog->highFee()->setChecked(true);
                    dialog->sendButton()->setEnabled(true);
                    dialog->sendButton()->click();
                    // What at_confirmation did may have destroyed others of these widgets.
                    return;
                }
            }
        });
        m_timer.start(10);
    }
    //! Called while a confirmation shows, before it is answered.
    std::function<void()> at_confirmation;
    int asked{0};
    int confirmed{0};
    double rate{0}; //!< What the fee dialog gets, in atoms per virtual byte.
    std::set<COutPoint> tick; //!< The coins to tick in the coin dialog, and no others.
    bool change_back{false};
    bool asked_high_fee{false};
    bool unconfirmed{false};
    QString coins_label;
    QString change;
    QString fee;
    QString payer;
    QString linked;

private:
    QTimer m_timer;
};

/**
 * ferrite-qt-fext as a user has it: a main window with a wallet, on a node with a chain and a mempool, whose index
 * reads that chain and that mempool. The wallet holds the five mature coinbases of WalletFixture.
 */
struct SendingFixture {
    WalletFixture wallets;
    HookNode host{{}};
    FextExtension extension;
    const ExtensionScope scope{&extension};
    BitcoinGUI& window;
    WalletFrame* const frame;
    FextPage* const page;

    SendingFixture(FextHookTests& tests, const std::vector<std::string>& names, bool in_files = false) : wallets(tests, names, in_files), window(tests.makeWindow()), frame(window.findChild<WalletFrame*>()), page(window.findChild<FextPage*>())
    {
        for (const auto& wallet : wallets.wallets) {
            wallet->m_chain_notifications_handler = wallets.test.m_node.chain->handleNotifications(wallet);
        }
        // The index reads the node's mempool. It is lent: see the destructor.
        host.node.mempool.reset(wallets.test.m_node.mempool.get());
        extension.attachNode(host.node);
        frame->setClientModel(wallets.client_model.get());
        for (const auto& model : wallets.wallet_models) window.addWallet(model.get());
        window.setCurrentWallet(wallets.wallet_models[0].get());
        window.resize(1000, 700);
        window.show();
        window.findChild<QAction*>("fextAction")->trigger();
    }
    ~SendingFixture()
    {
        nMaxTipAge = DEFAULT_MAX_TIP_AGE;
        window.hide();
        page->shutdown();
        host.Stop();
        host.node.mempool.release();
        for (const auto& model : wallets.wallet_models) window.removeWallet(model.get());
        frame->setClientModel(nullptr);
        for (const auto& wallet : wallets.wallets) wallet->m_chain_notifications_handler.reset();
        SyncWithValidationInterfaceQueue();
    }
    //! Starts the index, on a node that has done what init does before it takes transactions: its mempool is loaded, and
    //! its chain has caught up (the test chain's blocks are years old, so its tip's age is not looked at).
    bool start()
    {
        nMaxTipAge = std::numeric_limits<int32_t>::max();
        mempool().SetIsLoaded(true);
        return host.Start() && WaitFor([] { return Kept(opreturn::GetRecord()); }) && fexttest::WaitFor([this] {
            return opreturn::GetRecord()->getMempoolSnapshot() && !page->composer()->note().contains("catching up");
        });
    }
    CWallet& wallet(int i = 0) { return *wallets.wallets[i]; }
    CTxMemPool& mempool() { return *wallets.test.m_node.mempool; }
    //! Types the text and presses Send….
    void send(const QString& text)
    {
        page->composer()->edit()->setPlainText(text);
        page->composer()->send();
    }
    //! The transactions of the mempool.
    std::vector<CTransactionRef> pool()
    {
        std::vector<CTransactionRef> txs;
        for (const TxMempoolInfo& info : mempool().infoAll()) txs.push_back(info.tx);
        return txs;
    }
    //! What is wrong with a message's transaction, or nothing: one output is OP_RETURN and one push of these bytes,
    //! without value; every other output pays the wallet; its fee is what its coins leave; and it has no MWEB part.
    std::string wrong(const CTransaction& tx, const std::string& message, CAmount fee_max = COIN / 100)
    {
        int found{0};
        CAmount out{0};
        for (size_t i = 0; i < tx.vout.size(); ++i) {
            const CTxOut& txout{tx.vout[i]};
            out += txout.nValue;
            if (txout.scriptPubKey == CScript() << OP_RETURN << std::vector<unsigned char>(message.begin(), message.end())) {
                if (txout.nValue != 0) return "the message has a value";
                ++found;
            } else if (WITH_LOCK(wallet().cs_wallet, return wallet().IsMine(tx.GetOutput(i))) != ISMINE_SPENDABLE) {
                return "an output pays somebody else";
            }
        }
        if (found != 1) return "not one output of the message";
        if (tx.HasMWEBTx()) return "an MWEB part";
        CAmount in{0};
        for (const CTxIn& txin : tx.vin) {
            const CWalletTx* const spent{WITH_LOCK(wallet().cs_wallet, return wallet().GetWalletTx(txin.prevout.hash))};
            if (!spent) return "a coin of somebody else";
            in += spent->tx->vout.at(txin.prevout.n).nValue;
        }
        if (in - out <= 0 || in - out > fee_max) return "a fee of " + FormatMoney(in - out);
        return "";
    }
    //! The texts of the list's rows whose state is this, in order.
    QStringList rows(fext::MessageState state) const
    {
        QStringList texts;
        const FextMessageModel& model{*page->messageModel()};
        for (int row = 0; row < model.rowCount(); ++row) {
            const QModelIndex index{model.index(row, FextMessageModel::MESSAGE_COLUMN)};
            const QVariant role{index.data(FextMessageModel::StateRole)};
            if (role.isValid() && role.toInt() == int(state)) texts << index.data().toString();
        }
        return texts;
    }
    //! Whether the list comes to show this message in this state.
    bool shows(const QString& message, fext::MessageState state)
    {
        return fexttest::WaitFor([&] { return rows(state).contains(message); });
    }
};

//! Gives the wallet a confirmed MWEB coin of 5 FEC, as far as its own books go.
void AddMwebCoin(CWallet& wallet)
{
    mw::Coin coin;
    coin.address_index = 1;
    coin.amount = 5 * COIN;
    coin.output_id = mw::Hash::FromHex(std::string(64, '1'));
    coin.address = StealthAddress(PublicKey::From(SecretKey::Random()), PublicKey::From(SecretKey::Random()));
    wallet.GetMWWallet()->SaveToWallet({coin});
    CWalletTx::Confirmation confirm;
    {
        LOCK(cs_main);
        const CBlockIndex& tip{*::ChainActive().Tip()};
        confirm = {CWalletTx::Status::CONFIRMED, tip.nHeight, tip.GetBlockHash(), 0};
    }
    const bool added{wallet.AddToWallet(MakeTransactionRef(), boost::make_optional<MWEB::WalletTxInfo>(coin), confirm) != nullptr};
    assert(added);
}

//! The Send page of the wallet that the fixture's window shows, with its field for a public note, and somebody to pay.
struct NotePage {
    SendingFixture& f;
    SendCoinsDialog& page;
    FextSendNote& note;
    CTxDestination payee;

    explicit NotePage(SendingFixture& fixture) : f(fixture), page(Shown(fixture)), note(*page.findChild<FextSendNote*>())
    {
        CKey key;
        key.MakeNewKey(true);
        payee = PKHash(key.GetPubKey());
    }
    static SendCoinsDialog& Shown(SendingFixture& f)
    {
        for (QAction* const action : f.window.findChildren<QAction*>()) {
            if (action->text() == "&Send" && action->isCheckable()) action->trigger();
        }
        for (SendCoinsDialog* const page : f.window.findChildren<SendCoinsDialog*>()) {
            if (page->isVisible()) return *page;
        }
        assert(false);
        std::abort();
    }
    void show() const { Shown(f); }
    void press() const
    {
        const bool invoked{QMetaObject::invokeMethod(&page, "on_sendButton_clicked")};
        assert(invoked);
    }
    //! What is wrong with a payment's transaction, or nothing: each recipient gets the amount (any, for -1), one output is
    //! the note without value, any other is the wallet's, the fee is what the coins leave, and there is no MWEB part.
    std::string wrong(const CTransaction& tx, const std::vector<std::pair<CTxDestination, CAmount>>& payees, const std::string& text, CAmount* fee = nullptr) const
    {
        CWallet& wallet{f.wallet()};
        const CScript carried{CScript() << OP_RETURN << std::vector<unsigned char>(text.begin(), text.end())};
        int notes{0};
        size_t paid{0};
        for (size_t i = 0; i < tx.vout.size(); ++i) {
            const CTxOut& out{tx.vout[i]};
            if (out.scriptPubKey == carried) {
                if (out.nValue != 0) return "the note has a value";
                ++notes;
                continue;
            }
            const auto payee = std::find_if(payees.begin(), payees.end(), [&](const std::pair<CTxDestination, CAmount>& p) { return GetScriptForDestination(p.first) == out.scriptPubKey; });
            if (payee != payees.end()) {
                if (payee->second != -1 && payee->second != out.nValue) return "an amount of " + FormatMoney(out.nValue);
                ++paid;
            } else if (WITH_LOCK(wallet.cs_wallet, return wallet.IsMine(tx.GetOutput(i))) != ISMINE_SPENDABLE) {
                return "an output pays somebody else";
            }
        }
        if (notes != 1) return "not one output of the note";
        if (paid != payees.size()) return "not one output for each recipient";
        if (tx.HasMWEBTx()) return "an MWEB part";
        CAmount in{0};
        for (const CTxIn& txin : tx.vin) {
            in += WITH_LOCK(wallet.cs_wallet, return wallet.GetWalletTx(txin.prevout.hash)->tx->vout.at(txin.prevout.n).nValue);
        }
        const CAmount left{in - tx.GetValueOut()};
        if (left <= 0 || left > COIN / 100) return "a fee of " + FormatMoney(left);
        if (fee) *fee = left;
        return "";
    }
};

//! The lines of the command-line help as the help dialog shows them, without the spaces around them. The dialog shows
//! each option's name on a line and its text on the next.
QStringList HelpLines()
{
    QStringList lines;
    for (const QString& line : HelpText().split('\n')) lines << line.trimmed();
    return lines;
}
} // namespace

FextHookTests::FextHookTests(interfaces::Node& node)
    : m_node(node),
      m_platform_style(PlatformStyle::instantiate("other")),
      m_network_style(NetworkStyle::instantiate(CBaseChainParams::REGTEST))
{
}

FextHookTests::~FextHookTests() = default;

BitcoinGUI& FextHookTests::makeWindow()
{
    m_windows.push_back(std::make_unique<BitcoinGUI>(m_node, m_platform_style.get(), m_network_style.get()));
    // So that no message of the node reaches a window a test has done with.
    m_windows.back()->unsubscribeFromCoreSignals();
    return *m_windows.back();
}

//! The tests read, write and remove GUI settings, which the test program keeps in a temporary directory of its own and
//! not with the user's settings.
void FextHookTests::initTestCase()
{
    const QSettings settings;
    QCOMPARE(settings.format(), QSettings::IniFormat);
    QVERIFY2(settings.fileName().startsWith(QDir::tempPath() + "/test_ferrite-qt-fext-settings-"), qPrintable(settings.fileName()));
}

void FextHookTests::init()
{
    // Each case starts with no Qt message recorded and every place of the log free to write its lines.
    m_recorder = std::make_unique<fexttest::QtMessageRecorder>();
    fext::ResetLogCountsForTest();
}

void FextHookTests::cleanup()
{
    const QStringList messages{m_recorder->unexpected()};
    m_recorder.reset();
    QVERIFY2(messages.isEmpty(), qPrintable("Qt complained: " + messages.join(" | ")));
}

//! A message goes from the tab's box to the chain: the transaction that the user confirmed is in the node's mempool, it
//! holds the message's exact bytes and otherwise pays only the wallet, the wallet knows it, and the list shows the
//! message as unconfirmed, then as confirmed once a block holds it. The next message can spend its change.
void FextHookTests::messageSentAndShown()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"main"});
    QVERIFY(f.start());
    const FextComposer& composer{*f.page->composer()};
    QVERIFY(composer.isVisible());
    const QString first{QString::fromUtf8("Hello from the FEXT tab, 你好 👋")};
    MessageConfirmer confirmer;
    int pool_at_confirmation{-1};
    confirmer.at_confirmation = [&] { pool_at_confirmation = int(f.pool().size()); };
    f.page->composer()->edit()->setPlainText(first);
    QVERIFY2(composer.sendButton()->isEnabled(), qPrintable(composer.note()));
    composer.sendButton()->click();
    QCOMPARE(confirmer.confirmed, 1);
    QCOMPARE(confirmer.asked, 0);
    // Nothing reached the node before the user confirmed.
    QCOMPARE(pool_at_confirmation, 0);
    QVERIFY2(composer.note().startsWith("Sent."), qPrintable(composer.note()));
    QCOMPARE(int(f.pool().size()), 1);
    const CTransactionRef tx{f.pool()[0]};
    QCOMPARE(QString::fromStdString(f.wrong(*tx, first.toStdString())), QString{});
    QCOMPARE(int(tx->vin.size()), 1);
    {
        LOCK(f.wallet().cs_wallet);
        const CWalletTx* const known{f.wallet().GetWalletTx(tx->GetHash())};
        QVERIFY(known && known->InMempool());
        CTxDestination payer;
        QVERIFY(ExtractDestination(f.wallet().GetWalletTx(tx->vin[0].prevout.hash)->tx->vout[tx->vin[0].prevout.n].scriptPubKey, payer));
        QCOMPARE(confirmer.payer, QString::fromStdString(EncodeDestination(payer)));
    }
    QVERIFY(f.shows(first, fext::MessageState::UNCONFIRMED));
    fexttest::Shot(f.window, "window-unconfirmed");
    const opreturn::MempoolSnapshotRef list{opreturn::GetRecord()->getMempoolSnapshot()};
    QVERIFY(WaitFor([] { return !opreturn::GetRecord()->getMempoolSnapshot()->entries.empty(); }));
    QVERIFY(opreturn::GetRecord()->getMempoolSnapshot()->entries[0]->own);

    // A second one before the first is confirmed, longer than older nodes take.
    const QString second{QString(200, 'x')};
    f.send(second);
    QCOMPARE(int(f.pool().size()), 2);
    for (const CTransactionRef& in_pool : f.pool()) {
        if (in_pool->GetHash() != tx->GetHash()) QCOMPARE(QString::fromStdString(f.wrong(*in_pool, second.toStdString())), QString{});
    }
    QVERIFY(f.shows(second, fext::MessageState::UNCONFIRMED));

    std::vector<CMutableTransaction> to_mine;
    for (const CTransactionRef& in_pool : f.pool()) to_mine.emplace_back(*in_pool);
    // A block's transactions come after the ones they spend.
    std::sort(to_mine.begin(), to_mine.end(), [&](const CMutableTransaction& a, const CMutableTransaction&) { return a.GetHash() == tx->GetHash(); });
    f.wallets.test.CreateAndProcessBlock(to_mine, CScript() << OP_TRUE);
    SyncWithValidationInterfaceQueue();
    QCOMPARE(int(f.pool().size()), 0);
    QVERIFY(f.shows(first, fext::MessageState::CONFIRMED));
    QVERIFY(f.shows(second, fext::MessageState::CONFIRMED));
    QVERIFY(f.rows(fext::MessageState::UNCONFIRMED).isEmpty());
    fexttest::Shot(f.window, "window-confirmed");
}

//! A coin can be locked from the RPC console while the confirmation is still on screen.
void FextHookTests::coinLockedWhileConfirming()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"lock"});
    QVERIFY(f.start());
    MessageConfirmer confirmer;
    confirmer.at_confirmation = [&] {
        LOCK(f.wallet().cs_wallet);
        for (const auto& group : f.wallet().ListCoins()) {
            for (const auto& coin : group.second) f.wallet().LockCoin(coin.GetIndex());
        }
    };
    f.send("remember this text");
    QCOMPARE(confirmer.confirmed, 1);
    QVERIFY(f.pool().empty());
    QCOMPARE(f.page->composer()->edit()->toPlainText(), QString("remember this text"));
    QVERIFY(f.page->composer()->note().contains("locked"));
}

//! A payment made from the RPC console while the confirmation is still on screen can spend the coin of the message. Here
//! it signals that it may be replaced and pays less, on a node with -mempoolreplacement=1, which would drop it for the
//! message.
void FextHookTests::coinSpentWhileConfirming()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"spent"});
    QVERIFY(f.start());
    CWallet& wallet{f.wallet()};
    // One coin is free, so the message and the payment want the same.
    {
        LOCK(wallet.cs_wallet);
        for (size_t i = 1; i < f.wallets.test.m_coinbase_txns.size(); ++i) wallet.LockCoin(COutPoint(f.wallets.test.m_coinbase_txns[i]->GetHash(), 0));
    }
    wallet.m_pay_tx_fee = CFeeRate(100000);
    struct Replacement {
        Replacement() { gArgs.ForceSetArg("-mempoolreplacement", "1"); }
        ~Replacement() { gArgs.ForceSetArg("-mempoolreplacement", "0"); }
    } const replacement;
    MessageConfirmer confirmer;
    CTransactionRef payment;
    confirmer.at_confirmation = [&] {
        CCoinControl control;
        control.m_feerate = CFeeRate(2000);
        control.m_signal_bip125_rbf = true;
        CKey stranger;
        stranger.MakeNewKey(true /* fCompressed */);
        CAmount fee{0};
        int change_position{-1};
        bilingual_str error;
        FeeCalculation calculation;
        const std::vector<CRecipient> recipients{{GetScriptForDestination(PKHash(stranger.GetPubKey())), COIN, false}};
        QVERIFY2(wallet.CreateTransaction(recipients, payment, fee, change_position, error, control, calculation, true), error.original.c_str());
        wallet.CommitTransaction(payment, {}, {});
        QCOMPARE(int(f.pool().size()), 1);
    };
    f.send("not in its place");
    QCOMPARE(confirmer.confirmed, 1);
    QVERIFY(payment);
    QCOMPARE(int(f.pool().size()), 1);
    QVERIFY(f.pool()[0]->GetHash() == payment->GetHash());
    QVERIFY2(f.page->composer()->note().contains("a coin was spent while you were reviewing the message"), qPrintable(f.page->composer()->note()));
    QCOMPARE(f.page->composer()->edit()->toPlainText(), QString("not in its place"));
}

//! The thread that tells the wallet of transactions can be waiting for the window, to show a message box. So the window
//! does not wait for it for good, and no other message is made until the wallet knows the last one and its coins.
void FextHookTests::sendingDoesNotWaitForGood()
{
    if (SkipOnMacMinimal()) return;
    std::atomic<bool> gave_up{false};
    SendingFixture f(*this, {"nowait"});
    QVERIFY(f.start());
    SyncWithValidationInterfaceQueue();
    std::promise<void> go_on;
    const std::shared_future<void> until{go_on.get_future()};
    CallFunctionInValidationInterfaceQueue([&gave_up, until] {
        if (until.wait_for(std::chrono::seconds{20}) != std::future_status::ready) gave_up = true;
    });
    MessageConfirmer confirmer;
    f.send("the first");
    QVERIFY(!gave_up);
    QVERIFY2(f.page->composer()->note().startsWith("Sent."), qPrintable(f.page->composer()->note()));
    f.send("the second");
    QVERIFY(!gave_up);
    QVERIFY2(f.page->composer()->note().contains("does not know your last message yet"), qPrintable(f.page->composer()->note()));
    QCOMPARE(f.page->composer()->edit()->toPlainText(), QString{"the second"});
    QCOMPARE(confirmer.confirmed, 1);
    QCOMPARE(int(f.pool().size()), 1);
    go_on.set_value();
    SyncWithValidationInterfaceQueue();
    f.page->composer()->send();
    QVERIFY2(f.page->composer()->note().startsWith("Sent."), qPrintable(f.page->composer()->note()));
    QCOMPARE(confirmer.confirmed, 2);
    QCOMPARE(int(f.pool().size()), 2);
    LOCK(f.wallet().cs_wallet);
    std::set<COutPoint> spent;
    for (const CTransactionRef& tx : f.pool()) {
        for (const CTxIn& in : tx->vin) QVERIFY(spent.insert(in.prevout).second);
        QVERIFY(f.wallet().GetWalletTx(tx->GetHash()));
    }
}

//! A locked wallet asks for its passphrase and is locked again before the confirmation shows; without the passphrase
//! nothing is made or sent.
void FextHookTests::lockedWalletIsUnlockedForOne()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"locked"}, /*in_files=*/true);
    QVERIFY(f.start());
    QVERIFY(f.wallets.wallet_models[0]->setWalletEncrypted(true, "a passphrase"));
    QVERIFY(f.wallet().IsLocked());
    {
        MessageConfirmer confirmer;
        f.send("not without it");
        QCOMPARE(confirmer.asked, 1);
        QCOMPARE(confirmer.confirmed, 0);
        QCOMPARE(f.page->composer()->note(), QString("Nothing was sent."));
        QCOMPARE(f.page->composer()->edit()->toPlainText(), QString("not without it"));
        QVERIFY(f.pool().empty());
    }
    MessageConfirmer confirmer{"a passphrase"};
    bool locked{false};
    confirmer.at_confirmation = [&] { locked = f.wallet().IsLocked(); };
    f.send("with it");
    QCOMPARE(confirmer.asked, 1);
    QCOMPARE(confirmer.confirmed, 1);
    QVERIFY(locked);
    QVERIFY(f.wallet().IsLocked());
    QCOMPARE(int(f.pool().size()), 1);
    QCOMPARE(QString::fromStdString(f.wrong(*f.pool()[0], "with it")), QString{});
}

//! The longest message that the tab takes is one that the node takes, and of one byte more the tab says so.
void FextHookTests::longestMessage()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"long"});
    QVERIFY(f.start());
    const FextComposer& composer{*f.page->composer()};
    MessageConfirmer confirmer;
    QString lines;
    while (lines.size() < 99750) lines += QString("line %1 of a very long message\n").arg(lines.size());
    f.send(lines.left(99750) + "!");
    QCOMPARE(confirmer.confirmed, 0);
    QVERIFY2(composer.note().contains("at most 99,750 bytes"), qPrintable(composer.note()));
    const QString longest{lines.left(99749) + "."};
    f.send(longest);
    QCOMPARE(confirmer.confirmed, 1);
    QVERIFY2(composer.note().startsWith("Sent."), qPrintable(composer.note()));
    QCOMPARE(int(f.pool().size()), 1);
    QCOMPARE(QString::fromStdString(f.wrong(*f.pool()[0], longest.toStdString())), QString{});
}

//! The smallest confirmed coin that covers the fee pays alone, and a coin the user locked never does.
void FextHookTests::coinsThatPay()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"coins"});
    QVERIFY(f.start());
    // Coins of the wallet in one block: too small for the fee, small, smaller but locked, and large, beside the
    // coinbases.
    const CScript mine{GetScriptForDestination(PKHash(f.wallets.test.coinbaseKey.GetPubKey()))};
    CMutableTransaction coins;
    coins.vin.emplace_back(COutPoint(f.wallets.test.m_coinbase_txns[0]->GetHash(), 0));
    const CAmount total{f.wallets.test.m_coinbase_txns[0]->vout[0].nValue};
    const std::vector<CAmount> values{100, 300000, 200000, total / 2};
    for (const CAmount value : values) coins.vout.emplace_back(value, mine);
    {
        FillableSigningProvider keys;
        keys.AddKey(f.wallets.test.coinbaseKey);
        std::map<COutPoint, Coin> spent;
        spent[coins.vin[0].prevout] = Coin(f.wallets.test.m_coinbase_txns[0]->vout[0], 1, true, false);
        std::map<int, std::string> errors;
        QVERIFY(::SignTransaction(coins, &keys, spent, SIGHASH_ALL, errors));
    }
    f.wallets.test.CreateAndProcessBlock({coins}, CScript() << OP_TRUE);
    SyncWithValidationInterfaceQueue();
    const uint256 txid{coins.GetHash()};
    WITH_LOCK(f.wallet().cs_wallet, f.wallet().LockCoin(COutPoint(txid, 2)));
    MessageConfirmer confirmer;
    f.send("one coin");
    QVERIFY2(f.page->composer()->note().startsWith("Sent."), qPrintable(f.page->composer()->note()));
    QCOMPARE(int(f.pool().size()), 1);
    const CTransactionRef tx{f.pool()[0]};
    QCOMPARE(QString::fromStdString(f.wrong(*tx, "one coin")), QString{});
    QCOMPARE(int(tx->vin.size()), 1);
    QVERIFY(tx->vin[0].prevout == COutPoint(txid, 1));
    QVERIFY(confirmer.linked.isEmpty());
}

//! Where no coin covers the fee alone, coins of several addresses pay together, and the confirmation says so.
void FextHookTests::severalAddressesPay()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"several"});
    QVERIFY(f.start());
    CMutableTransaction coins;
    coins.vin.emplace_back(COutPoint(f.wallets.test.m_coinbase_txns[0]->GetHash(), 0));
    LegacyScriptPubKeyMan& spk_man{*f.wallet().GetOrCreateLegacyScriptPubKeyMan()};
    for (int i = 0; i < 10; ++i) {
        CKey key;
        key.MakeNewKey(true /* fCompressed */);
        {
            LOCK2(f.wallet().cs_wallet, spk_man.cs_KeyStore);
            QVERIFY(spk_man.AddKeyPubKey(key, key.GetPubKey()));
        }
        coins.vout.emplace_back(40000, GetScriptForDestination(PKHash(key.GetPubKey())));
    }
    {
        FillableSigningProvider keys;
        keys.AddKey(f.wallets.test.coinbaseKey);
        std::map<COutPoint, Coin> spent;
        spent[coins.vin[0].prevout] = Coin(f.wallets.test.m_coinbase_txns[0]->vout[0], 1, true, false);
        std::map<int, std::string> errors;
        QVERIFY(::SignTransaction(coins, &keys, spent, SIGHASH_ALL, errors));
    }
    f.wallets.test.CreateAndProcessBlock({coins}, CScript() << OP_TRUE);
    SyncWithValidationInterfaceQueue();
    {
        LOCK(f.wallet().cs_wallet);
        for (const CTransactionRef& coinbase : f.wallets.test.m_coinbase_txns) f.wallet().LockCoin(COutPoint(coinbase->GetHash(), 0));
    }
    f.wallet().m_pay_tx_fee = CFeeRate(100000);
    MessageConfirmer confirmer;
    f.send(QString(500, 'x'));
    QCOMPARE(confirmer.confirmed, 1);
    QCOMPARE(int(f.pool().size()), 1);
    const CTransactionRef tx{f.pool()[0]};
    QCOMPARE(QString::fromStdString(f.wrong(*tx, std::string(500, 'x'))), QString{});
    QVERIFY(tx->vin.size() > 1);
    // Each of the coins has its own address.
    QVERIFY2(confirmer.linked.startsWith(QString("Coins of %1 addresses of this wallet pay").arg(tx->vin.size())), qPrintable(confirmer.linked));
}

//! A transaction that spends this output of the test chain's coinbase key into these outputs.
CMutableTransaction SpendCoinbase(TestChain100Setup& test, const COutPoint& coin, const CTxOut& coin_out, const std::vector<CTxOut>& outputs)
{
    CMutableTransaction tx;
    tx.vin.emplace_back(coin);
    tx.vout = outputs;
    FillableSigningProvider keys;
    keys.AddKey(test.coinbaseKey);
    std::map<COutPoint, Coin> spent;
    spent[coin] = Coin(coin_out, 1, true, false);
    std::map<int, std::string> errors;
    const bool signed_tx{::SignTransaction(tx, &keys, spent, SIGHASH_ALL, errors)};
    assert(signed_tx);
    return tx;
}

//! The coins that the user ticks pay all together and no other coin does, for one message, also where the wallet would
//! have chosen another coin or a single one.
void FextHookTests::chosenCoinsPay()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"chosen"});
    QVERIFY(f.start());
    FextComposer& composer{*f.page->composer()};
    TestChain100Setup& test{f.wallets.test};
    LegacyScriptPubKeyMan& spk_man{*f.wallet().GetOrCreateLegacyScriptPubKeyMan()};
    const auto new_key = [&](const std::function<CScript(const CPubKey&)>& script) {
        CKey key;
        key.MakeNewKey(true /* fCompressed */);
        LOCK2(f.wallet().cs_wallet, spk_man.cs_KeyStore);
        const bool added{spk_man.AddKeyPubKey(key, key.GetPubKey())};
        assert(added);
        return script(key.GetPubKey());
    };
    const CScript legacy{new_key([](const CPubKey& key) { return GetScriptForDestination(PKHash(key)); })};
    const CScript segwit{new_key([](const CPubKey& key) { return GetScriptForDestination(WitnessV0KeyHash(key)); })};
    const CAmount total{test.m_coinbase_txns[0]->vout[0].nValue};
    const CMutableTransaction coins{SpendCoinbase(test, COutPoint(test.m_coinbase_txns[0]->GetHash(), 0), test.m_coinbase_txns[0]->vout[0],
                                                  {CTxOut(100, legacy), CTxOut(300000, legacy), CTxOut(COIN, segwit), CTxOut(2 * COIN, segwit), CTxOut(total / 2, legacy)})};
    test.CreateAndProcessBlock({coins}, CScript() << OP_TRUE);
    SyncWithValidationInterfaceQueue();
    const auto out = [&](uint32_t n) { return COutPoint(coins.GetHash(), n); };
    MessageConfirmer confirmer;
    // Automatic, 300,000 atoms would pay: see coinsThatPay.
    confirmer.tick = {out(2)};
    composer.coinsButton()->click();
    QCOMPARE(int(composer.choices().coins.size()), 1);
    f.send("from this one");
    QVERIFY2(composer.note().startsWith("Sent."), qPrintable(composer.note()));
    QCOMPARE(int(f.pool().size()), 1);
    const CTransactionRef one{f.pool()[0]};
    QCOMPARE(QString::fromStdString(f.wrong(*one, "from this one")), QString{});
    QCOMPARE(int(one->vin.size()), 1);
    QVERIFY(one->vin[0].prevout == out(2));
    QVERIFY(confirmer.coins_label.startsWith("1 coin of 1.00000000") && confirmer.coins_label.endsWith("which you chose"));
    QVERIFY(confirmer.change.endsWith("to a new address"));
    QVERIFY(!confirmer.unconfirmed);
    for (const CTxOut& change : one->vout) QVERIFY(change.scriptPubKey != segwit);

    // The next message is the wallet's choice again.
    QVERIFY(composer.choices().coins.empty());

    // The smallest coin first, which alone pays nothing, and the change of the last message, which is not confirmed.
    COutPoint change;
    for (size_t i = 0; i < one->vout.size(); ++i) {
        if (one->vout[i].nValue > 0) change = COutPoint(one->GetHash(), i);
    }
    confirmer.tick = {out(0)};
    composer.coinsButton()->click();
    f.send("too poor");
    QVERIFY2(composer.note().contains("the coins you chose do not cover the fee"), qPrintable(composer.note()));
    QCOMPARE(confirmer.confirmed, 1);
    // What was chosen stays, to add a coin.
    QCOMPARE(int(composer.choices().coins.size()), 1);
    confirmer.tick = {out(0), out(3), change};
    composer.coinsButton()->click();
    f.send("all three");
    QVERIFY2(composer.note().startsWith("Sent."), qPrintable(composer.note()));
    QCOMPARE(int(f.pool().size()), 2);
    const CTransactionRef three{f.pool()[0]->GetHash() == one->GetHash() ? f.pool()[1] : f.pool()[0]};
    QCOMPARE(QString::fromStdString(f.wrong(*three, "all three")), QString{});
    std::set<COutPoint> spent;
    for (const CTxIn& input : three->vin) spent.insert(input.prevout);
    QVERIFY(spent == confirmer.tick);
    QVERIFY(confirmer.unconfirmed);
    QVERIFY(confirmer.linked.startsWith("Coins of 3 addresses"));
    QVERIFY(confirmer.coins_label.startsWith("3 coins of "));
}

//! The change goes back to the address of the coin that pays where the user chose so: of a key hash, a witness program,
//! and the bare public key that a coinbase paid, whose address is the one of its key. The wallet can spend it again.
//! Not in a wallet with avoid_reuse, where the change would be lost to the wallet's own choice.
void FextHookTests::changeGoesBack()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"back"});
    QVERIFY(f.start());
    FextComposer& composer{*f.page->composer()};
    CWallet& wallet{f.wallet()};
    TestChain100Setup& test{f.wallets.test};
    const CPubKey key{test.coinbaseKey.GetPubKey()};
    const CTransactionRef coinbase{test.m_coinbase_txns[0]};
    const std::vector<CScript> scripts{GetScriptForDestination(PKHash(key)), GetScriptForDestination(WitnessV0KeyHash(key)), GetScriptForDestination(ScriptHash(GetScriptForDestination(WitnessV0KeyHash(key))))};
    std::vector<CTxOut> outputs;
    for (const CScript& script : scripts) outputs.emplace_back(COIN, script);
    const CMutableTransaction coins{SpendCoinbase(test, COutPoint(coinbase->GetHash(), 0), coinbase->vout[0], outputs)};
    test.CreateAndProcessBlock({coins}, CScript() << OP_TRUE);
    SyncWithValidationInterfaceQueue();
    std::vector<std::pair<COutPoint, CScript>> cases{{COutPoint(test.m_coinbase_txns[1]->GetHash(), 0), scripts[0]}};
    for (uint32_t i = 0; i < scripts.size(); ++i) cases.emplace_back(COutPoint(coins.GetHash(), i), scripts[i]);
    MessageConfirmer confirmer;
    confirmer.change_back = true;
    std::set<uint256> seen;
    COutPoint last;
    for (size_t i = 0; i <= cases.size(); ++i) {
        // The last one spends the change of the one before, unconfirmed as it is, and sends it back once more.
        const COutPoint coin{i < cases.size() ? cases[i].first : last};
        const CScript home{i < cases.size() ? cases[i].second : cases.back().second};
        confirmer.tick = {coin};
        composer.coinsButton()->click();
        QVERIFY(composer.choices().change_to_payer);
        const std::string text{"stay here " + ToString(i)};
        f.send(QString::fromStdString(text));
        QVERIFY2(composer.note().startsWith("Sent."), qPrintable(composer.note()));
        QVERIFY(confirmer.change.endsWith("goes back to the address that pays"));
        CTransactionRef tx;
        for (const CTransactionRef& in_pool : f.pool()) {
            if (seen.insert(in_pool->GetHash()).second) tx = in_pool;
        }
        QVERIFY(tx);
        QCOMPARE(QString::fromStdString(f.wrong(*tx, text)), QString{});
        QCOMPARE(int(tx->vin.size()), 1);
        QVERIFY(tx->vin[0].prevout == coin);
        QCOMPARE(int(tx->vout.size()), 2);
        const uint32_t n{tx->vout[0].nValue > 0 ? 0u : 1u};
        QVERIFY(tx->vout[n].scriptPubKey == home);
        CTxDestination address;
        QVERIFY(ExtractDestination(home, address));
        QCOMPARE(confirmer.payer, QString::fromStdString(EncodeDestination(address)));
        last = COutPoint(tx->GetHash(), n);
        SyncWithValidationInterfaceQueue();
    }
    const size_t sent{f.pool().size()};
    // The setting can come on after the choice.
    confirmer.tick = {last};
    composer.coinsButton()->click();
    QVERIFY(composer.choices().change_to_payer);
    wallet.SetWalletFlag(WALLET_FLAG_AVOID_REUSE);
    const int confirmed{confirmer.confirmed};
    f.send("not here");
    QVERIFY2(composer.note().contains("the change cannot go back"), qPrintable(composer.note()));
    QCOMPARE(confirmer.confirmed, confirmed);
    QCOMPARE(f.pool().size(), sent);
}

//! A P2MR coin (BIP 360) pays like any other once the soft fork is active, chosen by the user or by the wallet, and its
//! change can go back to it.
void FextHookTests::p2mrCoinPays()
{
    if (SkipOnMacMinimal()) return;
    struct Activation {
        const bool was_set{gArgs.IsArgSet("-vbparams")};
        const std::string before{gArgs.GetArg("-vbparams", "")};
        Activation()
        {
            gArgs.ForceSetArg("-vbparams", "p2mr:-1:0");
            SelectParams(CBaseChainParams::REGTEST);
        }
        ~Activation()
        {
            // Without the argument, regtest does not schedule the soft fork; to name it so far off is the same.
            gArgs.ForceSetArg("-vbparams", was_set ? before : "p2mr:0:0:0:99999999:3");
            SelectParams(CBaseChainParams::REGTEST);
        }
    };
    SendingFixture f(*this, {"p2mr"});
    const Activation activation;
    QVERIFY(f.start());
    TestChain100Setup& test{f.wallets.test};
    CWallet& wallet{f.wallet()};
    const CScript script{GetScriptForDestination(GetP2MRDestination(GetP2MRRootForKey(test.coinbaseKey.GetPubKey())))};
    test.CreateAndProcessBlock({}, CScript() << OP_TRUE);
    const CMutableTransaction coins{SpendCoinbase(test, COutPoint(test.m_coinbase_txns[0]->GetHash(), 0), test.m_coinbase_txns[0]->vout[0], {CTxOut(COIN, script)})};
    test.CreateAndProcessBlock({coins}, CScript() << OP_TRUE);
    SyncWithValidationInterfaceQueue();
    QVERIFY(wallet.IsP2MRActive());
    MessageConfirmer confirmer;
    confirmer.tick = {COutPoint(coins.GetHash(), 0)};
    confirmer.change_back = true;
    f.page->composer()->coinsButton()->click();
    f.send("from a P2MR coin");
    QVERIFY2(f.page->composer()->note().startsWith("Sent."), qPrintable(f.page->composer()->note()));
    QCOMPARE(int(f.pool().size()), 1);
    const CTransactionRef tx{f.pool()[0]};
    QCOMPARE(QString::fromStdString(f.wrong(*tx, "from a P2MR coin")), QString{});
    QCOMPARE(int(tx->vin.size()), 1);
    QVERIFY(tx->vin[0].prevout == COutPoint(coins.GetHash(), 0));
    QVERIFY(tx->vout[0].scriptPubKey == script || tx->vout[1].scriptPubKey == script);
    // What the coin dialog counts for such an input is about right.
    const int64_t estimate{fext::TRANSACTION_WITHOUT_COINS + 68 + 9 + 2 + 16};
    const int64_t size{GetVirtualTransactionSize(*tx)};
    QVERIFY2(size > estimate - 10 && size < estimate + 10, qPrintable(QString("%1 for %2").arg(size).arg(estimate)));
}

//! A chosen coin that is locked or spent before Send… makes no message: neither one from the wallet's other coins nor
//! one from the rest of the coins chosen.
void FextHookTests::chosenCoinGoneMeanwhile()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"gone"});
    QVERIFY(f.start());
    FextComposer& composer{*f.page->composer()};
    CWallet& wallet{f.wallet()};
    const COutPoint first{f.wallets.test.m_coinbase_txns[0]->GetHash(), 0};
    const COutPoint second{f.wallets.test.m_coinbase_txns[1]->GetHash(), 0};
    MessageConfirmer confirmer;
    confirmer.tick = {first, second};
    composer.coinsButton()->click();
    QCOMPARE(int(composer.choices().coins.size()), 2);
    WITH_LOCK(wallet.cs_wallet, wallet.LockCoin(second));
    f.send("with both");
    QVERIFY2(composer.note().contains("a coin you chose was spent or locked since; choose the coins again"), qPrintable(composer.note()));
    QCOMPARE(confirmer.confirmed, 0);
    QCOMPARE(composer.edit()->toPlainText(), QString("with both"));
    WITH_LOCK(wallet.cs_wallet, wallet.UnlockCoin(second));
    // Spent by a payment of the wallet.
    {
        CCoinControl control;
        control.Select(first);
        control.fAllowOtherInputs = false;
        CKey stranger;
        stranger.MakeNewKey(true /* fCompressed */);
        CTransactionRef payment;
        CAmount fee{0};
        int change_position{-1};
        bilingual_str error;
        FeeCalculation calculation;
        const std::vector<CRecipient> recipients{{GetScriptForDestination(PKHash(stranger.GetPubKey())), COIN, false}};
        QVERIFY2(wallet.CreateTransaction(recipients, payment, fee, change_position, error, control, calculation, true), error.original.c_str());
        wallet.CommitTransaction(payment, {}, {});
    }
    composer.send();
    QVERIFY2(composer.note().contains("a coin you chose was spent or locked since"), qPrintable(composer.note()));
    QCOMPARE(confirmer.confirmed, 0);
    QCOMPARE(int(f.pool().size()), 1);
    // The one that is left.
    confirmer.tick = {second};
    composer.coinsButton()->click();
    composer.send();
    QVERIFY2(composer.note().startsWith("Sent."), qPrintable(composer.note()));
    QCOMPARE(confirmer.confirmed, 1);
    QCOMPARE(int(f.pool().size()), 2);
}

//! The coins that the tab offers are the ones that the wallet would spend: without coinbases that are not mature, coins
//! that are only watched, and MWEB coins, which it counts; and with a coin's own address, not the one of the payment that
//! a change comes from. Coins that the user locked are there, as locked.
void FextHookTests::coinsOfTheList()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"list"});
    CWallet& wallet{f.wallet()};
    TestChain100Setup& test{f.wallets.test};
    const auto facts = [&] { return FextWalletPublisher{*f.frame}.coinFacts(); };
    const std::string coinbase_address{EncodeDestination(PKHash(test.coinbaseKey.GetPubKey()))};
    // Five coinbases are mature.
    QCOMPARE(int(facts().coins.size()), 5);
    for (const fext::PayingCoin& coin : facts().coins) {
        QCOMPARE(coin.address, QString::fromStdString(coinbase_address));
        QCOMPARE(coin.value, test.m_coinbase_txns[0]->vout[0].nValue);
        QVERIFY(coin.confirmations >= COINBASE_MATURITY && !coin.locked && coin.time > 0);
        QCOMPARE(coin.input_vsize, int64_t{148});
    }
    CKey watched;
    watched.MakeNewKey(true /* fCompressed */);
    CTxDestination change_address;
    {
        LegacyScriptPubKeyMan& spk_man{*wallet.GetOrCreateLegacyScriptPubKeyMan()};
        CKey key;
        key.MakeNewKey(true /* fCompressed */);
        LOCK2(wallet.cs_wallet, spk_man.cs_KeyStore);
        QVERIFY(spk_man.AddWatchOnly(GetScriptForDestination(WitnessV0KeyHash(watched.GetPubKey())), 1));
        QVERIFY(spk_man.AddKeyPubKey(key, key.GetPubKey()));
        change_address = WitnessV0KeyHash(key.GetPubKey()); // without an entry in the address book: change
        wallet.SetAddressBook(PKHash(test.coinbaseKey.GetPubKey()), "mining <i>\n", "receive");
        wallet.LockCoin(COutPoint(test.m_coinbase_txns[2]->GetHash(), 0));
    }
    const CMutableTransaction coins{SpendCoinbase(test, COutPoint(test.m_coinbase_txns[1]->GetHash(), 0), test.m_coinbase_txns[1]->vout[0],
                                                  {CTxOut(COIN, GetScriptForDestination(change_address)), CTxOut(COIN, GetScriptForDestination(WitnessV0KeyHash(watched.GetPubKey())))})};
    test.CreateAndProcessBlock({coins}, CScript() << OP_TRUE);
    SyncWithValidationInterfaceQueue();
    mw::Coin mweb;
    mweb.address_index = 1;
    mweb.amount = 5 * COIN;
    mweb.output_id = mw::Hash::FromHex(std::string(64, '1'));
    mweb.address = StealthAddress(PublicKey::From(SecretKey::Random()), PublicKey::From(SecretKey::Random()));
    wallet.GetMWWallet()->SaveToWallet({mweb});
    CWalletTx::Confirmation confirm;
    {
        LOCK(cs_main);
        const CBlockIndex& tip{*::ChainActive().Tip()};
        confirm = {CWalletTx::Status::CONFIRMED, tip.nHeight, tip.GetBlockHash(), 0};
    }
    QVERIFY(wallet.AddToWallet(MakeTransactionRef(), boost::make_optional<MWEB::WalletTxInfo>(mweb), confirm));

    const fext::CoinFacts now{facts()};
    QCOMPARE(now.mweb_coins, 1);
    QCOMPARE(now.mweb_amount, 5 * COIN);
    QVERIFY(!now.reuse_avoided);
    // Four coinbases of the five are left, one more is mature, and one coin of the two in the last block is the wallet's.
    QCOMPARE(int(now.coins.size()), 6);
    int locked{0};
    int change{0};
    for (const fext::PayingCoin& coin : now.coins) {
        locked += coin.locked;
        if (coin.outpoint.hash != coins.GetHash()) {
            QVERIFY(coin.locked == (coin.outpoint.hash == test.m_coinbase_txns[2]->GetHash()));
            QVERIFY(coin.label.text().startsWith("mining <i>") && !coin.label.text().contains('\n'));
            continue;
        }
        ++change;
        QCOMPARE(coin.outpoint.n, uint32_t{0});
        QCOMPARE(coin.address, QString::fromStdString(EncodeDestination(change_address)));
        QVERIFY(coin.label.text().isEmpty());
        QCOMPARE(coin.input_vsize, int64_t{68});
        QCOMPARE(coin.confirmations, 1);
    }
    QCOMPARE(locked, 1);
    QCOMPARE(change, 1);

    // Coins on a used address stay out of a wallet with avoid_reuse, as they do for the wallet's own choice.
    wallet.SetWalletFlag(WALLET_FLAG_AVOID_REUSE);
    {
        LOCK(wallet.cs_wallet);
        WalletBatch batch{wallet.GetDatabase()};
        std::set<CTxDestination> changed;
        wallet.SetSpentKeyState(batch, test.m_coinbase_txns[0]->GetHash(), 0, true, changed);
    }
    QVERIFY(facts().reuse_avoided);
    for (const fext::PayingCoin& coin : facts().coins) QVERIFY(coin.locked || coin.outpoint.hash == coins.GetHash());
}

//! The fee rate chosen in the tab is the one that the message pays, for that message alone. A rate that the node would
//! refuse makes nothing, also when the node's own minimum rose after the choice, and nor does one that takes the fee
//! above -maxtxfee.
void FextHookTests::feeRateOfOneMessage()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"fee"});
    QVERIFY(f.start());
    FextComposer& composer{*f.page->composer()};
    CWallet& wallet{f.wallet()};
    MessageConfirmer confirmer;
    const auto choose = [&](double rate) {
        confirmer.rate = rate;
        composer.feeButton()->click();
        QCOMPARE(composer.choices().fee_rate, CAmount(rate * 1000 + 0.5));
    };
    const auto rate_of = [&](const CTransaction& tx) {
        CAmount in{0};
        for (const CTxIn& txin : tx.vin) in += WITH_LOCK(wallet.cs_wallet, return wallet.GetWalletTx(txin.prevout.hash)->tx->vout.at(txin.prevout.n).nValue);
        return double(in - tx.GetValueOut()) / GetVirtualTransactionSize(tx);
    };
    choose(25.5);
    f.send("in a hurry");
    QVERIFY2(composer.note().startsWith("Sent."), qPrintable(composer.note()));
    QVERIFY(!confirmer.asked_high_fee);
    QCOMPARE(int(f.pool().size()), 1);
    const CTransactionRef first{f.pool()[0]};
    QCOMPARE(QString::fromStdString(f.wrong(*first, "in a hurry")), QString{});
    // The wallet counts the longest signature that there can be.
    QVERIFY2(rate_of(*first) >= 25.5 && rate_of(*first) < 26, qPrintable(QString::number(rate_of(*first))));

    f.send("no hurry");
    QCOMPARE(int(f.pool().size()), 2);
    for (const CTransactionRef& tx : f.pool()) {
        if (tx->GetHash() != first->GetHash()) QVERIFY2(rate_of(*tx) >= 1 && rate_of(*tx) < 1.1, qPrintable(QString::number(rate_of(*tx))));
    }

    // The node's minimum rises between the choice and Send….
    choose(2);
    const CFeeRate min_fee{wallet.m_min_fee};
    wallet.m_min_fee = CFeeRate{3000};
    f.send("too late");
    QVERIFY2(composer.note().contains("the fee rate you chose is too low: this node takes 3.00 atom/vB or more now"), qPrintable(composer.note()));
    QCOMPARE(confirmer.confirmed, 2);
    wallet.m_min_fee = min_fee;

    // The limit of -maxtxfee holds for a rate that the user chose too.
    choose(1000000);
    const CAmount max_fee{wallet.m_default_max_tx_fee};
    wallet.m_default_max_tx_fee = COIN;
    f.send("more than the limit");
    QVERIFY2(composer.note().contains("maxtxfee"), qPrintable(composer.note()));
    QCOMPARE(confirmer.confirmed, 2);
    QCOMPARE(int(f.pool().size()), 2);
    QCOMPARE(composer.choices().fee_rate, CAmount{1000000000});
    // Below it, a fee of more than one coin needs the user's tick.
    wallet.m_default_max_tx_fee = max_fee;
    f.send("worth it");
    QVERIFY2(composer.note().startsWith("Sent."), qPrintable(composer.note()));
    QVERIFY(confirmer.asked_high_fee);
    QCOMPARE(int(f.pool().size()), 3);
    QCOMPARE(composer.choices().fee_rate, CAmount{0});
}

//! In a wallet with MWEB coins, the tab names them as the reason only where the wallet's other coins do not cover the
//! fee. Any other reason of the wallet reaches the user as it is.
void FextHookTests::reasonBesideMwebCoins()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"mweb"});
    QVERIFY(f.start());
    CWallet& wallet{f.wallet()};
    AddMwebCoin(wallet);
    MessageConfirmer confirmer;
    const QString mweb_reason{"MWEB coins do not pay for a message"};

    const CAmount max_fee{wallet.m_default_max_tx_fee};
    wallet.m_default_max_tx_fee = 100;
    f.send("too low a limit");
    QVERIFY2(f.page->composer()->note().startsWith("Nothing was sent: ") && !f.page->composer()->note().contains(mweb_reason), qPrintable(f.page->composer()->note()));
    wallet.m_default_max_tx_fee = max_fee;
    {
        LOCK(wallet.cs_wallet);
        for (const CTransactionRef& coinbase : f.wallets.test.m_coinbase_txns) wallet.LockCoin(COutPoint(coinbase->GetHash(), 0));
    }
    f.send("only the MWEB coin is free");
    QVERIFY2(f.page->composer()->note().contains(mweb_reason), qPrintable(f.page->composer()->note()));
    QCOMPARE(confirmer.confirmed, 0);
    QVERIFY(f.pool().empty());
}

//! Automatic selection cannot pay for a public message with a coin the wallet excludes for address reuse.
void FextHookTests::respectAvoidReuse()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"reuse"});
    QVERIFY(f.start());
    CWallet& wallet{f.wallet()};
    wallet.SetWalletFlag(WALLET_FLAG_AVOID_REUSE);
    {
        LOCK(wallet.cs_wallet);
        QVERIFY(!wallet.ListCoins().empty());
        // All the fixture's mature coins pay this one key. Mark it as previously spent.
        WalletBatch batch{wallet.GetDatabase()};
        std::set<CTxDestination> changed;
        wallet.SetSpentKeyState(batch, f.wallets.test.m_coinbase_txns[0]->GetHash(), 0, true, changed);
        QVERIFY(wallet.ListCoins().empty());
    }
    MessageConfirmer confirmer;
    f.send("keep the wallet's setting");
    QCOMPARE(confirmer.confirmed, 0);
    QVERIFY(f.pool().empty());
    QCOMPARE(f.page->composer()->edit()->toPlainText(), QString("keep the wallet's setting"));
}

//! What the node refuses leaves nothing: no transaction in the wallet or the mempool, the coins free, the text in the
//! box and the node's reason under it.
void FextHookTests::nothingLeftByARefusal()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"refused"});
    QVERIFY(f.start());
    const size_t known{WITH_LOCK(f.wallet().cs_wallet, return f.wallet().mapWallet.size())};
    const CAmount balance{f.wallet().GetBalance().m_mine_trusted};
    MessageConfirmer confirmer;
    // The coins that would pay are spent by another transaction while the user reads the confirmation.
    confirmer.at_confirmation = [&] {
        LOCK(cs_main);
        for (int i = 0; i < 5; ++i) {
            ::ChainstateActive().CoinsTip().SpendCoin(COutPoint(f.wallets.test.m_coinbase_txns[i]->GetHash(), 0));
        }
    };
    f.send("refused");
    QCOMPARE(confirmer.confirmed, 1);
    QVERIFY2(f.page->composer()->note().startsWith("Nothing was sent: "), qPrintable(f.page->composer()->note()));
    QVERIFY2(f.page->composer()->note().contains("nputs"), qPrintable(f.page->composer()->note()));
    QCOMPARE(f.page->composer()->edit()->toPlainText(), QString("refused"));
    QVERIFY(f.pool().empty());
    SyncWithValidationInterfaceQueue();
    QCOMPARE(WITH_LOCK(f.wallet().cs_wallet, return f.wallet().mapWallet.size()), known);
    QCOMPARE(f.wallet().GetBalance().m_mine_trusted, balance);
}

//! An RPC unload can leave the wallet model alive until the confirmation dialog closes.
void FextHookTests::walletUnloadingWhileConfirming()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"unload"});
    QVERIFY(f.start());
    MessageConfirmer confirmer;
    confirmer.at_confirmation = [&] {
        // As in RemoveWallet and UnloadWallet, before the GUI releases the last handle.
        f.wallet().m_chain_notifications_handler.reset();
        f.wallet().NotifyUnload();
    };
    f.send("keep this draft");
    QCOMPARE(confirmer.confirmed, 1);
    QVERIFY(f.pool().empty());
    QCOMPARE(f.page->composer()->edit()->toPlainText(), QString("keep this draft"));
    QVERIFY(f.page->composer()->note().contains("wallet was closed"));
}

//! Without a wallet, with one that holds no private keys, with no money, or on a node that relays no data, the tab says
//! so. The wallet that the main window shows pays; one closed while the confirmation is open sends nothing.
void FextHookTests::walletsThatCannotPay()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"first", "second"});
    QVERIFY(f.start());
    FextComposer& composer{*f.page->composer()};
    composer.edit()->setPlainText("hello");
    QVERIFY(composer.sendButton()->isEnabled());
    const auto title = [&] { return composer.findChild<QLabel*>()->text(); };
    QCOMPARE(title(), QString("Send a message, paid for by the wallet first"));
    f.window.setCurrentWallet(f.wallets.wallet_models[1].get());
    QCOMPARE(title(), QString("Send a message, paid for by the wallet second"));

    f.wallet(1).SetWalletFlag(WALLET_FLAG_DISABLE_PRIVATE_KEYS);
    f.page->walletChanged();
    QVERIFY(!composer.sendButton()->isEnabled());
    QVERIFY(composer.note().contains("no private keys"));
    f.window.setCurrentWallet(f.wallets.wallet_models[0].get());
    QVERIFY(composer.sendButton()->isEnabled());

    fAcceptDatacarrier = false;
    f.page->walletChanged();
    QVERIFY(!composer.sendButton()->isEnabled());
    QVERIFY(composer.note().contains("-datacarrier=0"));
    fAcceptDatacarrier = true;
    // A message of the most bytes that a smaller -datacarriersize takes, and one more.
    const unsigned relayed{nMaxDatacarrierBytes};
    nMaxDatacarrierBytes = 83;
    f.page->walletChanged();
    composer.edit()->setPlainText(QString(80, 'x'));
    QVERIFY(composer.sendButton()->isEnabled());
    composer.edit()->setPlainText(QString(81, 'x'));
    QVERIFY(!composer.sendButton()->isEnabled());
    nMaxDatacarrierBytes = relayed;
    f.page->walletChanged();
    QVERIFY(composer.sendButton()->isEnabled());

    // Closed under the confirmation.
    {
        MessageConfirmer confirmer;
        confirmer.at_confirmation = [&] {
            f.window.removeWallet(f.wallets.wallet_models[0].get());
            f.wallets.wallet_models[0].reset(new WalletModel{interfaces::MakeWallet(f.wallets.wallets[0]), *f.wallets.client_model, platformStyle()});
        };
        f.send("closed");
        QCOMPARE(confirmer.confirmed, 1);
        QVERIFY2(composer.note().contains("the wallet was closed"), qPrintable(composer.note()));
        QVERIFY(f.pool().empty());
    }
    f.window.removeWallet(f.wallets.wallet_models[1].get());
    composer.edit()->setPlainText("hello");
    QVERIFY(!composer.sendButton()->isEnabled());
    QCOMPARE(composer.note(), QString("Open a wallet to send a message."));
    QCOMPARE(title(), QString("Send a message"));
}

void FextHookTests::cleanupTestCase()
{
    m_windows.clear();
}

//! The window title starts "Ferrite Core FEXT" and the usage line of the command-line help names ferrite-qt-fext,
//! with any wallet current and with none. Both programs' help holds the index's options; it differs only in the usage
//! line, in the default that the help of -opreturnindex states and in the sentence of -opreturnmempool that is true in
//! each program (the tab keeps the list of unconfirmed outputs also while the index is off). Nothing else of the
//! window, the help or the About box changes.
void FextHookTests::titleAndUsage()
{
    if (SkipOnMacMinimal()) return;
    // The help as each program shows it. SetupServerArgs registers the node's options in gArgs, inside a testing
    // setup, which clears gArgs as it ends; in ferrite-qt-fext the program's main has made it the index's GUI host
    // before.
    QStringList plain_help;
    {
        const BasicTestingSetup setup{CBaseChainParams::REGTEST};
        plain_help = HelpLines();
    }
    QStringList fext_help;
    {
        const ProgramScope program;
        const BasicTestingSetup setup{CBaseChainParams::REGTEST};
        FextExtension extension;
        ExtensionScope scope{&extension};
        fext_help = HelpLines();
    }
    QCOMPARE(fext_help.size(), plain_help.size());
    int usage{0};
    int index_default{0};
    int mempool_sentence{0};
    for (int i = 0; i < plain_help.size(); ++i) {
        if (fext_help[i] == plain_help[i]) continue;
        if (plain_help[i] == "Usage:  ferrite-qt [command-line options]") {
            QCOMPARE(fext_help[i], QString{"Usage:  ferrite-qt-fext [command-line options]"});
            ++usage;
            continue;
        }
        // The text of -opreturnindex or of -opreturnmempool, which follows its name.
        QVERIFY(i > 0);
        if (plain_help[i - 1] == "-opreturnmempool") {
            QString expected{plain_help[i]};
            expected.replace(". It has an effect only while the OP_RETURN index is kept (default: 1).",
                             ", also while the OP_RETURN index is off; with -disablewallet only while it is kept (default: 1).");
            QVERIFY2(expected != plain_help[i], qPrintable(plain_help[i]));
            QCOMPARE(fext_help[i], expected);
            ++mempool_sentence;
            continue;
        }
        QCOMPARE(plain_help[i - 1], QString{"-opreturnindex"});
        const QString plain_end{" (default: 0). -fextindex is another name for it"};
        QVERIFY2(plain_help[i].endsWith(plain_end), qPrintable(plain_help[i]));
        QCOMPARE(fext_help[i], plain_help[i].left(plain_help[i].size() - plain_end.size()) +
                                   " (default: 1; 0 with -disablewallet). -fextindex is another name for it");
        ++index_default;
    }
    QCOMPARE(usage, 1);
    QCOMPARE(index_default, 1);
    QCOMPARE(mempool_sentence, 1);
    // Each of the index's options is in the help once, under its first name only.
    for (const QString& name : {"-opreturnindex", "-opreturnmaxsize=<n>", "-opreturnmempool", "-opreturnreindex"}) {
        QCOMPARE(int(plain_help.count(name)), 1);
    }
    for (const QString& line : plain_help) QVERIFY2(!line.startsWith("-fext"), qPrintable(line));

    WalletFixture fixture(*this, {"w1", "w2"});

    // As ferrite-qt shows them.
    const QString plain_about{AboutText()};
    const QStringList plain_windows{WindowStates(*this, fixture)};
    const QString plain{PACKAGE_NAME};
    QCOMPARE(plain_windows, (QStringList{
        Title(plain) + " | " + PLAIN_WINDOW,
        Title(plain, "w1") + " | " + PLAIN_WINDOW,
        Title(plain, "w2") + " | " + PLAIN_WINDOW,
        Title(plain, "w1") + " | " + PLAIN_WINDOW,
        Title(plain) + " | " + PLAIN_WINDOW,
    }));

    FextExtension extension;
    ExtensionScope scope{&extension};
    QCOMPARE(AboutText(), plain_about);

    // Each title is ferrite-qt's with "FEXT" after the program's name, and the window has the FEXT tab besides.
    const QString fext{"Ferrite Core FEXT"};
    QCOMPARE(WindowStates(*this, fixture), (QStringList{
        Title(fext) + " | " + FEXT_WINDOW,
        Title(fext, "w1") + " | " + FEXT_WINDOW,
        Title(fext, "w2") + " | " + FEXT_WINDOW,
        Title(fext, "w1") + " | " + FEXT_WINDOW,
        Title(fext) + " | " + FEXT_WINDOW,
    }));

    // Under -disablewallet the window has no wallet frame and no toolbar, as ferrite-qt's has not, so no FEXT tab
    // either, and the title still names the program. The later tests have the wallet again whether or not these checks pass.
    {
        const WalletDisabled disabled;
        BitcoinGUI& window{makeWindow()};
        QCOMPARE(window.windowTitle(), Title(fext));
        QCOMPARE(Describe(window), QString{"central widget: RPCConsole; exclusive group: &Overview, &Send, &Receive, &Transactions"});
    }
}

//! With the extension, the Send page is ferrite-qt's: the same form, the same confirmation, and the transaction
//! that WalletModel::prepareTransaction builds, with the coin and the change address chosen in coin control; it is
//! cleared after sending as before, and fee bumping works as before.
void FextHookTests::sendPageHooksInert()
{
    if (SkipOnMacMinimal()) return;
    WalletFixture fixture(*this, {""});
    WalletModel& wallet_model = *fixture.wallet_models[0];
    CWallet& wallet = *fixture.wallets[0];
    CKey payee_key;
    payee_key.MakeNewKey(true);
    const CTxDestination payee{PKHash(payee_key.GetPubKey())};
    const CTxDestination change{PKHash(fixture.test.coinbaseKey.GetPubKey())};
    const unsigned int target{wallet_model.wallet().getConfirmTarget()};

    // The payment as ferrite-qt prepares it: 10 FEC from one coin ticked in coin control, the change to an
    // address of the wallet set there; the confirmation is cancelled.
    SendCoinsDialog plain_page(platformStyle());
    plain_page.setModel(&wallet_model);
    QCOMPARE(LayoutItems(plain_page), PLAIN_SEND_PAGE);
    FillPayment(plain_page, payee, 10 * COIN);
    SetChangeAddress(plain_page, change);
    UseRecommendedFee(plain_page, target);
    const COutPoint coin{SelectCoin(plain_page, {})};
    QVERIFY(!coin.IsNull());
    uint256 txid;
    const QStringList plain_boxes{PressSend(wallet, plain_page, true /* cancel */, txid)};
    QCOMPARE(plain_boxes.size(), 1);
    QVERIFY(txid.IsNull());

    FextExtension extension;
    ExtensionScope scope{&extension};
    SendCoinsDialog page(platformStyle());
    page.setModel(&wallet_model);
    QCOMPARE(LayoutItems(page), FEXT_SEND_PAGE);
    FillPayment(page, payee, 10 * COIN);
    SetChangeAddress(page, change);
    UseRecommendedFee(page, target);
    QCOMPARE(SelectCoin(page, coin), coin);

    // What WalletModel::prepareTransaction builds for the same payment and the same coin control.
    SendCoinsRecipient recipient{QString::fromStdString(EncodeDestination(payee)), "", 10 * COIN, ""};
    recipient.type = SendCoinsRecipient::REGULAR;
    WalletModelTransaction expected({recipient});
    CCoinControl coin_control;
    coin_control.Select(coin);
    coin_control.destChange = change;
    coin_control.m_confirm_target = target;
    QCOMPARE(wallet_model.prepareTransaction(expected, coin_control).status, WalletModel::OK);

    // The page with the extension shows the same confirmation and sends exactly that transaction.
    const QStringList boxes{PressSend(wallet, page, false /* cancel */, txid)};
    QCOMPARE(boxes.size(), 1);
    QVERIFY(boxes[0].contains("Transaction fee"));
    QCOMPARE(WithoutSize(boxes[0]), WithoutSize(plain_boxes[0]));
    QVERIFY(!txid.IsNull());
    const CTransactionRef sent{WalletTx(wallet, txid)};
    QVERIFY(sent);
    QCOMPARE(int(sent->vin.size()), 1);
    QVERIFY(sent->vin[0].prevout == coin);
    QVERIFY(SortedOutputs(*sent) == SortedOutputs(*expected.getWtx()));
    QCOMPARE(int(expected.getWtx()->vout.size()), 2);
    CAmount sent_out{0};
    for (const CTxOut& out : sent->vout) sent_out += out.nValue;
    QCOMPARE(WalletTx(wallet, coin.hash)->vout[coin.n].nValue - sent_out, expected.getTransactionFee());

    // After sending, the page is cleared as before: one empty entry, no coin control choices.
    QCOMPARE(int(Entries(page).size()), 1);
    QVERIFY(Entries(page)[0]->findChild<QValidatedLineEdit*>("payTo")->text().isEmpty());
    QVERIFY(!page.findChild<QCheckBox*>("checkBoxCoinControlChange")->isChecked());
    QVERIFY(page.findChild<QValidatedLineEdit*>("lineEditCoinControlChange")->text().isEmpty());

    // Fee bumping goes through no hook: a transaction that signals replaceability is bumped as without the
    // extension.
    CCoinControl replaceable;
    replaceable.m_signal_bip125_rbf = true;
    int change_pos{-1};
    CAmount fee{0};
    bilingual_str error;
    const CTransactionRef original{wallet_model.wallet().createTransaction({CRecipient{payee, 3 * COIN, false}}, replaceable, true /* sign */, change_pos, fee, error)};
    QVERIFY(original);
    wallet_model.wallet().commitTransaction(original, {} /* value_map */, {} /* order_form */, {} /* reserved_keys */);
    QVERIFY(wallet_model.wallet().transactionCanBeBumped(original->GetHash()));
    uint256 bumped;
    {
        BoxAnswerer answerer;
        QVERIFY(wallet_model.bumpFee(original->GetHash(), bumped));
        QCOMPARE(answerer.texts.size(), 1);
        QVERIFY(answerer.texts[0].startsWith("Do you want to increase the fee?"));
    }
    const CTransactionRef replacement{WalletTx(wallet, bumped)};
    QVERIFY(replacement);
    QVERIFY(bumped != original->GetHash());
    QVERIFY(replacement->vin.size() == original->vin.size());
    for (size_t i = 0; i < original->vin.size(); ++i) QVERIFY(replacement->vin[i].prevout == original->vin[i].prevout);
}

//! A replaceable payment is already accepted while the wallet's notification is waiting.
//! Keep the payment even if the confirmed message would pay a higher fee.
void FextHookTests::delayedPayment()
{
    SendingFixture f(*this, {"delayed"});
    QVERIFY(f.start());
    CWallet& wallet{f.wallet()};
    {
        LOCK(wallet.cs_wallet);
        for (size_t i = 1; i < f.wallets.test.m_coinbase_txns.size(); ++i) {
            wallet.LockCoin(COutPoint(f.wallets.test.m_coinbase_txns[i]->GetHash(), 0));
        }
    }
    wallet.m_pay_tx_fee = CFeeRate(100000);
    struct Replacement {
        Replacement() { gArgs.ForceSetArg("-mempoolreplacement", "1"); }
        ~Replacement() { gArgs.ForceSetArg("-mempoolreplacement", "0"); }
    } const replacement;
    SyncWithValidationInterfaceQueue();
    std::promise<void> resume;
    const auto until = resume.get_future().share();
    CallFunctionInValidationInterfaceQueue([until] { until.wait_for(std::chrono::seconds{20}); });
    CTransactionRef payment;
    MessageConfirmer answer;
    answer.at_confirmation = [&] {
        CCoinControl control;
        control.m_feerate = CFeeRate(2000);
        control.m_signal_bip125_rbf = true;
        CKey key;
        key.MakeNewKey(true);
        CAmount fee{0};
        int position{-1};
        bilingual_str error;
        FeeCalculation calculation;
        const std::vector<CRecipient> payees{{GetScriptForDestination(PKHash(key.GetPubKey())), COIN, false}};
        QVERIFY(wallet.CreateTransaction(payees, payment, fee, position, error, control, calculation, true));
        std::string reason;
        const auto status = BroadcastTransaction(f.wallets.test.m_node, payment, reason, wallet.m_default_max_tx_fee, true, false);
        QVERIFY2(status == TransactionError::OK, reason.c_str());
        QCOMPARE(int(f.pool().size()), 1);
        QVERIFY(f.pool().front()->GetHash() == payment->GetHash());
        QVERIFY(!WITH_LOCK(wallet.cs_wallet, return wallet.IsSpent(payment->vin.front().prevout)));
    };
    f.send("delayed");
    resume.set_value();
    SyncWithValidationInterfaceQueue();
    QCOMPARE(answer.confirmed, 1);
    QVERIFY(payment);
    QCOMPARE(int(f.pool().size()), 1);
    QVERIFY(f.pool().front()->GetHash() == payment->GetHash());
    QCOMPARE(f.page->composer()->edit()->toPlainText(), QString("delayed"));
    QVERIFY(f.page->composer()->note().contains("a coin was spent"));
}

//! These different wallets have the same display label and can spend the same outpoints.
void FextHookTests::sameDisplayName()
{
    SendingFixture f(*this, {"", "[default wallet]"});
    QVERIFY(f.start());
    auto& first = *f.wallets.wallet_models[0];
    auto& second = *f.wallets.wallet_models[1];
    QVERIFY(first.getWalletName() != second.getWalletName());
    QCOMPARE(first.getDisplayName(), second.getDisplayName());
    FextComposer& composer{*f.page->composer()};
    MessageConfirmer answer;
    answer.rate = 1000000;
    composer.feeButton()->click();
    answer.tick = {COutPoint(f.wallets.test.m_coinbase_txns.at(0)->GetHash(), 0)};
    answer.change_back = true;
    composer.coinsButton()->click();
    QVERIFY(composer.choices().fee_rate != 0 && composer.choices().coins.size() == 1 && composer.choices().change_to_payer);
    f.window.setCurrentWallet(&second);
    QVERIFY(f.frame->currentWalletModel() == &second);
    composer.refresh();
    QCOMPARE(composer.choices().fee_rate, CAmount{0});
    QVERIFY(composer.choices().coins.empty());
    QVERIFY(!composer.choices().change_to_payer);

    answer.at_confirmation = [&] { f.window.setCurrentWallet(&first); };
    f.send("different wallet");
    QCOMPARE(answer.confirmed, 1);
    QVERIFY(f.pool().empty());
    QCOMPARE(composer.edit()->toPlainText(), QString("different wallet"));
    QVERIFY(composer.note().contains("selected wallet changed"));
}

//! Recheck the exact transaction when the user approves it, including locks made after signing.
void FextHookTests::lockDuringNote()
{
    SendingFixture f(*this, {"during"});
    QVERIFY(f.start());
    const NotePage send{f};
    FillPayment(send.page, send.payee, 10 * COIN);
    UseRecommendedFee(send.page, f.wallets.wallet_models[0]->wallet().getConfirmTarget());
    const COutPoint coin{SelectCoin(send.page, {})};
    QVERIFY(!coin.IsNull());
    send.note.edit()->setText("lock check");
    bool locked{false};
    BoxAnswerer answer;
    answer.at_confirmation = [&] {
        WITH_LOCK(f.wallet().cs_wallet, f.wallet().LockCoin(coin));
        locked = f.wallets.wallet_models[0]->wallet().isLockedCoin(coin);
    };
    send.press();
    QVERIFY(locked);
    SyncWithValidationInterfaceQueue();
    QVERIFY(f.pool().empty());
    QVERIFY(!WITH_LOCK(f.wallet().cs_wallet, return f.wallet().IsSpent(coin)));
    QCOMPARE(send.note.edit()->text(), QString("lock check"));

    WITH_LOCK(f.wallet().cs_wallet, f.wallet().UnlockCoin(coin));
    answer.at_confirmation = [&] { send.note.edit()->setText("new note"); };
    send.press();
    QVERIFY(f.pool().empty());
    QVERIFY(!WITH_LOCK(f.wallet().cs_wallet, return f.wallet().IsSpent(coin)));
    QCOMPARE(send.note.edit()->text(), QString("new note"));
}

//! Drive the real dialog after its countdown. Never enable its Send button from the test.
struct PaymentReview {
    bool seen{false};
    bool delayed{false};
    bool long_note{false};
    bool high_fee{false};
    bool required{false};
    bool enabled{false};
    bool readable{false};
    QString high_fee_text;
    QStringList lines;
    QTimer timer;
    QElapsedTimer elapsed;

    explicit PaymentReview(bool approve, std::function<void()> after = {}, const QString& shot = {}, bool check_only_risk = false)
    {
        QObject::connect(&timer, &QTimer::timeout, [this, approve, after, shot, check_only_risk] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!dialog || dialog->objectName() != "fextPaymentReview") return;
            auto* send = dialog->findChild<QPushButton*>("confirmPayment");
            if (!send || elapsed.elapsed() > 15000) {
                dialog->reject();
                return;
            }
            if (!seen) {
                seen = true;
                delayed = !send->isEnabled() && send->text().startsWith("Send (");
            }
            if (send->text() != "Send") return;
            timer.stop();
            for (const auto* label : dialog->findChildren<QLabel*>()) lines << label->text();
            auto* risk = dialog->findChild<QCheckBox*>("longNoteCheck");
            auto* high = dialog->findChild<QCheckBox*>("highFeeCheck");
            long_note = risk != nullptr;
            auto* warning = dialog->findChild<QLabel*>("paymentWarning");
            readable = warning && warning->isVisible() && warning->textFormat() == Qt::PlainText &&
                       warning->height() >= warning->heightForWidth(warning->width()) &&
                       warning->text().contains("whole payment may never confirm");
            high_fee = high != nullptr;
            if (high) high_fee_text = high->text();
            if (!shot.isEmpty()) fexttest::Shot(*dialog, shot);
            required = !send->isEnabled();
            send->click();
            required &= dialog->isVisible();
            if (!approve) {
                if (check_only_risk && risk) risk->setChecked(true);
                required &= !send->isEnabled();
                dialog->accept(); // A direct accept without every required tick must also fail.
                return;
            }
            if (risk) risk->setChecked(true);
            if (high) high->setChecked(true);
            for (auto* box : {risk, high}) {
                if (!box) continue;
                box->setChecked(false);
                required &= !send->isEnabled();
                box->setChecked(true);
            }
            enabled = send->isEnabled();
            if (enabled) send->click();
            else dialog->reject();
            if (after) after();
        });
        elapsed.start();
        timer.start(20);
    }
};

void FextHookTests::paymentNoteLimits()
{
    SendingFixture f(*this, {"payments", "other"});
    QVERIFY(f.start());
    const NotePage send{f};
    auto& model = *f.wallets.wallet_models[0];
    FillPayment(send.page, send.payee, 10 * COIN);
    UseRecommendedFee(send.page, model.wallet().getConfirmTarget());
    BoxAnswerer boxes;
    send.note.edit()->setText(QString(26, QChar(0x4F60)) + "ab");
    QCOMPARE(send.note.bytes().size(), size_t{80});
    QVERIFY(send.note.problem().isEmpty() && send.note.problemLabel()->isHidden());
    send.note.edit()->setText(QString(27, QChar(0x4F60)));
    QCOMPARE(send.note.bytes().size(), size_t{81});
    QVERIFY(send.note.problem().isEmpty());
    QVERIFY(send.note.problemLabel()->text().contains("whole payment may never confirm"));

    const size_t limit{FextWalletPublisher::FactsOf(model).max_bytes};
    QCOMPARE(limit, size_t{99750});
    SendCoinsRecipient payee{QString::fromStdString(EncodeDestination(send.payee)), "", COIN, ""};
    payee.type = SendCoinsRecipient::REGULAR;
    for (const size_t size : {limit, limit + 1}) {
        send.note.edit()->setText(QString(int(size), 'x'));
        QCOMPARE(send.note.bytes().size(), size);
        QCOMPARE(send.note.problem().isEmpty(), size == limit);
        WalletModelTransaction tx({payee});
        const auto result = FextWalletPublisher::PreparePayment(model, tx, CCoinControl{}, send.note.bytes());
        QCOMPARE(result.status == WalletModel::OK, size == limit);
        QCOMPARE(bool(tx.getWtx()), size == limit);
        if (size == limit) {
            QVERIFY(FextWalletPublisher::NoteOf(*tx.getWtx()) == send.note.bytes());
            PaymentReview max_review(false);
            QVERIFY(f.extension.reviewSend(send.page, model, tx) == GuiExtension::Review::CANCEL);
            QVERIFY(max_review.seen && max_review.long_note && max_review.readable && max_review.required);
        }
    }
    // The wallet builder enforces the same UTF-8, single-line and character rules as the Send field.
    for (const std::vector<unsigned char>& bad : {
             std::vector<unsigned char>{0xFF},
             std::vector<unsigned char>{'a', 0x00, 'b'},
             std::vector<unsigned char>{'a', 0xE2, 0x80, 0xAE, 'b'},
             std::vector<unsigned char>{'a', '\n', 'b'},
             std::vector<unsigned char>{' ', ' '},
         }) {
        WalletModelTransaction tx({payee});
        const auto result = FextWalletPublisher::PreparePayment(model, tx, CCoinControl{}, bad);
        QCOMPARE(result.status, WalletModel::TransactionCreationFailed);
        QVERIFY(!tx.getWtx());
    }

    const QString text{"Payment for the community garden, including tools, seeds and delivery in December"};
    QCOMPARE(text.size(), 81);
    send.note.edit()->setText(text);
    QApplication::processEvents();
    QVERIFY(send.note.problemLabel()->isVisible());
    QVERIFY(send.note.problemLabel()->height() >= send.note.problemLabel()->heightForWidth(send.note.problemLabel()->width()));
    fexttest::Shot(f.window, QStringLiteral("send-tab-long-note"));
    {
        PaymentReview review(false);
        send.press();
        QVERIFY(review.seen && review.delayed && review.long_note && !review.high_fee && review.required);
        QVERIFY(f.pool().empty());
        QCOMPARE(send.note.edit()->text(), text);
    }
    {
        PaymentReview review(true, [&] { send.note.edit()->setText("edited"); });
        send.press();
        QVERIFY(review.enabled);
        QVERIFY(f.pool().empty());
        QCOMPARE(send.note.edit()->text(), QString("edited"));
    }
    send.note.edit()->setText(text);
    {
        PaymentReview review(true, [&] { f.window.setCurrentWallet(f.wallets.wallet_models[1].get()); });
        send.press();
        QVERIFY(review.enabled);
        QVERIFY(f.pool().empty());
        f.window.setCurrentWallet(&model);
        send.show();
        QCOMPARE(send.note.edit()->text(), text);
    }
    PaymentReview review(true, {}, "long-note-warning");
    send.press();
    QVERIFY(review.long_note && review.readable && !review.high_fee && review.required && review.enabled);
    QCOMPARE(f.pool().size(), size_t{1});
    CAmount fee{0};
    QCOMPARE(QString::fromStdString(send.wrong(*f.pool().front(), {{send.payee, 10 * COIN}}, text.toStdString(), &fee)), QString{});
    const auto amount = fext::AmountFormatter(fext::DefaultUnit());
    QVERIFY(review.lines.contains("Transaction fee " + amount(fee)));
    QVERIFY(review.lines.contains("Total including fee " + amount(10 * COIN + fee)));
    QVERIFY(send.note.isBlank());
}

//! The absolute fee limit is inclusive, independently of the payment size.
void FextHookTests::paymentFeeEdges()
{
    SendingFixture f(*this, {"feecheck", "other"});
    QVERIFY(f.start());
    const NotePage send{f};
    auto& test = f.wallets.test;
    test.CreateAndProcessBlock({}, GetScriptForRawPubKey(test.coinbaseKey.GetPubKey()));
    SyncWithValidationInterfaceQueue();
    auto& model = *f.wallets.wallet_models[0];
    QCOMPARE(f.wallet().m_default_max_tx_fee, 500 * COIN);
    CCoinControl control;
    for (int i = 0; i < 6; ++i) control.Select(COutPoint(test.m_coinbase_txns.at(i)->GetHash(), 0));
    CKey key;
    key.MakeNewKey(true);
    SendCoinsRecipient payee{QString::fromStdString(EncodeDestination(PKHash(key.GetPubKey()))), "", COIN, ""};
    payee.type = SendCoinsRecipient::REGULAR;
    BoxAnswerer boxes;
    for (size_t bytes : {80U, 81U}) {
        const std::string example{"Payment for the community garden, including tools, seeds and delivery in December"};
        const std::vector<unsigned char> text(example.begin(), example.begin() + bytes);
        WalletModelTransaction base({payee});
        control.m_feerate = CFeeRate(1000);
        QCOMPARE(FextWalletPublisher::PreparePayment(model, base, control, text).status, WalletModel::OK);
        const CAmount size{base.getTransactionFee()};
        QVERIFY(size > 0 && size <= 1000);
        for (CAmount goal : {COIN - 1, COIN, 100 * COIN, 500 * COIN, 500 * COIN + 1}) {
            WalletModelTransaction tx({payee});
            control.m_feerate = CFeeRate((goal * 1000 + size - 1) / size);
            const auto status = FextWalletPublisher::PreparePayment(model, tx, control, text).status;
            if (goal > 500 * COIN) {
                QVERIFY(status != WalletModel::OK);
                QVERIFY(!tx.getWtx());
            } else {
                QCOMPARE(status, WalletModel::OK);
                QCOMPARE(tx.getTransactionFee(), goal);
                QCOMPARE(600 * COIN - tx.getWtx()->GetValueOut(), goal);
                QVERIFY(FextWalletPublisher::NoteOf(*tx.getWtx()) == text);
                if (bytes == 80 && goal < COIN) {
                    QVERIFY(f.extension.reviewSend(send.page, model, tx) == GuiExtension::Review::DEFAULT);
                    continue;
                }
                if (bytes == 81 && goal == COIN) {
                    // Checking only the long-note box without the high-fee box must still refuse direct accept().
                    PaymentReview partial(false, {}, {}, true);
                    QVERIFY(f.extension.reviewSend(send.page, model, tx) == GuiExtension::Review::CANCEL);
                    QVERIFY(partial.long_note && partial.high_fee && partial.required);
                }
                PaymentReview review(true, {}, bytes == 81 && goal == COIN ? "long-note-high-fee" : "");
                const auto result = f.extension.reviewSend(send.page, model, tx);
                QVERIFY(result == GuiExtension::Review::ACCEPT);
                QVERIFY(review.delayed && review.required && review.enabled);
                QCOMPARE(review.long_note, bytes > 80);
                QCOMPARE(review.readable, bytes > 80);
                QCOMPARE(review.high_fee, goal >= COIN);
                const auto amount = fext::AmountFormatter(fext::DefaultUnit());
                QVERIFY(review.lines.contains("Transaction fee " + amount(goal)));
                QVERIFY(review.lines.contains("Total including fee " + amount(COIN + goal)));
            }
        }
    }
    // The regular wallet builder still creates a payment without a note. High fees need consent there too,
    // honor the selected display unit, and reject a wallet switch during modal review.
    WalletModelTransaction plain({payee});
    control.m_feerate = CFeeRate(COIN * 10);
    QCOMPARE(model.prepareTransaction(plain, control).status, WalletModel::OK);
    QVERIFY(plain.getTransactionFee() >= COIN);
    QVERIFY(FextWalletPublisher::NoteOf(*plain.getWtx()).empty());
    {
        OptionsModel& options = *model.getOptionsModel();
        const QVariant unit_before{options.getDisplayUnit()};
        options.setDisplayUnit(BitcoinUnits::mBTC);
        const auto m_amount = fext::AmountFormatter(BitcoinUnits::mBTC);
        PaymentReview unit_review(false);
        QVERIFY(f.extension.reviewSend(send.page, model, plain) == GuiExtension::Review::CANCEL);
        QVERIFY(unit_review.required && !unit_review.long_note && unit_review.high_fee);
        QVERIFY(unit_review.lines.contains("Transaction fee " + m_amount(plain.getTransactionFee())));
        QVERIFY(unit_review.lines.contains("Total including fee " + m_amount(COIN + plain.getTransactionFee())));
        QVERIFY(unit_review.high_fee_text.contains(m_amount(plain.getTransactionFee())));
        options.setDisplayUnit(unit_before);
    }
    QVERIFY(f.extension.guardSend(send.page, model, plain) != nullptr);
    f.window.setCurrentWallet(f.wallets.wallet_models[1].get());
    QVERIFY(f.extension.guardSend(send.page, model, plain) == nullptr);
    f.window.setCurrentWallet(&model);
    QVERIFY(f.pool().empty());
}

//! Exercise both public chain configurations with a temporary, in-memory UTXO set and no peers.
//! Neither test opens a network connection or reads a user's wallet.
void FextHookTests::publicChainPayment_data()
{
    QTest::addColumn<QString>("network");
    QTest::addColumn<int>("length");
    QTest::newRow("mainnet") << QString::fromStdString(CBaseChainParams::MAIN) << 80;
    QTest::newRow("testnet") << QString::fromStdString(CBaseChainParams::TESTNET) << 80;
    QTest::newRow("mainnet-long") << QString::fromStdString(CBaseChainParams::MAIN) << 81;
    QTest::newRow("testnet-long") << QString::fromStdString(CBaseChainParams::TESTNET) << 81;
}

void FextHookTests::publicChainPayment()
{
    QFETCH(QString, network);
    TestingSetup test{network.toStdString()};
    QCOMPARE(QString::fromStdString(Params().NetworkIDString()), network);
    auto local = interfaces::MakeNode(&test.m_node);
    OptionsModel options;
    ClientModel client{*local, &options};
    auto wallet = std::make_shared<CWallet>(test.m_node.chain.get(), "offline", CreateMockWalletDatabase());
    bool first_run{false};
    wallet->LoadWallet(first_run);
    CKey payer, recipient;
    payer.MakeNewKey(true);
    recipient.MakeNewKey(true);
    const PKHash address{payer.GetPubKey()};
    const CScript script{GetScriptForDestination(address)};
    const auto genesis = Params().GetConsensus().hashGenesisBlock;
    {
        auto* keys = wallet->GetOrCreateLegacyScriptPubKeyMan();
        LOCK2(wallet->cs_wallet, keys->cs_KeyStore);
        QVERIFY(keys->AddKeyPubKey(payer, payer.GetPubKey()));
        wallet->SetLastBlockProcessed(0, genesis);
    }
    CMutableTransaction funding;
    funding.vout.emplace_back(10 * COIN, script);
    const CTransactionRef source{MakeTransactionRef(funding)};
    const COutPoint input{source->GetHash(), 0};
    {
        LOCK(cs_main);
        ::ChainstateActive().CoinsTip().AddCoin(input, Coin(source->vout[0], 0, false, false), false);
    }
    QVERIFY(wallet->AddToWallet(source, boost::none, {CWalletTx::Status::CONFIRMED, 0, genesis, 1}));
    wallet->SetBroadcastTransactions(false);
    WalletModel model{interfaces::MakeWallet(wallet), client, platformStyle()};
    QCOMPARE(model.wallet().getDefaultMaxTxFee(), 500 * COIN);
    const auto destination = PKHash(recipient.GetPubKey());
    SendCoinsRecipient payee{QString::fromStdString(EncodeDestination(destination)), "", COIN, ""};
    payee.type = SendCoinsRecipient::REGULAR;
    CCoinControl control;
    control.Select(input);
    control.destChange = address;
    control.m_feerate = CFeeRate(10000);
    QFETCH(int, length);
    const std::vector<unsigned char> bytes(length, 'a');
    WalletModelTransaction payment({payee});
    QCOMPARE(FextWalletPublisher::PreparePayment(model, payment, control, bytes).status, WalletModel::OK);
    const auto tx = payment.getWtx();
    QVERIFY(tx && tx->vin.size() == 1 && tx->vin[0].prevout == input);
    QVERIFY(FextWalletPublisher::NoteOf(*tx) == bytes);
    std::string reason;
    QVERIFY(IsStandardTx(*tx, true, CFeeRate(DUST_RELAY_TX_FEE), reason));
    const unsigned relayed{nMaxDatacarrierBytes};
    nMaxDatacarrierBytes = 83;
    const bool legacy{IsStandardTx(*tx, true, CFeeRate(DUST_RELAY_TX_FEE), reason)};
    nMaxDatacarrierBytes = relayed;
    QCOMPARE(legacy, length == 80);
    QCOMPARE(tx->vout.size(), size_t{3});
    QVERIFY(std::find(tx->vout.begin(), tx->vout.end(), CTxOut(COIN, GetScriptForDestination(destination))) != tx->vout.end());
    QVERIFY(std::find(tx->vout.begin(), tx->vout.end(), CTxOut(9 * COIN - payment.getTransactionFee(), script)) != tx->vout.end());
    QVERIFY(FextWalletPublisher::GuardPayment(model, *tx) != nullptr);
    WITH_LOCK(wallet->cs_wallet, wallet->LockCoin(input));
    QVERIFY(!FextWalletPublisher::GuardPayment(model, *tx));
    WITH_LOCK(wallet->cs_wallet, wallet->UnlockCoin(input));
    QVERIFY(FextWalletPublisher::GuardPayment(model, *tx) != nullptr);
    QVERIFY(WITH_LOCK(cs_main, return ::ChainstateActive().CoinsTip().SpendCoin(input)));
    QVERIFY(!FextWalletPublisher::GuardPayment(model, *tx));
    QVERIFY(!WalletTx(*wallet, tx->GetHash()));
    QVERIFY(test.m_node.mempool->infoAll().empty());
}

//! A payment of the Send page with a public note, in the window as a user has it: the confirmation shows the note, the
//! transaction pays what the page asked for and carries the note's exact bytes without value, the FEXT tab lists it, and
//! the field is empty for the next payment.
void FextHookTests::noteOfAPayment()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"main"});
    QVERIFY(f.start());
    const NotePage send{f};
    const std::string text{u8"Invoice 7, danke 你好"};
    FillPayment(send.page, send.payee, 10 * COIN);
    UseRecommendedFee(send.page, f.wallets.wallet_models[0]->wallet().getConfirmTarget());
    QTest::keyClicks(send.note.edit(), "Invoice 7, ");
    send.note.edit()->insert(QString::fromUtf8("danke 你好"));
    QCOMPARE(send.note.counter()->text(), QString("%1 of 80 bytes").arg(text.size()));
    QVERIFY(send.note.problemLabel()->isHidden());
    QCoreApplication::processEvents(); // The page makes room for the longer count.
    fexttest::Shot(f.window, "send-note");

    // Cancelled, nothing is sent and the note stays.
    {
        BoxAnswerer answerer{true /* cancel */};
        send.press();
        QCOMPARE(answerer.texts.size(), 1);
        QVERIFY(f.pool().empty());
        QCOMPARE(send.note.edit()->text(), QString::fromStdString(text));
    }
    {
        BoxAnswerer answerer;
        answerer.shot = "send-note-confirmation";
        send.press();
        QCOMPARE(answerer.texts.size(), 1);
        QVERIFY(answerer.texts[0].startsWith("Are you sure you want to send?"));
        QCOMPARE(answerer.informative, QString("A public note of %1 bytes goes with this payment. Everyone can read it, and nobody can take it back:\n%2").arg(text.size()).arg(QString::fromStdString(text)));
        QVERIFY(!Qt::mightBeRichText(answerer.informative));
    }
    QCOMPARE(int(f.pool().size()), 1);
    const CTransactionRef tx{f.pool()[0]};
    QCOMPARE(QString::fromStdString(send.wrong(*tx, {{send.payee, 10 * COIN}}, text)), QString{});
    QCOMPARE(int(tx->vout.size()), 3);
    QVERIFY(f.shows(QString::fromStdString(text), fext::MessageState::UNCONFIRMED));
    QVERIFY(send.note.isBlank());
    QVERIFY(send.note.edit()->text().isEmpty());
    // The Transactions tab has a row for the payment, with the fee, and one for the note, with nothing.
    QStringList rows;
    const TransactionTableModel& table{*f.wallets.wallet_models[0]->getTransactionTableModel()};
    fexttest::WaitFor([&] {
        rows.clear();
        for (int row = 0; row < table.rowCount({}); ++row) {
            const QModelIndex index{table.index(row, TransactionTableModel::ToAddress)};
            if (index.data(TransactionTableModel::TxHashRole).toString().toStdString() != tx->GetHash().GetHex()) continue;
            rows << index.data().toString().trimmed() + ": " + (index.data(TransactionTableModel::AmountRole).toLongLong() < -10 * COIN ? "the payment and its fee" : QString::number(index.data(TransactionTableModel::AmountRole).toLongLong()));
        }
        return rows.size() == 2;
    });
    rows.sort();
    QStringList expected{QString("(%1): the payment and its fee").arg(QString::fromStdString(EncodeDestination(send.payee))), QString("OP_RETURN data (%1 byte(s)): 0").arg(text.size() + 2)};
    expected.sort();
    QCOMPARE(rows, expected);

    // The next payment has none.
    FillPayment(send.page, send.payee, 2 * COIN);
    BoxAnswerer next;
    send.press();
    QCOMPARE(next.texts.size(), 1);
    QVERIFY(next.informative.isEmpty());
    QCOMPARE(int(f.pool().size()), 2);
    for (const CTransactionRef& in_pool : f.pool()) {
        if (in_pool->GetHash() == tx->GetHash()) continue;
        QCOMPARE(int(in_pool->vout.size()), 2);
        QVERIFY(FextWalletPublisher::NoteOf(*in_pool).empty());
    }
}

//! A note changes nothing else of a payment: the fee taken from the amount, several recipients, a chosen coin, a change
//! address of the user's, and all there is.
void FextHookTests::noteKeepsThePayment()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"pays"});
    QVERIFY(f.start());
    const NotePage send{f};
    CWallet& wallet{f.wallet()};
    const unsigned int target{f.wallets.wallet_models[0]->wallet().getConfirmTarget()};
    CKey second_key;
    second_key.MakeNewKey(true);
    const CTxDestination second{WitnessV0KeyHash(second_key.GetPubKey())};
    std::set<uint256> seen;
    const auto sent = [&] {
        CTransactionRef found;
        for (const CTransactionRef& tx : f.pool()) {
            if (seen.insert(tx->GetHash()).second) found = tx;
        }
        return found;
    };

    // The recipient pays the fee, and the confirmation says what is left.
    FillPayment(send.page, send.payee, 10 * COIN);
    UseRecommendedFee(send.page, target);
    Entries(send.page)[0]->findChild<QCheckBox*>("checkboxSubtractFeeFromAmount")->setChecked(true);
    send.note.edit()->setText("less the fee");
    {
        BoxAnswerer answerer;
        send.press();
        QCOMPARE(answerer.texts.size(), 1);
        const CTransactionRef tx{sent()};
        QVERIFY(tx);
        CAmount fee{0};
        QCOMPARE(QString::fromStdString(send.wrong(*tx, {{send.payee, -1}}, "less the fee", &fee)), QString{});
        const CScript script{GetScriptForDestination(send.payee)};
        const auto paid = std::find_if(tx->vout.begin(), tx->vout.end(), [&](const CTxOut& out) { return out.scriptPubKey == script; });
        QCOMPARE(paid->nValue, 10 * COIN - fee);
        QVERIFY2(answerer.texts[0].contains(BitcoinUnits::formatWithUnit(BitcoinUnits::BTC, paid->nValue)), qPrintable(answerer.texts[0]));
    }

    // Two recipients, one of whom pays the fee, from a coin and with a change address that the user chose.
    FillPayment(send.page, send.payee, 3 * COIN);
    SendCoinsEntry* const other{send.page.addEntry()};
    other->findChild<QValidatedLineEdit*>("payTo")->setText(QString::fromStdString(EncodeDestination(second)));
    other->findChild<BitcoinAmountField*>("payAmount")->setValue(4 * COIN);
    CTxDestination change;
    {
        std::string error;
        QVERIFY(WITH_LOCK(wallet.cs_wallet, return wallet.GetNewDestination(OutputType::LEGACY, "", change, error)));
    }
    SetChangeAddress(send.page, change);
    const COutPoint coin{SelectCoin(send.page, {})};
    QVERIFY(!coin.IsNull());
    send.note.edit()->setText("two of them");
    {
        BoxAnswerer answerer;
        send.press();
        QCOMPARE(answerer.texts.size(), 1);
        QVERIFY(answerer.informative.startsWith("To review recipient list click"));
        QVERIFY2(answerer.informative.endsWith("\ntwo of them"), qPrintable(answerer.informative));
        QVERIFY(answerer.detailed.contains(QString::fromStdString(EncodeDestination(second))) && !answerer.detailed.contains("two of them"));
        const CTransactionRef tx{sent()};
        QVERIFY(tx);
        QCOMPARE(QString::fromStdString(send.wrong(*tx, {{send.payee, 3 * COIN}, {second, 4 * COIN}}, "two of them")), QString{});
        QCOMPARE(int(tx->vin.size()), 1);
        QVERIFY(tx->vin[0].prevout == coin);
        const CScript script{GetScriptForDestination(change)};
        QVERIFY(std::any_of(tx->vout.begin(), tx->vout.end(), [&](const CTxOut& out) { return out.scriptPubKey == script; }));
    }

    // Each of two recipients pays a share of the fee.
    FillPayment(send.page, send.payee, 3 * COIN);
    SendCoinsEntry* const share{send.page.addEntry()};
    share->findChild<QValidatedLineEdit*>("payTo")->setText(QString::fromStdString(EncodeDestination(second)));
    share->findChild<BitcoinAmountField*>("payAmount")->setValue(4 * COIN);
    for (SendCoinsEntry* const entry : Entries(send.page)) entry->findChild<QCheckBox*>("checkboxSubtractFeeFromAmount")->setChecked(true);
    send.note.edit()->setText("shared");
    {
        BoxAnswerer answerer;
        send.press();
        QCOMPARE(answerer.texts.size(), 1);
        const CTransactionRef tx{sent()};
        QVERIFY(tx);
        CAmount fee{0};
        QCOMPARE(QString::fromStdString(send.wrong(*tx, {{send.payee, -1}, {second, -1}}, "shared", &fee)), QString{});
        CAmount paid{0};
        for (const auto& payee : std::vector<std::pair<CTxDestination, CAmount>>{{send.payee, 3 * COIN}, {second, 4 * COIN}}) {
            const CScript script{GetScriptForDestination(payee.first)};
            const auto out = std::find_if(tx->vout.begin(), tx->vout.end(), [&](const CTxOut& txout) { return txout.scriptPubKey == script; });
            QVERIFY(out->nValue < payee.second && out->nValue > payee.second - fee);
            QVERIFY(answerer.detailed.contains(BitcoinUnits::formatWithUnit(BitcoinUnits::BTC, out->nValue)));
            paid += out->nValue;
        }
        QCOMPARE(paid, 7 * COIN - fee);
    }

    // All there is, from which the fee is taken: no change is left. 80 bytes fit the former relay limit.
    const CAmount all{f.wallets.wallet_models[0]->wallet().getAvailableBalance(CCoinControl{})};
    FillPayment(send.page, send.payee, all);
    Entries(send.page)[0]->findChild<QCheckBox*>("checkboxSubtractFeeFromAmount")->setChecked(true);
    const std::string longest(fext::LEGACY_RELAY_BYTES, 'x');
    send.note.edit()->setText(QString::fromStdString(longest));
    QVERIFY(send.note.problem().isEmpty());
    {
        BoxAnswerer answerer;
        send.press();
        QCOMPARE(answerer.texts.size(), 1);
        QVERIFY(answerer.informative.endsWith("\n" + QString::fromStdString(longest)));
        const CTransactionRef tx{sent()};
        QVERIFY(tx);
        CAmount fee{0};
        QCOMPARE(QString::fromStdString(send.wrong(*tx, {{send.payee, -1}}, longest, &fee)), QString{});
        QCOMPARE(int(tx->vout.size()), 2);
        QCOMPARE(tx->GetValueOut() + fee, all);
    }
    QCOMPARE(int(f.pool().size()), 4);
}

//! What stands in the way of a note is said, and nothing is sent, the note least of all left out: too many bytes,
//! characters that a reader would not see, an MWEB recipient or coin, a wallet without private keys, a node that relays
//! no messages. What stands in the way of the payment is said as without a note.
void FextHookTests::notesThatDoNotGo()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"first", "second"});
    QVERIFY(f.start());
    const NotePage send{f};
    CWallet& wallet{f.wallet()};
    const auto said = [&](const QString& note, const QString& reason) {
        send.note.edit()->setText(note);
        BoxAnswerer answerer;
        send.press();
        const bool told{answerer.texts.join("|").contains(reason)};
        if (!told) qWarning("%s", qPrintable("said: " + answerer.texts.join("|")));
        return told && f.pool().empty() && send.note.edit()->text() == note;
    };
    FillPayment(send.page, send.payee, 10 * COIN);
    const unsigned relayed{nMaxDatacarrierBytes};
    nMaxDatacarrierBytes = 83;
    f.window.findChild<QAction*>("fextAction")->trigger();
    send.show();
    QVERIFY(said(QString(81, 'x'), "The note has 81 bytes, and at most 80 go with a payment."));
    QVERIFY(send.note.problemLabel()->text().startsWith("The note has 81 bytes"));
    // Characters count as their UTF-8 bytes.
    QVERIFY(said(QString(27, QChar(0x4F60)), "The note has 81 bytes"));
    nMaxDatacarrierBytes = relayed;
    f.window.findChild<QAction*>("fextAction")->trigger();
    send.show();
    QVERIFY(said(QString("pay") + QChar(0x202E) + "me", "invisible characters, and the note holds 1."));
    QCoreApplication::processEvents();
    fexttest::Shot(f.window, "send-note-refused");
    QVERIFY(said(QString(QChar(0x200B)), "invisible characters, and the note holds 1."));
    QVERIFY(!send.note.removeButton()->isHidden());
    send.note.removeButton()->click();
    QVERIFY(send.note.isBlank());

    // The payment's own reasons.
    SendCoinsEntry* const other{send.page.addEntry()};
    other->findChild<QValidatedLineEdit*>("payTo")->setText(QString::fromStdString(EncodeDestination(send.payee)));
    other->findChild<BitcoinAmountField*>("payAmount")->setValue(COIN);
    QVERIFY(said("twice", "Duplicate address found"));
    Q_EMIT other->removeEntry(other);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    const CAmount all{f.wallets.wallet_models[0]->wallet().getAvailableBalance(CCoinControl{})};
    FillPayment(send.page, send.payee, all + 1);
    QVERIFY(said("more", "The amount exceeds your balance."));
    FillPayment(send.page, send.payee, all);
    // The wallet names no fee for a payment that it cannot make, so none is named.
    QVERIFY(said("nearly", "Insufficient funds"));
    FillPayment(send.page, send.payee, 10 * COIN);
    const CAmount max_fee{wallet.m_default_max_tx_fee};
    wallet.m_default_max_tx_fee = 100;
    QVERIFY(said("dear", "ee exceeds"));
    wallet.m_default_max_tx_fee = max_fee;

    // A coin the user chose was locked in the meantime. The wallet would pay with the other one alone.
    const COutPoint gone{SelectCoin(send.page, {})};
    COutPoint other_coin;
    {
        LOCK(wallet.cs_wallet);
        for (const CTransactionRef& coinbase : f.wallets.test.m_coinbase_txns) {
            const COutPoint coin{coinbase->GetHash(), 0};
            if (coin != gone && wallet.GetWalletTx(coin.hash) && !wallet.IsSpent(coin) && wallet.IsMine(coinbase->GetOutput(0)) == ISMINE_SPENDABLE && wallet.GetWalletTx(coin.hash)->GetBlocksToMaturity() == 0) other_coin = coin;
        }
    }
    QVERIFY(!gone.IsNull() && !other_coin.IsNull());
    QCOMPARE(SelectCoin(send.page, other_coin), other_coin);
    WITH_LOCK(wallet.cs_wallet, wallet.LockCoin(gone));
    QVERIFY(said("without one", "A coin you chose was spent or locked in the meantime."));
    WITH_LOCK(wallet.cs_wallet, wallet.UnlockAllCoins());
    send.page.clear();

    // MWEB recipients, which the page itself takes only once the MWEB is active.
    const QString mweb{QString::fromStdString(EncodeDestination(StealthAddress{PublicKey::From(SecretKey::Random()), PublicKey::From(SecretKey::Random())}))};
    const QString payee{QString::fromStdString(EncodeDestination(send.payee))};
    for (const auto& to : std::vector<std::pair<QString, SendCoinsRecipient::Type>>{{mweb, SendCoinsRecipient::REGULAR}, {mweb, SendCoinsRecipient::MWEB_PEGIN}, {payee, SendCoinsRecipient::MWEB_PEGOUT}}) {
        SendCoinsRecipient recipient{to.first, "", COIN, ""};
        recipient.type = to.second;
        WalletModelTransaction transaction({recipient});
        BoxAnswerer answerer;
        const WalletModel::SendCoinsReturn made{FextWalletPublisher::PreparePayment(*f.wallets.wallet_models[0], transaction, CCoinControl{}, {'n', 'o'})};
        QCOMPARE(made.status, WalletModel::TransactionCreationFailed);
        QVERIFY(!transaction.getWtx());
        QCOMPARE(answerer.texts, QStringList{"A payment into or out of the MWEB carries no public note. Remove the note."});
    }

    // The wallet's other coins do not cover the payment, and MWEB coins pay for none with a note.
    AddMwebCoin(wallet);
    {
        LOCK(wallet.cs_wallet);
        for (const CTransactionRef& coinbase : f.wallets.test.m_coinbase_txns) wallet.LockCoin(COutPoint(coinbase->GetHash(), 0));
    }
    FillPayment(send.page, send.payee, 4 * COIN);
    QVERIFY(said("from the MWEB", "MWEB coins pay for no payment with a public note"));
    WITH_LOCK(wallet.cs_wallet, wallet.UnlockAllCoins());

    // The node was started so that it relays none. The field says so once the page shows again, and a note that was typed
    // before does not go either way.
    FillPayment(send.page, send.payee, 10 * COIN);
    fAcceptDatacarrier = false;
    QVERIFY(said("no data", "cannot send the note of this payment"));
    f.window.findChild<QAction*>("fextAction")->trigger();
    send.show();
    QVERIFY(!send.note.edit()->isEnabled());
    QVERIFY(send.note.edit()->placeholderText().contains("-datacarrier=0"));
    QVERIFY(said("no data", "This node sends no note with a payment."));
    fAcceptDatacarrier = true;
    f.window.findChild<QAction*>("fextAction")->trigger();
    send.show();
    QVERIFY(send.note.edit()->isEnabled());

    // A wallet without private keys makes a PSBT. A payment without a note goes there as in ferrite-qt.
    f.wallet(1).SetWalletFlag(WALLET_FLAG_DISABLE_PRIVATE_KEYS);
    f.window.setCurrentWallet(f.wallets.wallet_models[1].get());
    const NotePage cold{f};
    QVERIFY(&cold.page != &send.page);
    QVERIFY(!cold.note.edit()->isEnabled());
    QCOMPARE(cold.note.edit()->placeholderText(), QString("Not in a wallet without private keys"));
    FillPayment(cold.page, cold.payee, COIN);
    cold.note.edit()->setText("typed before");
    BoxAnswerer answerer;
    cold.press();
    QVERIFY2(answerer.texts.join("|").contains("A wallet without private keys sends no note"), qPrintable(answerer.texts.join("|")));
    QVERIFY(f.pool().empty());
}

//! A wallet with a passphrase asks for it before a payment with a note, as before any; cancelled, nothing is sent and the
//! note stays.
void FextHookTests::noteFromALockedWallet()
{
    if (SkipOnMacMinimal()) return;
    SendingFixture f(*this, {"locked"}, /*in_files=*/true);
    QVERIFY(f.start());
    const NotePage send{f};
    QVERIFY(f.wallets.wallet_models[0]->setWalletEncrypted(true, "a passphrase"));
    FillPayment(send.page, send.payee, 10 * COIN);
    send.note.edit()->setText("behind a passphrase");
    {
        BoxAnswerer answerer;
        send.press();
        QCOMPARE(answerer.asked, 1);
        QVERIFY(answerer.texts.isEmpty());
        QVERIFY(f.pool().empty());
        QCOMPARE(send.note.edit()->text(), QString("behind a passphrase"));
    }
    BoxAnswerer answerer{false /* cancel */, "a passphrase"};
    send.press();
    QCOMPARE(answerer.asked, 1);
    QCOMPARE(int(f.pool().size()), 1);
    QCOMPARE(QString::fromStdString(send.wrong(*f.pool()[0], {{send.payee, 10 * COIN}}, "behind a passphrase")), QString{});
    QVERIFY(f.wallet().IsLocked());
}

//! Only what the user types is a note, on one line: line breaks become spaces, white space alone is none, the message of
//! a payment link stays with the recipient, and Clear All empties the field. A note that looks like markup shows as it is.
void FextHookTests::noteField()
{
    if (SkipOnMacMinimal()) return;
    WalletFixture fixture(*this, {""});
    FextExtension extension;
    ExtensionScope scope{&extension};
    SendCoinsDialog page(platformStyle());
    page.setModel(fixture.wallet_models[0].get());
    const FextSendNote* const note{page.findChild<FextSendNote*>()};
    QVERIFY(note);
    QLineEdit& edit{*note->edit()};
    QVERIFY(edit.isEnabled() && note->isBlank());
    QCOMPARE(note->counter()->text(), QString("0 of 80 bytes"));

    edit.insert(QString("a\r\nb\nc\td") + QChar(QChar::LineSeparator) + "e  ");
    const std::string one_line{"a  b c d e"};
    QCOMPARE(QString::fromStdString(std::string(note->bytes().begin(), note->bytes().end())), QString::fromStdString(one_line));
    QCOMPARE(note->counter()->text(), QString("10 of 80 bytes"));
    QVERIFY(note->problem().isEmpty() && !note->isBlank());
    // Remove them takes out what is refused and nothing else, and can be undone.
    edit.insert(QString(QChar(0x200B)) + "f");
    QVERIFY(!note->problem().isEmpty());
    note->removeButton()->click();
    QCOMPARE(edit.text(), QString("a  b c d e  f"));
    QVERIFY(note->problem().isEmpty());
    edit.undo();
    QVERIFY(edit.text().contains(QChar(0x200B)) && !note->problem().isEmpty());
    edit.setText("   ");
    QVERIFY(note->isBlank() && note->problem().isEmpty());
    QCOMPARE(note->counter()->text(), QString("0 of 80 bytes"));

    SendCoinsRecipient link{QString::fromStdString(EncodeDestination(PKHash(fixture.test.coinbaseKey.GetPubKey()))), "the shop", COIN, "a private order number"};
    QVERIFY(page.handlePaymentRequest(link));
    QCOMPARE(Entries(page)[0]->findChild<QLabel*>("messageTextLabel")->text(), QString("a private order number"));
    QVERIFY(note->isBlank());
    edit.setText("a note");
    page.clear();
    QVERIFY(edit.text().isEmpty() && note->isBlank());

    // Of characters outside the first plane a QLineEdit takes both halves.
    edit.setText(QString::fromUtf8("👋"));
    QCOMPARE(int(note->bytes().size()), 4);

    const std::string markup{"<b>Pay</b> <img src=x> &amp; <a href='http://x.example'>here</a>"};
    const std::vector<unsigned char> bytes{markup.begin(), markup.end()};
    for (const QString& before : {QString{}, QString{"To review recipient list click \"Show Details...\""}}) {
        QString informative{before};
        QString detailed{"the list"};
        FextSendNote::Describe(bytes, informative, detailed);
        QVERIFY(informative.startsWith(before) && informative.endsWith("\n" + QString::fromStdString(markup)));
        QVERIFY(!Qt::mightBeRichText(informative));
        QCOMPARE(detailed, QString("the list"));
    }
    // Should the page's own text ever be markup, the note goes where text is always plain.
    QString informative{"<i>To review</i> recipient list"};
    QString detailed;
    FextSendNote::Describe(bytes, informative, detailed);
    QCOMPARE(informative, QString("<i>To review</i> recipient list"));
    QVERIFY(detailed.endsWith("\n" + QString::fromStdString(markup)));
}

//! A hook that throws lets nothing out into the plain program: the window, the help, the Send page and its
//! clearing work as in ferrite-qt, and the Send page's transaction fails and nothing is sent. Each such error
//! writes one line to the log.
void FextHookTests::throwingHooks()
{
    if (SkipOnMacMinimal()) return;
    WalletFixture fixture(*this, {""});
    WalletModel& wallet_model = *fixture.wallet_models[0];
    CWallet& wallet = *fixture.wallets[0];
    LogCapture log;
    ThrowingExtension extension;
    ExtensionScope scope{&extension};

    extension.arm(Hook::ATTACH_NODE);
    extension.attachNode(fixture.test.m_node);
    QVERIFY(!extension.armed());

    // A window made while one of its hooks throws works, with nothing of a half-made FEXT tab: the bare wallet frame
    // in the middle and no FEXT tab when the container's hook threw; no FEXT action when its hook threw; the action
    // only in the tab group when the toolbar's hook threw; ferrite-qt's title when the title hook threw.
    const QString plain_actions{"&Overview, &Send, &Receive, &Transactions"};
    const std::vector<std::pair<Hook, QString>> windows{
        {Hook::WRAP_CENTRAL_WIDGET, PLAIN_WINDOW},
        {Hook::ADD_TAB_ACTIONS, "central widget: QWidget; exclusive group: " + plain_actions + "; toolbar: " + plain_actions},
        {Hook::ADD_TOOL_BAR_ACTIONS, "central widget: QWidget; exclusive group: " + plain_actions + ", FEXT; toolbar: " + plain_actions},
        {Hook::WINDOW_TITLE, FEXT_WINDOW},
    };
    for (const auto& w : windows) {
        extension.arm(w.first);
        BitcoinGUI& window{makeWindow()};
        QVERIFY(!extension.armed());
        QCOMPARE(Describe(window), w.second);
        QCOMPARE(window.windowTitle(), Title(w.first == Hook::WINDOW_TITLE ? PACKAGE_NAME : "Ferrite Core FEXT"));
        // The wallet frame is in the window either way, and no FEXT page is left without a container.
        QVERIFY(window.findChild<WalletFrame*>());
        QCOMPARE(int(window.findChildren<FextPage*>().size()), w.first == Hook::WRAP_CENTRAL_WIDGET ? 0 : 1);
    }

    // The help shows ferrite-qt's usage line.
    extension.arm(Hook::USAGE_HEADER);
    QVERIFY(HelpText().contains("\nUsage:  ferrite-qt [command-line options] "));
    QVERIFY(!extension.armed());

    // A Send page made while its hook throws is ferrite-qt's.
    extension.arm(Hook::EXTEND_SEND_PAGE);
    SendCoinsDialog page(platformStyle());
    QVERIFY(!extension.armed());
    page.setModel(&wallet_model);
    QCOMPARE(LayoutItems(page), PLAIN_SEND_PAGE);
    QStringList messages;
    QObject::connect(&page, &SendCoinsDialog::message, [&messages](const QString&, const QString& message, unsigned int) { messages << message; });
    CKey payee_key;
    payee_key.MakeNewKey(true);
    const CTxDestination payee{PKHash(payee_key.GetPubKey())};

    // When the transaction cannot be made because the hook threw, the page says so, asks nothing and sends nothing.
    FillPayment(page, payee, 5 * COIN);
    extension.arm(Hook::PREPARE_SEND);
    uint256 txid;
    QCOMPARE(PressSend(wallet, page, false, txid), QStringList{});
    QVERIFY(!extension.armed());
    QVERIFY(txid.IsNull());
    QCOMPARE(messages, QStringList{"Transaction creation failed!"});
    QCOMPARE(int(Entries(page).size()), 1);

    // When the confirmation's hook throws, the confirmation shows what ferrite-qt's does, and the payment is sent.
    extension.arm(Hook::DESCRIBE_SEND);
    const QStringList boxes{PressSend(wallet, page, false, txid)};
    QVERIFY(!extension.armed());
    QCOMPARE(boxes.size(), 1);
    QVERIFY(boxes[0].startsWith("Are you sure you want to send?"));
    QVERIFY(!txid.IsNull());
    QVERIFY(WalletTx(wallet, txid));
    QCOMPARE(messages.size(), 1);

    // Failure in the last check must never fall through to an unguarded commit.
    FillPayment(page, payee, 7 * COIN);
    extension.arm(Hook::REVIEW_SEND);
    QVERIFY(PressSend(wallet, page, false, txid).isEmpty());
    QVERIFY(!extension.armed());
    QVERIFY(txid.IsNull());
    extension.arm(Hook::GUARD_SEND);
    QCOMPARE(PressSend(wallet, page, false, txid).size(), 1);
    QVERIFY(!extension.armed());
    QVERIFY(txid.IsNull());
    QCOMPARE(messages.last(), QString("Transaction creation failed!"));
    page.clear();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);

    // When the clearing hook throws, the page is cleared all the same.
    FillPayment(page, payee, 7 * COIN);
    page.addEntry();
    QCOMPARE(int(Entries(page).size()), 2);
    extension.arm(Hook::CLEAR_SEND_PAGE);
    page.clear();
    QVERIFY(!extension.armed());
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QCOMPARE(int(Entries(page).size()), 1);
    QVERIFY(Entries(page)[0]->findChild<QValidatedLineEdit*>("payTo")->text().isEmpty());

    // One line in the log for each hook that threw.
    QCOMPARE(extension.thrown(), 12);
    for (const char* name : {"attachNode", "wrapCentralWidget", "addTabActions", "addToolBarActions", "windowTitle",
             "usageHeader", "extendSendPage", "prepareSend", "describeSend", "clearSendPage", "guardSend", "reviewSend"}) {
        QCOMPARE(log.count(strprintf("FEXT: an unexpected error in the %s hook was caught\n", name)), 1);
    }
}

//! GuiMain, run as a program of its own with a data directory of its own and as the index's GUI host, calls the
//! extension's attachNode on the GUI thread once the node's base initialization has succeeded and before it starts the
//! node. By then init has made the index and its chain client, after the wallet's, and GuiMain has made the options
//! model, so with -resetguisettings the choice that the FEXT tab stored is gone when attachNode reads it.
void FextHookTests::attachNodeCall()
{
    if (SkipOnMacMinimal()) return;
    struct Case {
        QStringList args;
        QVariant stored_record; //!< the tab's stored choice for the record in the GUI settings; invalid: none
        QString read;           //!< the stored choice that attachNode reads
    };
    for (const Case& c : std::vector<Case>{
             {{}, QVariant{}, "none"},
             {{}, QVariant{false}, "off"},
             {{"-resetguisettings"}, QVariant{false}, "none"},
         }) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        if (c.stored_record.isValid()) {
            // Where GuiMain keeps its settings on regtest: under its organization, in a file named after the network.
            QSettings settings{dir.filePath("settings/" QAPP_ORG_NAME "/" QAPP_APP_NAME_REGTEST ".ini"), QSettings::IniFormat};
            settings.setValue("fext/record", c.stored_record);
            settings.sync();
            QCOMPARE(settings.status(), QSettings::NoError);
        }
        QProcess program;
        QProcessEnvironment environment{QProcessEnvironment::systemEnvironment()};
        environment.insert(GUI_MAIN_SETTINGS_VARIABLE, dir.filePath("settings"));
        program.setProcessEnvironment(environment);
        // Were attachNode not called, the node would start, listening nowhere, and stop again after loading its chain.
        program.start(QCoreApplication::applicationFilePath(), QStringList{"-regtest", "-datadir=" + dir.path(), "-splash=0", "-listen=0", "-stopafterblockimport"} + c.args);
        QVERIFY(program.waitForStarted());
        const bool finished{program.waitForFinished(60 * 1000)};
        if (!finished) {
            program.kill();
            program.waitForFinished();
        }
        const QString output{QString::fromLocal8Bit(program.readAllStandardOutput()).trimmed()};
        QVERIFY2(finished, qPrintable("the program did not end; it wrote: " + output));
        QCOMPARE(program.exitStatus(), QProcess::NormalExit);
        QCOMPARE(output, "attachNode: on the GUI thread, after the base initialization, before the node starts\nthe stored choice for the record: " + c.read +
                             "\nthe index: made by init, with its client after the wallet's");
        QCOMPARE(program.exitCode(), EXIT_SUCCESS);
    }
}

//! SetupServerArgs registers the index's options in every program; in ferrite-qt-fext, whose main makes it the index's
//! GUI host first, the help of -opreturnindex states that program's default. The help lists the options under their
//! first names only, each text naming the second name, which works as the first. As the GUI host the program gets the
//! index's client from init also while the index is off.
void FextHookTests::optionsRegistered()
{
    for (const bool gui_host : {false, true}) {
        // ferrite-qt-fext's main makes the program the GUI host before GuiMain; ferrite-qt's does not.
        std::unique_ptr<const ProgramScope> program;
        if (gui_host) program = std::make_unique<const ProgramScope>();
        // SetupServerArgs registers the node's options in gArgs, and the setup gives the index a data directory of
        // the test's own.
        const BasicTestingSetup setup{CBaseChainParams::REGTEST};
        const std::string help{gArgs.GetHelpMessage()};
        for (const char* name : {"-opreturnindex", "-opreturnmaxsize=<n>", "-opreturnmempool", "-opreturnreindex"}) {
            QVERIFY2(help.find(std::string{"\n  "} + name + "\n") != std::string::npos, name);
        }
        for (const char* name : {"-fextindex", "-fextmaxsize", "-fextmempool", "-fextreindex"}) {
            QVERIFY2(help.find(std::string{"\n  "} + name) == std::string::npos, name);
        }
        // The help of -opreturnindex ends with the program's default and the option's second name.
        const size_t begin{help.find("\n  -opreturnindex\n")};
        QVERIFY(begin != std::string::npos);
        const QString index_help{QString::fromStdString(help.substr(begin, help.find("\n\n", begin + 1) - begin)).simplified()};
        QVERIFY2(index_help.endsWith(QString{gui_host ? "(default: 1; 0 with -disablewallet)" : "(default: 0)"} + ". -fextindex is another name for it"),
                 qPrintable(index_help));

        const char* argv[]{"ferrite-qt-fext", "-opreturnindex=0", "-fextmaxsize=2048", "-noopreturnreindex", "-nofextreindex"};
        std::string error;
        QVERIFY2(gArgs.ParseParameters(5, argv, error), error.c_str());
        // A second name works as the first.
        QVERIFY(gArgs.IsArgSet(opreturn::OptionAlias(opreturn::Option::MAX_SIZE)));
        // The GUI host gets the index's client also while the index is off; another program gets nothing then.
        NodeContext node;
        node.args = &gArgs;
        QVERIFY(opreturn::Construct(node));
        QCOMPARE(int(node.chain_clients.size()), gui_host ? 1 : 0);
        QCOMPARE(bool(opreturn::GetRecord()), gui_host);
        for (const auto& client : node.chain_clients) client->stop();
        node.chain_clients.clear();
        QVERIFY(!opreturn::GetRecord());
    }
}

//! At the hook after the node's base initialization the extension hands the index that init made the options the user
//! set and, where none is set, the choices the FEXT tab stored. A stored choice of another type counts as none; a
//! stored size limit that may not be set is ignored with a line in the log; an option value that may not be set stops
//! start-up at verify(), and the index is never loaded.
void FextHookTests::resolveAtH2()
{
    TestChain100Setup test;
    FextExtension extension;
    const std::string ignored{strprintf("%s the stored choice for -opreturnmaxsize is out of range and is ignored", opreturn::LOG_PREFIX)};
    struct Case {
        std::vector<std::string> command_line;
        QVariant record;   //!< stored as fext/record; invalid: none
        QVariant max_size; //!< stored as fext/maxSize; invalid: none
        bool kept;
        int explicit_options;
        int ignored_lines;
    };
    const QVariant none;
    for (const Case& c : std::vector<Case>{
             {{}, none, none, true, 0, 0},
             {{}, QVariant{false}, none, false, 0, 0},
             {{}, QVariant{QString{"false"}}, none, false, 0, 0},
             {{}, QVariant{true}, none, true, 0, 0},
             {{}, QVariant{QString{"true"}}, none, true, 0, 0},
             // An option set explicitly wins, under either name.
             {{"-opreturnindex=1"}, QVariant{false}, none, true, opreturn::EXPLICIT_RECORD, 0},
             {{"-fextindex=1"}, QVariant{QString{"false"}}, none, true, opreturn::EXPLICIT_RECORD, 0},
             {{"-noopreturnindex"}, QVariant{true}, none, false, opreturn::EXPLICIT_RECORD, 0},
             // A choice of another type, or other text, is none.
             {{}, QVariant{0}, none, true, 0, 0},
             {{}, QVariant{QString{"False"}}, none, true, 0, 0},
             // The size limit: one that may not be set, as a number or as its text, is ignored and logged; with the
             // option set, the stored one is not read; one that is not a whole number is none.
             {{}, none, QVariant{50}, true, 0, 1},
             {{}, none, QVariant{QString{"50"}}, true, 0, 1},
             {{}, none, QVariant{qulonglong{50}}, true, 0, 1},
             {{"-opreturnmaxsize=2048"}, none, QVariant{50}, true, opreturn::EXPLICIT_MAXSIZE, 0},
             {{}, none, QVariant{QString{"2048 MiB"}}, true, 0, 0},
             {{}, none, QVariant{2048.0}, true, 0, 0},
             {{}, none, QVariant{2048}, true, 0, 0},
         }) {
        const StoredChoicesScope stored{c.record, c.max_size};
        LogCapture log;
        HookNode host{c.command_line};
        extension.attachNode(host.node);
        QCOMPARE(int(host.node.chain_clients.size()), 1);
        QVERIFY(host.Start());
        const std::shared_ptr<interfaces::OpReturnRecord> record{opreturn::GetRecord()};
        QVERIFY(record);
        if (c.kept) {
            QVERIFY(WaitFor([&] { return Kept(record); }));
        } else {
            QVERIFY(record->getStatus().state == opreturn::State::OFF);
        }
        QCOMPARE(int(record->getStatus().explicit_options), c.explicit_options);
        QCOMPARE(log.count(ignored), c.ignored_lines);
    }

    // The choices as the extension reads them.
    {
        const StoredChoicesScope stored{QVariant{QString{"false"}}, QVariant{QString{"+4096"}}};
        const opreturn::StoredChoices choices{FextExtension::ReadStoredChoices(QSettings{})};
        QVERIFY(choices.record && !*choices.record);
        QVERIFY(choices.max_size_mib && *choices.max_size_mib == 4096);
    }
    for (const QVariant& max_size : {QVariant{std::numeric_limits<qulonglong>::max()}, QVariant{2048.0}, QVariant{QString{"2048 MiB"}}}) {
        const StoredChoicesScope stored{QVariant{1}, max_size};
        const opreturn::StoredChoices choices{FextExtension::ReadStoredChoices(QSettings{})};
        QVERIFY(!choices.record && !choices.max_size_mib);
    }

    // A value that may not be set stops start-up, with the error, also while the index is off; the index is never
    // loaded.
    for (const auto& c : std::vector<std::pair<std::vector<std::string>, std::string>>{
             {{"-opreturnmaxsize=50"}, "-opreturnmaxsize must be 0 (no limit) or from 100 to 4194304 MiB"},
             {{"-opreturnindex=0", "-opreturnmaxsize=50"}, "-opreturnmaxsize must be 0 (no limit) or from 100 to 4194304 MiB"},
             {{"-opreturnindex=1", "-fextindex=0"}, "-fextindex is another name for -opreturnindex, and the two are set to different values: remove -fextindex"},
         }) {
        const StoredChoicesScope stored{QVariant{true}, QVariant{2048}};
        HookNode host{c.first};
        LogCapture log;
        extension.attachNode(host.node);
        QCOMPARE(int(host.node.chain_clients.size()), 1);
        QVERIFY(!host.Start());
        QVERIFY(opreturn::GetRecord());
        QVERIFY(opreturn::GetRecord()->getStatus().state == opreturn::State::OFF);
        QCOMPARE(log.count("Error: " + c.second + "\n"), 1);
    }
}

//! Without a wallet the program has no FEXT tab: no FEXT page and no FEXT action. So the record is off whatever the
//! tab stored, unless its option is set.
void FextHookTests::noTabWithoutWallet()
{
    TestChain100Setup test;
    FextExtension extension;
    if (!SkipOnMacMinimal()) {
        const ExtensionScope scope{&extension};
        const WalletDisabled disabled;
        node().setContext(&test.m_node);
        BitcoinGUI& window{makeWindow()};
        QVERIFY(window.findChildren<FextPage*>().isEmpty());
        QVERIFY(!window.findChild<QAction*>("fextAction"));
    }
    for (const QVariant& stored_record : {QVariant{}, QVariant{true}}) {
        const StoredChoicesScope stored{stored_record, QVariant{}};
        HookNode host{{}, /*gui_host=*/true, /*disable_wallet=*/true};
        extension.attachNode(host.node);
        QVERIFY(host.Start());
        QVERIFY(opreturn::GetRecord());
        QVERIFY(opreturn::GetRecord()->getStatus().state == opreturn::State::OFF);
    }
    const StoredChoicesScope stored{QVariant{false}, QVariant{}};
    HookNode host{{"-opreturnindex=1"}, /*gui_host=*/true, /*disable_wallet=*/true};
    extension.attachNode(host.node);
    QVERIFY(host.Start());
    QVERIFY(WaitFor([] { return Kept(opreturn::GetRecord()); }));
}

//! A window made with the extension and never given the node has the FEXT tab with no index: its page says that
//! the record is opening, shows no rows and starts no thread, and the page goes cleanly. When the hook finds no
//! index, the program goes on without one, and the log says so.
void FextHookTests::pageWithoutRecord()
{
    if (SkipOnMacMinimal()) return;
    TestChain100Setup test;
    node().setContext(&test.m_node);
    FextExtension extension;
    const ExtensionScope scope{&extension};
    QVERIFY(WaitFor([] { return FextLoader::RunningThreads() == 0; }));
    BitcoinGUI& window{makeWindow()};
    QCOMPARE(Describe(window), FEXT_WINDOW);
    QVERIFY(!opreturn::GetRecord());
    FextPage* const page{window.findChild<FextPage*>()};
    QVERIFY(page);
    QVERIFY(!page->loaderRunning());
    QCOMPARE(page->messageModel()->rowCount(), 0);
    QCOMPARE(int(FextLoader::RunningThreads()), 0);
    bool opening{false};
    for (const FextBanner* banner : page->findChildren<FextBanner*>()) {
        if (banner->isVisibleTo(page)) opening = banner->text() == QString::fromUtf8("Opening the FEXT record\u2026");
    }
    QVERIFY(opening);
    // The node's base initialization gave no arguments, so init made no index.
    NodeContext node;
    LogCapture log;
    extension.attachNode(node);
    QVERIFY(node.chain_clients.empty());
    QVERIFY(!opreturn::GetRecord());
    QCOMPARE(log.count("FEXT: the OP_RETURN index could not be made\n"), 1);
    QCOMPARE(log.count("an unexpected error in the attachNode hook"), 0);
    QCOMPARE(Describe(window), FEXT_WINDOW);
    QVERIFY(!page->loaderRunning());
    // The page goes with nothing running; the window shows the wallet frame in its place.
    delete page;
    QCOMPARE(int(FextLoader::RunningThreads()), 0);
}

//! The index that init makes belongs to the node's chain client, not to the extension: when the extension goes
//! without aboutToQuit, as on GuiMain's early exits, the index runs on, and init's shutdown stops it through its
//! client. A page that goes without aboutToQuit while its loader is inside a read of the index lets go of
//! everything without waiting for the read; the loader thread ends when the read does.
void FextHookTests::destroyWithoutAboutToQuit()
{
    if (!SkipOnMacMinimal()) {
        const BasicTestingSetup setup{CBaseChainParams::REGTEST};
        QVERIFY(WaitFor([] { return FextLoader::RunningThreads() == 0; }));
        auto fake = std::make_shared<opreturn::test::FakeRecord>();
        fake->AddRow({0, 0}, opreturn::test::OneDataPush(std::vector<unsigned char>{'h', 'i'}), {});
        fake->Show({{0, 0}});
        std::atomic<bool> reading{false};
        std::atomic<bool> release{false};
        fake->BeforeRead([&](const opreturn::VisibilityRef&) {
            reading = true;
            while (!release) std::this_thread::sleep_for(std::chrono::milliseconds{1});
        });
        opreturn::SetRecord(fake);
        FextExtension extension;
        const ExtensionScope scope{&extension};
        BitcoinGUI& window{makeWindow()};
        NodeContext node;
        node.args = &gArgs;
        extension.attachNode(node);
        FextPage* const page{window.findChild<FextPage*>()};
        QVERIFY(page && page->loaderRunning());
        QVERIFY(WaitFor([&] { return reading.load(); }));
        delete page;
        QVERIFY(!release);
        QCOMPARE(int(fake->Listeners()), 0);
        QCOMPARE(int(FextLoader::RunningThreads()), 1);
        release = true;
        QVERIFY(WaitFor([] { return FextLoader::RunningThreads() == 0; }));
        opreturn::SetRecord(nullptr);
        QCOMPARE(int(fake.use_count()), 1);
    }
    TestChain100Setup test;
    HookNode host{{}};
    {
        auto extension = std::make_unique<FextExtension>();
        const ExtensionScope scope{extension.get()};
        extension->attachNode(host.node);
    }
    QVERIFY(host.Start());
    QVERIFY(WaitFor([] { return Kept(opreturn::GetRecord()); }));
    // It still follows the chain.
    const int height{WITH_LOCK(cs_main, return ::ChainActive().Height()) + 1};
    test.CreateAndProcessBlock({}, CScript() << OP_RETURN << std::vector<unsigned char>{'h', 'i'});
    SyncWithValidationInterfaceQueue();
    QVERIFY(WaitFor([height] {
        const std::shared_ptr<interfaces::OpReturnRecord> record{opreturn::GetRecord()};
        return record && record->getVisibility()->live_tip == height;
    }));
    opreturn::RowView row;
    QVERIFY(opreturn::GetRecord()->readRow({height, 0}, row, nullptr) == opreturn::ReadResult::FOUND);
    // Shutdown stops it and lets go of it.
    const std::weak_ptr<interfaces::OpReturnRecord> weak{opreturn::GetRecord()};
    for (const auto& client : host.node.chain_clients) {
        client->flush();
        client->stop();
    }
    QVERIFY(weak.lock()->getStatus().state == opreturn::State::STOPPED);
    host.Stop();
    QVERIFY(weak.expired());
}

//! The FEXT tab action is the fifth of the main window's tab actions, right of Transactions in their exclusive group
//! and on the toolbar; it is checkable, has Alt+5, and is enabled with no wallet loaded.
void FextHookTests::tabPlacement()
{
    if (SkipOnMacMinimal()) return;
    TestChain100Setup test;
    node().setContext(&test.m_node);
    FextExtension extension;
    const ExtensionScope scope{&extension};
    BitcoinGUI& window{makeWindow()};
    QAction* const action{window.findChild<QAction*>("fextAction")};
    QVERIFY(action);
    QCOMPARE(action->text(), QString{"FEXT"});
    QVERIFY(action->isCheckable());
    QCOMPARE(action->shortcut(), QKeySequence(Qt::ALT + Qt::Key_5));
    QVERIFY(action->isEnabled());
    QVERIFY(!action->statusTip().isEmpty());
    QCOMPARE(action->actionGroup()->actions().indexOf(action), 4);
    QVERIFY(action->actionGroup()->isExclusive());
    const QToolBar* const toolbar{window.findChild<QToolBar*>()};
    const QList<QAction*> on_toolbar{toolbar->actions()};
    QCOMPARE(on_toolbar.indexOf(action), on_toolbar.indexOf(action->actionGroup()->actions().at(3)) + 1);
}

//! Each tab action shows its page: the FEXT action the FEXT page, the others the wallet frame, through any order of
//! switches. The central widget is the extension's container, which holds the stack of the two pages; the main
//! window's sync overlay lies on the container, above both pages, also after many switches.
void FextHookTests::stackSwitching()
{
    if (SkipOnMacMinimal()) return;
    WalletFixture fixture(*this, {"w1"});
    FextExtension extension;
    const ExtensionScope scope{&extension};
    BitcoinGUI& window{makeWindow()};
    WalletFrame* const frame{window.findChild<WalletFrame*>()};
    frame->setClientModel(fixture.client_model.get());
    window.addWallet(fixture.wallet_models[0].get());
    window.resize(1000, 700);
    window.show();
    QWidget* const container{window.centralWidget()};
    QCOMPARE(container->objectName(), QString{"fextContainer"});
    QStackedWidget* const stack{container->findChild<QStackedWidget*>("fextStack")};
    QVERIFY(stack && stack->parentWidget() == container);
    FextPage* const page{stack->findChild<FextPage*>()};
    QVERIFY(page && page->parentWidget() == stack);
    QCOMPARE(frame->parentWidget(), stack);
    QActionGroup* const tabs{window.findChild<QAction*>("fextAction")->actionGroup()};
    const QList<QAction*> actions{tabs->actions()};
    QAction* const overview{actions.at(0)};
    QAction* const history{actions.at(3)};
    QAction* const fext{actions.at(4)};
    for (QAction* const action : {fext, overview, fext, history, fext, actions.at(1), actions.at(2), fext}) {
        action->trigger();
        QCOMPARE(stack->currentWidget(), action == fext ? static_cast<QWidget*>(page) : static_cast<QWidget*>(frame));
    }
    // The overlay shows above whichever page is current.
    ModalOverlay* const overlay{container->findChild<ModalOverlay*>()};
    QVERIFY(overlay);
    overlay->showHide(false, true);
    QVERIFY(WaitFor([&] {
        QCoreApplication::processEvents();
        const QWidget* const top{container->childAt(container->rect().center())};
        return top && (top == overlay || overlay->isAncestorOf(top));
    }));
    overlay->showHide(true, true);
    frame->setClientModel(nullptr);
    window.removeWallet(fixture.wallet_models[0].get());
    window.hide();
}

//! When the last wallet closes, the main window checks its Overview action, which it has just disabled; with the
//! FEXT page shown, the FEXT action is checked again and the page stays, since it needs no wallet.
void FextHookTests::lastWalletClosedKeepsFext()
{
    if (SkipOnMacMinimal()) return;
    WalletFixture fixture(*this, {"only"});
    FextExtension extension;
    const ExtensionScope scope{&extension};
    BitcoinGUI& window{makeWindow()};
    WalletFrame* const frame{window.findChild<WalletFrame*>()};
    frame->setClientModel(fixture.client_model.get());
    window.addWallet(fixture.wallet_models[0].get());
    QAction* const fext{window.findChild<QAction*>("fextAction")};
    QStackedWidget* const stack{window.findChild<QStackedWidget*>("fextStack")};
    FextPage* const page{stack->findChild<FextPage*>()};
    fext->trigger();
    QCOMPARE(stack->currentWidget(), static_cast<QWidget*>(page));
    window.removeWallet(fixture.wallet_models[0].get());
    QTest::qWait(50);
    QVERIFY(fext->isChecked());
    QCOMPARE(stack->currentWidget(), static_cast<QWidget*>(page));
    // With a wallet again, Overview shows the wallet frame as before.
    window.addWallet(fixture.wallet_models[0].get());
    fext->actionGroup()->actions().at(0)->trigger();
    QCOMPARE(stack->currentWidget(), static_cast<QWidget*>(frame));
    frame->setClientModel(nullptr);
    window.removeWallet(fixture.wallet_models[0].get());
}

//! With no wallet open, Overview still leads back from the FEXT page to the page where a wallet is created or opened:
//! in a new window, after the last wallet closed and after the sync overlay, which disables all the tabs, was hidden.
//! The tabs that need a wallet stay disabled.
void FextHookTests::overviewWithoutWallet()
{
    if (SkipOnMacMinimal()) return;
    WalletFixture fixture(*this, {"only"});
    FextExtension extension;
    const ExtensionScope scope{&extension};
    BitcoinGUI& window{makeWindow()};
    window.resize(1000, 700);
    window.show();
    WalletFrame* const frame{window.findChild<WalletFrame*>()};
    frame->setClientModel(fixture.client_model.get());
    QStackedWidget* const stack{window.findChild<QStackedWidget*>("fextStack")};
    FextPage* const page{stack->findChild<FextPage*>()};
    ModalOverlay* const overlay{window.findChild<ModalOverlay*>()};
    QAction* const fext{window.findChild<QAction*>("fextAction")};
    const QList<QAction*> actions{fext->actionGroup()->actions()};
    QAction* const overview{actions.at(0)};
    const auto check_way_back = [&] {
        QTest::qWait(50);
        QVERIFY(overview->isEnabled());
        for (const int needs_wallet : {1, 2, 3}) QVERIFY(!actions.at(needs_wallet)->isEnabled());
        fext->trigger();
        QCOMPARE(stack->currentWidget(), static_cast<QWidget*>(page));
        overview->trigger();
        QCOMPARE(stack->currentWidget(), static_cast<QWidget*>(frame));
        QVERIFY(overview->isChecked());
        QVERIFY(!fext->isChecked());
    };
    const auto check_overlay = [&] {
        overlay->showHide(false, true);
        QTest::qWait(50);
        for (QAction* const action : actions) QVERIFY(!action->isEnabled());
        overlay->showHide(true, true);
    };
    // A new window.
    check_way_back();
    check_overlay();
    check_way_back();
    // The last wallet closes, from its own page and from the FEXT page.
    for (const bool from_fext : {false, true}) {
        window.addWallet(fixture.wallet_models[0].get());
        QTest::qWait(50);
        for (QAction* const action : actions) QVERIFY(action->isEnabled());
        if (from_fext) fext->trigger();
        window.removeWallet(fixture.wallet_models[0].get());
        QTest::qWait(50);
        QCOMPARE(stack->currentWidget(), from_fext ? static_cast<QWidget*>(page) : static_cast<QWidget*>(frame));
        check_way_back();
    }
    // A wallet opens and closes while the overlay shows.
    overlay->showHide(false, true);
    window.addWallet(fixture.wallet_models[0].get());
    QTest::qWait(50);
    window.removeWallet(fixture.wallet_models[0].get());
    QTest::qWait(50);
    for (QAction* const action : actions) QVERIFY(!action->isEnabled());
    overlay->showHide(true, true);
    check_way_back();
    frame->setClientModel(nullptr);
    window.hide();
}

//! When the page's constructor throws inside wrapCentralWidget, the hook undoes what it made: no container, stack or
//! page is left anywhere, and the window is ferrite-qt's, with the wallet frame in the middle, and works as that
//! (a wallet is added and every tab is chosen). A window made later, without the fault, gets its tab.
void FextHookTests::containerUndo()
{
    if (SkipOnMacMinimal()) return;
    WalletFixture fixture(*this, {"only"});
    LogCapture log;
    FextExtension extension;
    const ExtensionScope scope{&extension};
    fext::TestFaultRef() = fext::TestFault::PAGE_CONSTRUCTED;
    BitcoinGUI* window{nullptr};
    try {
        window = &makeWindow();
    } catch (...) {
    }
    fext::TestFaultRef() = fext::TestFault::NONE;
    QVERIFY(window);
    QCOMPARE(log.count("FEXT: an unexpected error in the wrapCentralWidget hook was caught\n"), 1);
    // Of the windows that the earlier cases made only the FEXT ones hold such widgets.
    QStringList loose;
    for (const QWidget* widget : QApplication::allWidgets()) {
        const QString name{widget->objectName()};
        const bool fext{name == "fextContainer" || name == "fextStack" || name == "fextPage"};
        if (fext && (widget->window() == window || !qobject_cast<const BitcoinGUI*>(widget->window()))) loose << name;
    }
    QCOMPARE(loose, QStringList{});
    WalletFrame* const frame{window->findChild<WalletFrame*>()};
    QVERIFY(frame);
    QCOMPARE(window->centralWidget(), static_cast<QWidget*>(frame));
    QCOMPARE(Describe(*window), PLAIN_WINDOW);
    bool wallet_added{false};
    const AtExit undo{[&] {
        if (wallet_added) window->removeWallet(fixture.wallet_models[0].get());
        frame->setClientModel(nullptr);
        window->hide();
    }};
    frame->setClientModel(fixture.client_model.get());
    window->addWallet(fixture.wallet_models[0].get());
    wallet_added = true;
    window->show();
    QCoreApplication::processEvents();
    for (QAction* action : window->findChildren<QActionGroup*>().first()->actions()) {
        action->trigger();
        QCoreApplication::processEvents();
        QVERIFY(action->isChecked());
    }
    QCOMPARE(window->windowTitle(), Title("Ferrite Core FEXT", "only"));
    // Only the window that was made under the fault is without the tab.
    BitcoinGUI& second{makeWindow()};
    QCOMPARE(Describe(second), FEXT_WINDOW);
    QCOMPARE(second.findChildren<FextPage*>().size(), 1);
    QCOMPARE(log.count("an unexpected error in the"), 1);
}

//! The Burned column writes amounts in the display unit of the GUI's options while a wallet is loaded, follows a
//! change of the unit (the view is told), and uses the default unit again once no wallet is.
void FextHookTests::burnedFollowsTheDisplayUnit()
{
    if (SkipOnMacMinimal()) return;
    WalletFixture fixture(*this, {"only"});
    OptionsModel& options{fixture.options_model};
    const QVariant unit_before{options.getDisplayUnit()};
    auto fake = std::make_shared<opreturn::test::FakeRecord>();
    opreturn::RowView burning;
    burning.key = {0, 0};
    burning.value = 123456;
    const std::vector<unsigned char> script{opreturn::test::OneDataPush(std::vector<unsigned char>{'h', 'i'})};
    const opreturn::ParsedScript parsed{opreturn::ParseOpReturn(script, opreturn::PARSE_FACTS)};
    burning.flags = parsed.flags;
    burning.data_size = uint32_t(parsed.data_size);
    fake->AddView(burning, script);
    fake->Show({{0, 0}});
    opreturn::SetRecord(fake);
    const AtExit forget{[&] {
        opreturn::SetRecord(nullptr);
        options.setDisplayUnit(unit_before);
    }};
    FextExtension extension;
    const ExtensionScope scope{&extension};
    BitcoinGUI& window{makeWindow()};
    NodeContext node;
    node.args = &gArgs;
    extension.attachNode(node);
    FextPage* const page{window.findChild<FextPage*>()};
    QVERIFY(page);
    FextMessageModel& model{*page->messageModel()};
    const fexttest::ModelMirror mirror{model};
    const auto burned = [&model] { return model.index(0, FextMessageModel::BURNED_COLUMN).data().toString(); };
    WalletFrame* const frame{window.findChild<WalletFrame*>()};
    bool wallet_added{false};
    const AtExit undo{[&] {
        if (wallet_added) window.removeWallet(fixture.wallet_models[0].get());
        frame->setClientModel(nullptr);
        window.hide();
        page->shutdown();
    }};
    options.setDisplayUnit(BitcoinUnits::mBTC);
    frame->setClientModel(fixture.client_model.get());
    window.addWallet(fixture.wallet_models[0].get());
    wallet_added = true;
    window.resize(1000, 700);
    window.show();
    window.findChild<QAction*>("fextAction")->trigger();
    QVERIFY(WaitFor([&] {
        QCoreApplication::processEvents();
        return !burned().isEmpty();
    }));
    QCOMPARE(burned(), BitcoinUnits::formatWithUnit(BitcoinUnits::mBTC, 123456));
    QCOMPARE(mirror.difference(), QString{});
    options.setDisplayUnit(BitcoinUnits::SAT);
    QCoreApplication::processEvents();
    QCOMPARE(burned(), BitcoinUnits::formatWithUnit(BitcoinUnits::SAT, 123456));
    QCOMPARE(mirror.difference(), QString{});
    // The tab stays when the last wallet goes; the default unit again.
    window.removeWallet(fixture.wallet_models[0].get());
    wallet_added = false;
    QCoreApplication::processEvents();
    QCOMPARE(burned(), BitcoinUnits::formatWithUnit(fext::DefaultUnit(), 123456));
    QCOMPARE(mirror.difference(), QString{});
    // A change of the unit while no wallet is loaded leaves the default unit.
    options.setDisplayUnit(BitcoinUnits::uBTC);
    QCoreApplication::processEvents();
    QCOMPARE(burned(), BitcoinUnits::formatWithUnit(fext::DefaultUnit(), 123456));
}

//! The options the program was started with reach the window's page through attachNode: -blocksonly and the rebuild
//! option bring their banners, and the history dialog names the option of the unconfirmed list under its switch. The
//! page of a window made after attachNode gets them too.
void FextHookTests::startOptionsReachThePage()
{
    if (SkipOnMacMinimal()) return;
    TestChain100Setup test;
    node().setContext(&test.m_node);
    auto fake = std::make_shared<opreturn::test::FakeRecord>();
    fake->Show({});
    // The index started with these options set (getStatus says which were set, under either name).
    fake->EditStatus([](opreturn::RecordStatus& status) {
        status.node_known = true;
        status.explicit_options = opreturn::EXPLICIT_REINDEX | opreturn::EXPLICIT_MEMPOOL;
    });
    opreturn::SetRecord(fake);
    FextExtension extension;
    const ExtensionScope scope{&extension};
    BitcoinGUI& window{makeWindow()};
    FextPage* const page{window.findChild<FextPage*>()};
    QVERIFY(page);
    const AtExit undo{[&] {
        page->shutdown();
        opreturn::SetRecord(nullptr);
    }};
    ArgsManager args;
    args.ForceSetArg("-blocksonly", "1");
    args.ForceSetArg(opreturn::OptionName(opreturn::Option::REINDEX), "1");
    args.ForceSetArg(opreturn::OptionName(opreturn::Option::MEMPOOL), "0");
    NodeContext node_context;
    node_context.args = &args;
    extension.attachNode(node_context);
    FextBannerArea* const banners{page->findChild<FextBannerArea*>()};
    QVERIFY(banners);
    QVERIFY(fexttest::WaitFor([&] {
        const std::vector<fext::BannerId> shown{banners->shownBanners()};
        return std::count(shown.begin(), shown.end(), fext::BannerId::BLOCKS_ONLY) == 1 && std::count(shown.begin(), shown.end(), fext::BannerId::REINDEX_SET) == 1;
    }));
    page->openHistory();
    FextHistoryDialog* const dialog{page->findChild<FextHistoryDialog*>()};
    QVERIFY(dialog);
    QLabel* const note{dialog->findChild<QLabel*>("mempoolNote")};
    QVERIFY(note && !note->isHidden());
    QCOMPARE(note->text(), QStringLiteral("Set by -opreturnmempool=0 (in ferrite.conf or on the command line). Your choice here lasts until the program restarts."));
    delete dialog;
    // The page of a window made after attachNode gets them at once (the program makes its window before).
    BitcoinGUI& later_window{makeWindow()};
    FextPage* const later{later_window.findChild<FextPage*>()};
    QVERIFY(later && later != page);
    const AtExit undo_later{[&] { later->shutdown(); }};
    FextBannerArea* const later_banners{later->findChild<FextBannerArea*>()};
    QVERIFY(later_banners);
    QVERIFY(fexttest::WaitFor([&] {
        const std::vector<fext::BannerId> shown{later_banners->shownBanners()};
        return std::count(shown.begin(), shown.end(), fext::BannerId::BLOCKS_ONLY) == 1 && std::count(shown.begin(), shown.end(), fext::BannerId::REINDEX_SET) == 1;
    }));
}

/**
 * With a real index, no wallet loaded, and a helper thread holding the node's main lock (cs_main) for two seconds,
 * the FEXT page is shown, scrolled, resized, left and shown again, and takes the index's notifications, while a
 * 10 ms timer measures how late the event loop turns. Had any of these paths of the GUI thread waited for cs_main,
 * the timer would be late by most of the two seconds. What it proves: the paths driven here do not wait for cs_main
 * (the loader thread may; it is not the GUI thread). It does not prove it for paths not driven.
 */
void FextHookTests::guiNeverWaitsForCsMain()
{
    if (SkipOnMacMinimal()) return;
    TestChain100Setup test;
    node().setContext(&test.m_node);
    HookNode host{{}};
    FextExtension extension;
    const ExtensionScope scope{&extension};
    BitcoinGUI& window{makeWindow()};
    extension.attachNode(host.node);
    QVERIFY(host.Start());
    QVERIFY(WaitFor([] { return Kept(opreturn::GetRecord()); }));
    for (int i = 0; i < 40; ++i) {
        test.CreateAndProcessBlock({}, CScript() << OP_RETURN << std::vector<unsigned char>{'m', 's', 'g', uint8_t('a' + i % 26)});
    }
    SyncWithValidationInterfaceQueue();
    FextPage* const page{window.findChild<FextPage*>()};
    QVERIFY(page);
    window.resize(1000, 700);
    window.show();
    window.findChild<QAction*>("fextAction")->trigger();
    // The index keeps notifying while it reads (or waits to read) older blocks, so the page is not idle: it is
    // enough that the rows are there.
    QVERIFY(WaitFor([&] {
        QCoreApplication::processEvents();
        return page->messageModel()->rowCount() >= 40;
    }));

    std::atomic<bool> held{false};
    std::thread holder([&held] {
        LOCK(cs_main);
        held = true;
        std::this_thread::sleep_for(std::chrono::seconds{2});
    });
    while (!held) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    QElapsedTimer clock;
    clock.start();
    qint64 last_tick{0};
    qint64 latest{0};
    QTimer ticker;
    QObject::connect(&ticker, &QTimer::timeout, [&] {
        const qint64 now{clock.elapsed()};
        latest = std::max(latest, now - last_tick);
        last_tick = now;
    });
    ticker.start(10);
    FextTableView* const view{page->tableView()};
    QAction* const overview{window.findChild<QAction*>("fextAction")->actionGroup()->actions().at(0)};
    int step{0};
    while (clock.elapsed() < 1800) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        switch (step++ % 5) {
        case 0:
            view->verticalScrollBar()->setValue(0);
            break;
        case 1:
            view->verticalScrollBar()->setValue(view->verticalScrollBar()->maximum());
            break;
        case 2:
            window.resize(900 + step % 200, 700);
            break;
        case 3:
            overview->trigger();
            break;
        case 4:
            window.findChild<QAction*>("fextAction")->trigger();
            break;
        }
        view->viewport()->repaint();
    }
    ticker.stop();
    holder.join();
    QVERIFY2(step > 50, qPrintable(QString::number(step)));
    // Late by most of the two-second hold if anything waited for cs_main. The bound is not the 100 ms that a turn
    // of the GUI thread should stay under: a loaded machine (a sanitizer build, many test programs side by side)
    // can be a few hundred ms late without any wait for the lock, and 500 ms still tells the two apart.
    QVERIFY2(latest < 500, qPrintable(QString("the event loop was %1 ms late").arg(latest)));
    window.hide();
    page->shutdown();
}

//! As the index's GUI host the program gets the index's client from init also while the index is off, so that the tab
//! can switch it on, and its hook hands that index the options; a program that is not the GUI host gets nothing while
//! the index is off, and the index with its client when the option is set.
void FextHookTests::recordConstructedForGuiHost()
{
    TestChain100Setup test;
    FextExtension extension;
    {
        HookNode host{{"-opreturnindex=0"}};
        QCOMPARE(int(host.node.chain_clients.size()), 1);
        const std::shared_ptr<interfaces::OpReturnRecord> record{opreturn::GetRecord()};
        QVERIFY(record);
        QCOMPARE(int(record->getStatus().explicit_options), 0);
        extension.attachNode(host.node);
        QCOMPARE(int(host.node.chain_clients.size()), 1);
        QCOMPARE(int(record->getStatus().explicit_options), int(opreturn::EXPLICIT_RECORD));
        QVERIFY(host.Start());
        QVERIFY(record->getStatus().state == opreturn::State::OFF);
        record->setRecordEnabled(true);
        QVERIFY(WaitFor([&] { return Kept(record); }));
    }
    {
        HookNode host{{"-opreturnindex=0"}, /*gui_host=*/false};
        QVERIFY(host.node.chain_clients.empty());
        QVERIFY(!opreturn::GetRecord());
    }
    HookNode host{{"-opreturnindex=1"}, /*gui_host=*/false};
    QCOMPARE(int(host.node.chain_clients.size()), 1);
    QVERIFY(host.Start());
    QVERIFY(WaitFor([] { return Kept(opreturn::GetRecord()); }));
}

//! ferrite-qt-fext's main window shows the Overview page of ferrite-qt: for a wallet with private keys and
//! watch-only funds, one column and the line under Total that says the watch-only balances are hidden, until "Show
//! watch-only balances separately" is turned on (it is off on a first start); privacy mode hides the line.
void FextHookTests::watchOnlyBalances()
{
    if (SkipOnMacMinimal()) return;
    const QString key{"fShowWatchOnlyBalances"};
    QSettings{}.remove(key);
    TestChain100Setup test;
    CKey watched_key;
    watched_key.MakeNewKey(true);
    const CScript watched_script{GetScriptForDestination(PKHash(watched_key.GetPubKey()))};
    // The first of these coinbases is mature, the others are not.
    for (int i = 0; i <= COINBASE_MATURITY; ++i) {
        test.CreateAndProcessBlock({}, watched_script);
    }
    node().setContext(&test.m_node);
    OptionsModel options_model;
    QVERIFY(QSettings{}.contains(key));
    QCOMPARE(QSettings{}.value(key).toBool(), false);
    ClientModel client_model{node(), &options_model};
    const std::shared_ptr<CWallet> wallet{MakeWallet(test, "watching", {watched_script})};
    AddWallet(wallet);
    WalletModel wallet_model{interfaces::MakeWallet(wallet), client_model, platformStyle()};
    RemoveWallet(wallet, nullopt);
    const interfaces::WalletBalances balances{wallet_model.wallet().getBalances()};
    QVERIFY(balances.watch_only_balance > 0 && balances.immature_watch_only_balance > 0);

    FextExtension extension;
    const ExtensionScope scope{&extension};
    BitcoinGUI& window{makeWindow()};
    WalletFrame* frame{window.findChild<WalletFrame*>()};
    frame->setClientModel(&client_model);
    window.addWallet(&wallet_model);
    QCOMPARE(window.windowTitle(), Title("Ferrite Core FEXT", "watching"));
    const OverviewPage* page{window.findChild<OverviewPage*>()};
    QVERIFY(page);
    const QStringList column{"labelSpendable", "labelWatchonly", "labelWatchAvailable", "labelWatchPending",
                             "labelWatchImmature", "labelWatchTotal", "lineWatchBalance"};
    const auto shown = [page](const QString& name) { return page->findChild<QWidget*>(name)->isVisibleTo(page); };
    const auto shown_column = [&] {
        QStringList shown_widgets;
        for (const QString& name : column) {
            if (shown(name)) shown_widgets << name;
        }
        return shown_widgets;
    };
    QCOMPARE(shown_column(), QStringList{});
    QVERIFY(shown("labelWatchHidden"));

    for (const bool show : {true, false}) {
        QVERIFY(options_model.setData(options_model.index(OptionsModel::ShowWatchOnlyBalances), show));
        QCOMPARE(shown_column(), show ? column : QStringList{});
        QCOMPARE(shown("labelWatchHidden"), !show);
        QCOMPARE(QSettings{}.value(key).toBool(), show);
    }

    // Settings > Mask values.
    QAction* mask_values{nullptr};
    for (QAction* action : window.findChildren<QAction*>()) {
        if (action->text() == "&Mask values") mask_values = action;
    }
    QVERIFY(mask_values);
    mask_values->setChecked(true);
    QVERIFY(!shown("labelWatchHidden"));
    mask_values->setChecked(false);
    QVERIFY(shown("labelWatchHidden"));

    // The window outlives the models.
    window.removeWallet(&wallet_model);
    frame->setClientModel(nullptr);
    QSettings{}.remove(key);
}

//! The FEXT tab action shows the page's number of new messages in its text ("FEXT (3)", "FEXT (99+)", "FEXT (12+)"
//! when the count may be short, "FEXT (+)" when only messages that could not be counted came), and its toolbar button
//! tells a screen reader "FEXT, 3 new messages"; with none, both say "FEXT". The shortcut stays. The count runs from the start of the program: a block's new message reaches the
//! button of a window whose FEXT tab was never opened.
void FextHookTests::unreadOnTheButton()
{
    if (SkipOnMacMinimal()) return;
    TestChain100Setup test;
    node().setContext(&test.m_node);
    auto fake = std::make_shared<opreturn::test::FakeRecord>();
    fexttest::AddMessageRun(*fake, 0, 9);
    fake->Show({{0, 9}});
    fake->SetMempool(true);
    opreturn::SetRecord(fake);
    FextExtension extension;
    const ExtensionScope scope{&extension};
    BitcoinGUI& window{makeWindow()};
    QAction* const action{window.findChild<QAction*>("fextAction")};
    FextPage* const page{window.findChild<FextPage*>()};
    QVERIFY(action && page);
    QToolButton* const button{qobject_cast<QToolButton*>(window.findChild<QToolBar*>()->widgetForAction(action))};
    QVERIFY(button);
    const AtExit undo{[&] {
        window.hide();
        page->shutdown();
        opreturn::SetRecord(nullptr);
    }};
    // As GuiMain: the window shows, and the node's base initialization gives the page the index.
    window.show();
    NodeContext node_context;
    node_context.args = &gArgs;
    extension.attachNode(node_context);
    FextMessageModel& model{*page->messageModel()};
    QVERIFY(fexttest::WaitFor([&] { return model.rowCount() == 10 && model.settled(); }));
    QVERIFY(!page->isVisible());
    QCOMPARE(action->text(), QStringLiteral("FEXT"));
    // An unconfirmed message, the first news after the start; then a block's.
    fake->PutUnconfirmed(fexttest::Unconfirmed(500, "new"));
    fake->PublishMempool();
    QVERIFY(fexttest::WaitFor([&] { return action->text() == QStringLiteral("FEXT (1)"); }));
    QCOMPARE(button->accessibleName(), QStringLiteral("FEXT, 1 new message"));
    fexttest::AddMessage(*fake, 10, 0, "new", 11);
    fake->Show({{0, 10}});
    fake->Notify(fexttest::Change(opreturn::RecordChange::ROWS_ADDED | opreturn::RecordChange::STATUS, {10, 10}));
    QVERIFY(fexttest::WaitFor([&] { return action->text() == QStringLiteral("FEXT (2)"); }));
    QCOMPARE(button->accessibleName(), QStringLiteral("FEXT, 2 new messages"));
    // The tab opened: no number.
    action->trigger();
    QVERIFY(fexttest::WaitFor([&] { return action->text() == QStringLiteral("FEXT"); }));
    QVERIFY(page->isVisible());

    // Each form of the number.
    struct Case {
        int count;
        bool cut;
        QString text;
        QString name;
    };
    for (const Case& c : std::vector<Case>{{3, false, "FEXT (3)", "FEXT, 3 new messages"},
                                           {1, false, "FEXT (1)", "FEXT, 1 new message"},
                                           {1, true, "FEXT (1+)", "FEXT, 1+ new messages"},
                                           {12, true, "FEXT (12+)", "FEXT, 12+ new messages"},
                                           {0, true, "FEXT (+)", "FEXT, there may be new messages"},
                                           {FextUnreadCount::MAX_COUNT, false, "FEXT (99+)", "FEXT, 99+ new messages"},
                                           {FextUnreadCount::MAX_COUNT, true, "FEXT (99+)", "FEXT, 99+ new messages"},
                                           {0, false, "FEXT", "FEXT"}}) {
        QVERIFY(QMetaObject::invokeMethod(page, "unreadChanged", Qt::DirectConnection, Q_ARG(int, c.count), Q_ARG(bool, c.cut)));
        QCOMPARE(action->text(), c.text);
        QCOMPARE(button->accessibleName(), c.name);
        QCOMPARE(action->shortcut(), QKeySequence(Qt::ALT + Qt::Key_5));
    }
}

//! Options > Reset (OptionsModel::Reset) clears the FEXT tab's settings with every other GUI setting, and a page made
//! afterwards has the defaults: the table, the count of new messages on, following new messages, the introduction,
//! and no stored choice for the index.
void FextHookTests::resetClearsFextKeys()
{
    // The reset keeps a copy of the settings in the data directory: the testing setup's own.
    const BasicTestingSetup setup{CBaseChainParams::REGTEST};
    {
        QSettings settings;
        settings.setValue("fext/view", "cards");
        settings.setValue("fext/showUnread", false);
        settings.setValue("fext/followNewest", false);
        settings.setValue("fext/introShown", true);
        settings.setValue("fext/record", false);
        settings.setValue("fext/mempool", false);
        settings.setValue("fext/maxSize", 2048);
    }
    {
        OptionsModel options;
        options.Reset();
    }
    for (const QString& key : QSettings().allKeys()) QVERIFY2(!key.startsWith("fext/"), qPrintable(key));
    FextPage page;
    QVERIFY(page.view() == fext::ListView::TABLE);
    QVERIFY(page.settings().show_unread && page.settings().follow_newest && !page.settings().intro_shown);
    const opreturn::StoredChoices stored{FextExtension::ReadStoredChoices(QSettings{})};
    QVERIFY(!stored.record && !stored.mempool && !stored.max_size_mib);
    // The reset marks itself; the plain program reads that at its next start.
    QSettings().remove("fReset");
    QSettings().remove("strDataDir");
}

int GuiMainReportingAttachNode(int argc, char* argv[], const char* settings_dir)
{
    // GuiMain's settings go to the test's directory, not to the user's settings.
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, QString::fromLocal8Bit(settings_dir));
    static AttachNodeReporter reporter;
    g_gui_extension = &reporter;
    // As ferrite-qt-fext's main.
    opreturn::SetGuiHost();
    return GuiMain(argc, argv);
}
