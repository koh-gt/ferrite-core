// Copyright (c) 2015-2020 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/test/wallettests.h>
#include <qt/test/util.h>

#include <interfaces/chain.h>
#include <interfaces/node.h>
#include <qt/bitcoinamountfield.h>
#include <qt/clientmodel.h>
#include <qt/optionsdialog.h>
#include <qt/optionsmodel.h>
#include <qt/platformstyle.h>
#include <qt/psbtoperationsdialog.h>
#include <qt/qvalidatedlineedit.h>
#include <qt/sendcoinsdialog.h>
#include <qt/sendcoinsentry.h>
#include <qt/transactionfilterproxy.h>
#include <qt/transactiontablemodel.h>
#include <qt/transactionview.h>
#include <qt/walletcontroller.h>
#include <qt/walletmodel.h>
#include <mw/models/wallet/StealthAddress.h>
#include <mw/models/crypto/PublicKey.h>
#include <qt/walletmodeltransaction.h>
#include <qt/walletview.h>
#include <chainparams.h>
#include <consensus/consensus.h>
#include <key_io.h>
#include <outputtype.h>
#include <psbt.h>
#include <script/standard.h>
#include <test/util/setup_common.h>
#include <util/strencodings.h>
#include <validation.h>
#include <wallet/coincontrol.h>
#include <wallet/txrecord.h>
#include <wallet/wallet.h>
#include <qt/overviewpage.h>
#include <qt/receivecoinsdialog.h>
#include <qt/recentrequeststablemodel.h>
#include <qt/receiverequestdialog.h>

#include <algorithm>
#include <chrono>
#include <future>
#include <memory>
#include <set>
#include <thread>
#include <utility>

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDataWidgetMapper>
#include <QDir>
#include <QLocale>
#include <QMessageBox>
#include <QPointer>
#include <QProgressDialog>
#include <QTableView>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSemaphore>
#include <QThread>
#include <QTimer>
#include <QTranslator>
#include <QVBoxLayout>
#include <QTextEdit>
#include <QListView>
#include <QDialogButtonBox>

namespace
{
//! Press "Yes" or "Cancel" buttons in modal send confirmation dialog.
void ConfirmSend(QString* text = nullptr, bool cancel = false)
{
    QTimer::singleShot(0, [text, cancel]() {
        for (QWidget* widget : QApplication::topLevelWidgets()) {
            if (widget->inherits("SendConfirmationDialog")) {
                SendConfirmationDialog* dialog = qobject_cast<SendConfirmationDialog*>(widget);
                if (text) *text = dialog->text();
                QAbstractButton* button = dialog->button(cancel ? QMessageBox::Cancel : QMessageBox::Yes);
                button->setEnabled(true);
                button->click();
            }
        }
    });
}

//! While it lives, takes every message box with this text off the screen as soon as it is there, without an answer: as
//! when the program ends while the box is open.
class LeaveUnanswered
{
public:
    explicit LeaveUnanswered(const QString& text)
    {
        QObject::connect(&m_timer, &QTimer::timeout, [this, text] {
            for (QWidget* widget : QApplication::topLevelWidgets()) {
                QMessageBox* const box{qobject_cast<QMessageBox*>(widget)};
                if (!box || !box->isVisible() || !(box->text() + box->informativeText()).contains(text)) continue;
                ++m_times;
                box->hide();
            }
        });
        m_timer.start(1);
    }
    int times() const { return m_times; }

private:
    QTimer m_timer;
    int m_times{0};
};

//! Send coins to address and return txid.
uint256 SendCoins(CWallet& wallet, SendCoinsDialog& sendCoinsDialog, const CTxDestination& address, CAmount amount, bool rbf)
{
    QVBoxLayout* entries = sendCoinsDialog.findChild<QVBoxLayout*>("entries");
    SendCoinsEntry* entry = qobject_cast<SendCoinsEntry*>(entries->itemAt(0)->widget());
    entry->findChild<QValidatedLineEdit*>("payTo")->setText(QString::fromStdString(EncodeDestination(address)));
    entry->findChild<BitcoinAmountField*>("payAmount")->setValue(amount);
    /* Litecon: Disabled RBF UI
    sendCoinsDialog.findChild<QFrame*>("frameFee")
        ->findChild<QFrame*>("frameFeeSelection")
        ->findChild<QCheckBox*>("optInRBF")
        ->setCheckState(rbf ? Qt::Checked : Qt::Unchecked);
    */
    uint256 txid;
    boost::signals2::scoped_connection c(wallet.NotifyTransactionChanged.connect([&txid](CWallet*, const uint256& hash, ChangeType status) {
        if (status == CT_NEW) txid = hash;
    }));
    ConfirmSend();
    bool invoked = QMetaObject::invokeMethod(&sendCoinsDialog, "on_sendButton_clicked");
    assert(invoked);
    return txid;
}

//! Find index of txid in transaction list.
QModelIndex FindTx(const QAbstractItemModel& model, const uint256& txid)
{
    QString hash = QString::fromStdString(txid.ToString());
    int rows = model.rowCount({});
    for (int row = 0; row < rows; ++row) {
        QModelIndex index = model.index(row, 0, {});
        if (model.data(index, TransactionTableModel::TxHashRole) == hash) {
            return index;
        }
    }
    return {};
}

//! Find every row of txid in transaction list, in the list's order.
std::vector<QModelIndex> FindTxRows(const QAbstractItemModel& model, const uint256& txid)
{
    std::vector<QModelIndex> found;
    QString hash = QString::fromStdString(txid.ToString());
    for (int row = 0; row < model.rowCount({}); ++row) {
        QModelIndex index = model.index(row, 0, {});
        if (model.data(index, TransactionTableModel::TxHashRole) == hash) {
            found.push_back(index);
        }
    }
    return found;
}

//! Pay amount (by default nothing) to each of the scripts, the fee coming from
//! the wallet, with the transaction's comments in value_map, and let the
//! transaction list take in the transaction.
CTransactionRef PayToScripts(WalletModel& walletModel, const std::vector<CScript>& scripts, CAmount amount = 0, const interfaces::WalletValueMap& value_map = {})
{
    std::vector<CRecipient> recipients;
    for (const CScript& script : scripts) {
        recipients.push_back({DestinationAddr{script}, amount, false /* subtract fee from amount */});
    }
    CCoinControl coin_control;
    int change_pos = -1;
    CAmount fee;
    bilingual_str error;
    CTransactionRef tx = walletModel.wallet().createTransaction(recipients, coin_control, true /* sign */, change_pos, fee, error);
    if (tx) {
        walletModel.wallet().commitTransaction(tx, value_map, {} /* order_form */, {} /* reserved_keys */);
        // The list learns of the transaction through a queued call.
        QCoreApplication::processEvents();
    }
    return tx;
}

//! Invoke bumpfee on txid and check results.
/* Ferrite: Disable RBF
void BumpFee(TransactionView& view, const uint256& txid, bool expectDisabled, std::string expectError, bool cancel)
{
    QTableView* table = view.findChild<QTableView*>("transactionView");
    QModelIndex index = FindTx(*table->selectionModel()->model(), txid);
    QVERIFY2(index.isValid(), "Could not find BumpFee txid");

    // Select row in table, invoke context menu, and make sure bumpfee action is
    // enabled or disabled as expected.
    QAction* action = view.findChild<QAction*>("bumpFeeAction");
    table->selectionModel()->select(index, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    action->setEnabled(expectDisabled);
    table->customContextMenuRequested({});
    QCOMPARE(action->isEnabled(), !expectDisabled);

    action->setEnabled(true);
    QString text;
    if (expectError.empty()) {
        ConfirmSend(&text, cancel);
    } else {
        ConfirmMessage(&text);
    }
    action->trigger();
    QVERIFY(text.indexOf(QString::fromStdString(expectError)) != -1);
}
*/

//! Simple qt wallet tests.
//
// Test widgets can be debugged interactively calling show() on them and
// manually running the event loop, e.g.:
//
//     sendCoinsDialog.show();
//     QEventLoop().exec();
//
// This also requires overriding the default minimal Qt platform:
//
//     QT_QPA_PLATFORM=xcb     src/qt/test/test_bitcoin-qt  # Linux
//     QT_QPA_PLATFORM=windows src/qt/test/test_bitcoin-qt  # Windows
//     QT_QPA_PLATFORM=cocoa   src/qt/test/test_bitcoin-qt  # macOS
void TestGUI(interfaces::Node& node)
{
    // Set up wallet and chain with 15 blocks (5 mature blocks for spending):
    // TestChain100Setup makes COINBASE_MATURITY (10) blocks.
    TestChain100Setup test;
    for (int i = 0; i < 5; ++i) {
        test.CreateAndProcessBlock({}, GetScriptForRawPubKey(test.coinbaseKey.GetPubKey()));
    }
    node.setContext(&test.m_node);
    std::shared_ptr<CWallet> wallet = std::make_shared<CWallet>(node.context()->chain.get(), "", CreateMockWalletDatabase());
    bool firstRun;
    wallet->LoadWallet(firstRun);
    {
        auto spk_man = wallet->GetOrCreateLegacyScriptPubKeyMan();
        LOCK2(wallet->cs_wallet, spk_man->cs_KeyStore);
        wallet->SetAddressBook(GetDestinationForKey(test.coinbaseKey.GetPubKey(), wallet->m_default_address_type, spk_man->GetScanSecret()), "", "receive");
        spk_man->AddKeyPubKey(test.coinbaseKey, test.coinbaseKey.GetPubKey());
        wallet->SetLastBlockProcessed(15, ::ChainActive().Tip()->GetBlockHash());
    }
    {
        WalletRescanReserver reserver(*wallet);
        reserver.reserve();
        CWallet::ScanResult result = wallet->ScanForWalletTransactions(Params().GetConsensus().hashGenesisBlock, 0 /* block height */, {} /* max height */, reserver, true /* fUpdate */);
        QCOMPARE(result.status, CWallet::ScanResult::SUCCESS);
        QCOMPARE(result.last_scanned_block, ::ChainActive().Tip()->GetBlockHash());
        QVERIFY(result.last_failed_block.IsNull());
    }
    wallet->SetBroadcastTransactions(true);

    // Create widgets for sending coins and listing transactions.
    std::unique_ptr<const PlatformStyle> platformStyle(PlatformStyle::instantiate("other"));
    SendCoinsDialog sendCoinsDialog(platformStyle.get());
    TransactionView transactionView(platformStyle.get());
    OptionsModel optionsModel;
    ClientModel clientModel(node, &optionsModel);
    AddWallet(wallet);
    WalletModel walletModel(interfaces::MakeWallet(wallet), clientModel, platformStyle.get());
    RemoveWallet(wallet, nullopt);
    sendCoinsDialog.setModel(&walletModel);
    transactionView.setModel(&walletModel);

    {
        // Check balance in send dialog
        QLabel* balanceLabel = sendCoinsDialog.findChild<QLabel*>("labelBalance");
        QString balanceText = balanceLabel->text();
        int unit = walletModel.getOptionsModel()->getDisplayUnit();
        CAmount balance = walletModel.wallet().getBalance();
        QString balanceComparison = BitcoinUnits::formatWithUnit(unit, balance, false, BitcoinUnits::SeparatorStyle::ALWAYS);
        QCOMPARE(balanceText, balanceComparison);
    }

    // Send two transactions, and verify they are added to transaction list.
    TransactionTableModel* transactionTableModel = walletModel.getTransactionTableModel();
    QCOMPARE(transactionTableModel->rowCount({}), 15);
    uint256 txid1 = SendCoins(*wallet.get(), sendCoinsDialog, PKHash(), 5 * COIN, false /* rbf */);
    uint256 txid2 = SendCoins(*wallet.get(), sendCoinsDialog, PKHash(), 10 * COIN, true /* rbf */);
    // The list hears of a new transaction through a queued connection, so let the event loop deliver it.
    qApp->processEvents();
    QCOMPARE(transactionTableModel->rowCount({}), 17);
    QVERIFY(FindTx(*transactionTableModel, txid1).isValid());
    QVERIFY(FindTx(*transactionTableModel, txid2).isValid());

    // Call bumpfee. Test disabled, canceled, enabled, then failing cases.
    // Ferrite: Disable BumpFee tests
    // BumpFee(transactionView, txid1, true /* expect disabled */, "not BIP 125 replaceable" /* expected error */, false /* cancel */);
    // BumpFee(transactionView, txid2, false /* expect disabled */, {} /* expected error */, true /* cancel */);
    // BumpFee(transactionView, txid2, false /* expect disabled */, {} /* expected error */, false /* cancel */);
    // BumpFee(transactionView, txid2, true /* expect disabled */, "already bumped" /* expected error */, false /* cancel */);

    // Check current balance on OverviewPage
    OverviewPage overviewPage(platformStyle.get());
    overviewPage.setWalletModel(&walletModel);
    QLabel* balanceLabel = overviewPage.findChild<QLabel*>("labelBalance");
    QString balanceText = balanceLabel->text().trimmed();
    int unit = walletModel.getOptionsModel()->getDisplayUnit();
    CAmount balance = walletModel.wallet().getBalance();
    QString balanceComparison = BitcoinUnits::formatWithUnit(unit, balance, false, BitcoinUnits::SeparatorStyle::ALWAYS);
    QCOMPARE(balanceText, balanceComparison);

    // Check Request Payment button
    ReceiveCoinsDialog receiveCoinsDialog(platformStyle.get());
    receiveCoinsDialog.setModel(&walletModel);
    RecentRequestsTableModel* requestTableModel = walletModel.getRecentRequestsTableModel();

    // Label input
    QLineEdit* labelInput = receiveCoinsDialog.findChild<QLineEdit*>("reqLabel");
    labelInput->setText("TEST_LABEL_1");

    // Amount input
    BitcoinAmountField* amountInput = receiveCoinsDialog.findChild<BitcoinAmountField*>("reqAmount");
    amountInput->setValue(1);

    // Message input
    QLineEdit* messageInput = receiveCoinsDialog.findChild<QLineEdit*>("reqMessage");
    messageInput->setText("TEST_MESSAGE_1");
    int initialRowCount = requestTableModel->rowCount({});
    QPushButton* requestPaymentButton = receiveCoinsDialog.findChild<QPushButton*>("receiveButton");
    requestPaymentButton->click();
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (widget->inherits("ReceiveRequestDialog")) {
            ReceiveRequestDialog* receiveRequestDialog = qobject_cast<ReceiveRequestDialog*>(widget);
            QCOMPARE(receiveRequestDialog->QObject::findChild<QLabel*>("payment_header")->text(), QString("Payment information"));
            QCOMPARE(receiveRequestDialog->QObject::findChild<QLabel*>("uri_tag")->text(), QString("URI:"));
            QString uri = receiveRequestDialog->QObject::findChild<QLabel*>("uri_content")->text();
            QCOMPARE(uri.count("ferrite:"), 2);
            QCOMPARE(receiveRequestDialog->QObject::findChild<QLabel*>("address_tag")->text(), QString("Address:"));

            QCOMPARE(uri.count("amount=0.00000001"), 2);
            QCOMPARE(receiveRequestDialog->QObject::findChild<QLabel*>("amount_tag")->text(), QString("Amount:"));
            QCOMPARE(receiveRequestDialog->QObject::findChild<QLabel*>("amount_content")->text(), QString("0.00000001 ") + QString::fromStdString(CURRENCY_UNIT));

            QCOMPARE(uri.count("label=TEST_LABEL_1"), 2);
            QCOMPARE(receiveRequestDialog->QObject::findChild<QLabel*>("label_tag")->text(), QString("Label:"));
            QCOMPARE(receiveRequestDialog->QObject::findChild<QLabel*>("label_content")->text(), QString("TEST_LABEL_1"));

            QCOMPARE(uri.count("message=TEST_MESSAGE_1"), 2);
            QCOMPARE(receiveRequestDialog->QObject::findChild<QLabel*>("message_tag")->text(), QString("Message:"));
            QCOMPARE(receiveRequestDialog->QObject::findChild<QLabel*>("message_content")->text(), QString("TEST_MESSAGE_1"));
        }
    }

    // Clear button
    QPushButton* clearButton = receiveCoinsDialog.findChild<QPushButton*>("clearButton");
    clearButton->click();
    QCOMPARE(labelInput->text(), QString(""));
    QCOMPARE(amountInput->value(), CAmount(0));
    QCOMPARE(messageInput->text(), QString(""));

    // Check addition to history
    int currentRowCount = requestTableModel->rowCount({});
    QCOMPARE(currentRowCount, initialRowCount+1);

    // Check Remove button
    QTableView* table = receiveCoinsDialog.findChild<QTableView*>("recentRequestsView");
    table->selectRow(currentRowCount-1);
    QPushButton* removeRequestButton = receiveCoinsDialog.findChild<QPushButton*>("removeRequestButton");
    removeRequestButton->click();
    QCOMPARE(requestTableModel->rowCount({}), currentRowCount-1);
}

//! The transaction list, its tooltips and the new-transaction notification
//! name an OP_RETURN output "OP_RETURN data (N bytes)", N being the size of
//! its script ("1 byte" in English); the address that is copied and searched
//! for stays the hex of the script. A transaction's "to" comment that looks
//! like such hex is shown as it is.
void TestOpReturnOutputs(interfaces::Node& node)
{
    // The texts as an English-speaking user reads them: the English catalogue
    // holds the singular and the plural of "%n byte(s)".
    QTranslator english;
    QVERIFY(english.load(":/translations/en"));
    QCoreApplication::installTranslator(&english);

    // A chain of 15 blocks, of which the wallet can spend the first five coinbases.
    TestChain100Setup test;
    const int extra_blocks{5};
    for (int i = 0; i < extra_blocks; ++i) {
        test.CreateAndProcessBlock({}, GetScriptForRawPubKey(test.coinbaseKey.GetPubKey()));
    }
    node.setContext(&test.m_node);
    std::shared_ptr<CWallet> wallet = std::make_shared<CWallet>(node.context()->chain.get(), "", CreateMockWalletDatabase());
    bool firstRun;
    wallet->LoadWallet(firstRun);
    {
        auto spk_man = wallet->GetOrCreateLegacyScriptPubKeyMan();
        LOCK2(wallet->cs_wallet, spk_man->cs_KeyStore);
        wallet->SetAddressBook(GetDestinationForKey(test.coinbaseKey.GetPubKey(), wallet->m_default_address_type, spk_man->GetScanSecret()), "", "receive");
        spk_man->AddKeyPubKey(test.coinbaseKey, test.coinbaseKey.GetPubKey());
        wallet->SetLastBlockProcessed(::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash());
    }
    {
        WalletRescanReserver reserver(*wallet);
        reserver.reserve();
        CWallet::ScanResult result = wallet->ScanForWalletTransactions(Params().GetConsensus().hashGenesisBlock, 0 /* block height */, {} /* max height */, reserver, true /* fUpdate */);
        QCOMPARE(result.status, CWallet::ScanResult::SUCCESS);
    }
    wallet->SetBroadcastTransactions(true);

    // Only the lowercase hex of a script that starts with OP_RETURN is named,
    // and only in the rows that hold the encoding of an output's script: not
    // in those that hold the transaction's "to" or "from" comment.
    const int sent{WalletTxRecord::SendToAddress};
    const CScript message = CScript() << OP_RETURN << std::vector<unsigned char>(44, 'm');
    QCOMPARE(TransactionTableModel::opReturnSummary(sent, HexStr(message)), QString("OP_RETURN data (46 bytes)"));
    QCOMPARE(TransactionTableModel::opReturnSummary(sent, "6a"), QString("OP_RETURN data (1 byte)"));
    QCOMPARE(TransactionTableModel::opReturnSummary(sent, HexStr(CScript() << OP_RETURN << OP_1)), QString("OP_RETURN data (2 bytes)"));
    QCOMPARE(TransactionTableModel::opReturnSummary(sent, "6a" + std::string(2 * 99999, 'f')), QString("OP_RETURN data (100000 bytes)"));
    QCOMPARE(TransactionTableModel::opReturnSummary(sent, "6a" + std::string(2 * 998999, '0')), QString("OP_RETURN data (999000 bytes)"));
    for (const int type : {WalletTxRecord::RecvWithAddress, WalletTxRecord::SendToSelf}) {
        QCOMPARE(TransactionTableModel::opReturnSummary(type, HexStr(message)), QString("OP_RETURN data (46 bytes)"));
    }
    for (const int type : {WalletTxRecord::Other, WalletTxRecord::Generated, WalletTxRecord::SendToOther, WalletTxRecord::RecvFromOther}) {
        QVERIFY2(TransactionTableModel::opReturnSummary(type, HexStr(message)).isEmpty(), std::to_string(type).c_str());
    }
    const CPubKey pubkey = test.coinbaseKey.GetPubKey();
    CTxDestination taproot;
    QVERIFY(ExtractDestination(CScript() << OP_1 << std::vector<unsigned char>(32, 0x6a), taproot));
    for (const std::string& other : {std::string{}, std::string{"6"}, std::string{"6a0"}, std::string{"6A00"},
             std::string{"6a0A"}, std::string{"6a0g"}, std::string{"6a00 "}, std::string{" 6a00"}, std::string{"6a00, 6a00"},
             HexStr(GetScriptForMultisig(1, {pubkey})), HexStr(GetScriptForPegin(mw::Hash())),
             EncodeDestination(PKHash(pubkey)), EncodeDestination(ScriptHash(message)),
             EncodeDestination(WitnessV0KeyHash(pubkey)), EncodeDestination(taproot),
             EncodeDestination(StealthAddress::Random())}) {
        QVERIFY2(TransactionTableModel::opReturnSummary(sent, other).isEmpty(), other.c_str());
    }

    std::unique_ptr<const PlatformStyle> platformStyle(PlatformStyle::instantiate("other"));
    OptionsModel optionsModel;
    ClientModel clientModel(node, &optionsModel);
    AddWallet(wallet);
    WalletModel walletModel(interfaces::MakeWallet(wallet), clientModel, platformStyle.get());
    RemoveWallet(wallet, nullopt);
    WalletView walletView(platformStyle.get(), nullptr);
    walletView.setClientModel(&clientModel);
    walletView.setWalletModel(&walletModel);
    QStringList notifications;
    QObject::connect(&walletView, &WalletView::incomingTransaction,
        [&notifications](const QString&, int, const CAmount&, const QString& type, const QString& address, const QString& label, const QString&) {
            notifications << type + ": " + address + (label.isEmpty() ? QString() : " [" + label + "]");
        });
    TransactionTableModel* model = walletModel.getTransactionTableModel();

    // Every coinbase holds a witness commitment, an OP_RETURN output that is
    // not the wallet's: the list has a row for the wallet's output only.
    QVERIFY(std::all_of(test.m_coinbase_txns.begin(), test.m_coinbase_txns.end(), [](const CTransactionRef& coinbase) {
        return std::any_of(coinbase->vout.begin(), coinbase->vout.end(), [](const CTxOut& out) {
            return !out.scriptPubKey.empty() && out.scriptPubKey[0] == OP_RETURN;
        });
    }));
    QCOMPARE(model->rowCount({}), int(test.m_coinbase_txns.size()) + extra_blocks);
    for (int row = 0; row < model->rowCount({}); ++row) {
        QCOMPARE(model->index(row, TransactionTableModel::Type).data().toString(), QString("Mined"));
        QVERIFY(!model->index(row, TransactionTableModel::ToAddress).data().toString().contains("OP_RETURN"));
    }

    // A message of 44 bytes, its script of 46; a bare OP_RETURN; two OP_RETURN
    // outputs in one transaction; a script near the size limit of a standard
    // transaction. The change of each goes back to the wallet and is not listed.
    struct Payment {
        std::vector<CScript> scripts;
        QStringList shown;
    };
    const std::vector<Payment> payments{
        {{message}, {"OP_RETURN data (46 bytes)"}},
        {{CScript() << OP_RETURN}, {"OP_RETURN data (1 byte)"}},
        {{CScript() << OP_RETURN << std::vector<unsigned char>{1, 2, 3}, CScript() << OP_RETURN << std::vector<unsigned char>(80, 'n')},
            {"OP_RETURN data (5 bytes)", "OP_RETURN data (83 bytes)"}},
        {{CScript() << OP_RETURN << std::vector<unsigned char>(99000, 'l')}, {"OP_RETURN data (99006 bytes)"}},
    };
    std::vector<CTransactionRef> txs;
    QStringList expected_notifications;
    for (const Payment& payment : payments) {
        CTransactionRef tx = PayToScripts(walletModel, payment.scripts);
        QVERIFY(tx);
        txs.push_back(tx);
        std::vector<QModelIndex> rows = FindTxRows(*model, tx->GetHash());
        QCOMPARE(int(rows.size()), payment.shown.size());
        QStringList shown, addresses, expected_addresses;
        for (const QModelIndex& row : rows) {
            const QString text = model->index(row.row(), TransactionTableModel::ToAddress).data().toString();
            shown << text;
            // The list sorts by the text it shows.
            QCOMPARE(model->index(row.row(), TransactionTableModel::ToAddress).data(Qt::EditRole).toString(), text);
            QCOMPARE(row.data(Qt::ToolTipRole).toString().section('\n', 1), "Sent to " + text);
            addresses << row.data(TransactionTableModel::AddressRole).toString();
        }
        for (const CScript& script : payment.scripts) expected_addresses << QString::fromStdString(HexStr(script));
        shown.sort();
        addresses.sort();
        expected_addresses.sort();
        QCOMPARE(shown, payment.shown);
        QCOMPARE(addresses, expected_addresses);
        // One notification for each new transaction, about its first row.
        expected_notifications << "Sent to: " + model->index(rows[0].row(), TransactionTableModel::ToAddress).data().toString();
    }
    QCOMPARE(notifications, expected_notifications);

    // An output the wallet cannot name, here one with an empty script, is
    // listed with the transaction's "to" comment, which is shown as it is even
    // when it looks like the hex of an OP_RETURN script.
    const std::string comment{HexStr(message)};
    CTransactionRef commented = PayToScripts(walletModel, {CScript()}, COIN, {{"to", comment}});
    QVERIFY(commented);
    std::vector<QModelIndex> commented_rows = FindTxRows(*model, commented->GetHash());
    QCOMPARE(int(commented_rows.size()), 1);
    const QModelIndex commented_row = commented_rows[0];
    QCOMPARE(commented_row.data(TransactionTableModel::TypeRole).toInt(), int(WalletTxRecord::SendToOther));
    QCOMPARE(model->index(commented_row.row(), TransactionTableModel::ToAddress).data().toString(), QString::fromStdString(comment));
    QCOMPARE(commented_row.data(Qt::ToolTipRole).toString().section('\n', 1), "Sent to " + QString::fromStdString(comment));
    QCOMPARE(notifications.size(), expected_notifications.size() + 1);
    QCOMPARE(notifications.back(), "Sent to: " + QString::fromStdString(comment));

    // "Copy address" and the search use the hex of the script.
    TransactionView* transactionView = walletView.findChild<TransactionView*>();
    QTableView* table = transactionView->findChild<QTableView*>("transactionView");
    TransactionFilterProxy* proxy = qobject_cast<TransactionFilterProxy*>(table->model());
    QVERIFY(proxy);
    const QString hex = QString::fromStdString(HexStr(message));
    const QModelIndex message_index = FindTx(*proxy, txs[0]->GetHash());
    QVERIFY(message_index.isValid());
    table->selectionModel()->select(message_index, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    QVERIFY(QMetaObject::invokeMethod(transactionView, "copyAddress"));
    QCOMPARE(QApplication::clipboard()->text(), hex);
    proxy->setSearchString(hex.mid(4, 16));
    QVERIFY(FindTx(*proxy, txs[0]->GetHash()).isValid());
    proxy->setSearchString("OP_RETURN");
    QVERIFY(!FindTx(*proxy, txs[0]->GetHash()).isValid());
    proxy->setSearchString(QString());
}

//! On macOS with Qt's "minimal" platform the tests would crash inside Qt (QTBUG-49686), so they are skipped there, as
//! walletTests is.
bool SkipOnMacMinimal()
{
#ifdef Q_OS_MAC
    if (QApplication::platformName() == "minimal") {
        QWARN("Skipping WalletTests on mac build with 'minimal' platform set due to Qt bugs.");
        return true;
    }
#endif
    return false;
}

//! The widgets of the Overview page's second column, the watch-only one: the two column heads, the four amounts and
//! the line above the total.
const QStringList WATCH_ONLY_COLUMN{"labelSpendable", "labelWatchonly", "labelWatchAvailable", "labelWatchPending",
                                    "labelWatchImmature", "labelWatchTotal", "lineWatchBalance"};

//! The widgets of the Overview page's Immature row: its head, the first column's amount and the watch-only one.
const QStringList IMMATURE_ROW{"labelImmatureText", "labelImmature", "labelWatchImmature"};
//! The Immature row without its watch-only amount.
const QStringList IMMATURE_ROW_ONE_COLUMN{"labelImmatureText", "labelImmature"};

//! The GUI settings' key of the option "Show watch-only balances separately".
const QString SHOW_WATCH_ONLY_KEY{"fShowWatchOnlyBalances"};

//! Empties the GUI settings, as on a first start. The test program keeps them in a temporary directory of its own
//! (test_main.cpp); this checks that first, so that a test never clears the user's settings.
bool ClearSettings()
{
    QSettings settings;
    if (!settings.fileName().startsWith(QDir::tempPath() + "/test_ferrite-qt-settings-")) return false;
    settings.clear();
    return true;
}

//! A chain for the tests of the watch-only column, and the scripts its wallets watch. The first COINBASE_MATURITY
//! blocks pay the test's coinbase key, and are all mature; the next COINBASE_MATURITY + 1 pay watched_script, and only
//! the first of those is mature. So a wallet with the coinbase key that watches watched_script has a spendable balance
//! and no immature spendable amount, and a watch-only balance and an immature watch-only amount. Nothing pays
//! unpaid_script.
struct WatchOnlyChain {
    TestChain100Setup test;
    const CScript watched_script;
    const CScript unpaid_script;
    const std::unique_ptr<const PlatformStyle> platform_style{PlatformStyle::instantiate("other")};

    explicit WatchOnlyChain(interfaces::Node& node)
        : watched_script{GetScriptForDestination(PKHash(NewPubKey()))},
          unpaid_script{GetScriptForDestination(PKHash(NewPubKey()))}
    {
        for (int i = 0; i <= COINBASE_MATURITY; ++i) {
            test.CreateAndProcessBlock({}, watched_script);
        }
        node.setContext(&test.m_node);
    }

    static CPubKey NewPubKey()
    {
        CKey key;
        key.MakeNewKey(true);
        return key.GetPubKey();
    }

    //! A legacy wallet scanned up to the tip that watches the given scripts, with the coinbase key if with_keys and
    //! with private keys disabled otherwise.
    std::shared_ptr<CWallet> MakeWallet(bool with_keys, const std::vector<CScript>& watched)
    {
        auto wallet = std::make_shared<CWallet>(test.m_node.chain.get(), "", CreateMockWalletDatabase());
        bool first_run;
        wallet->LoadWallet(first_run);
        if (!with_keys) wallet->SetWalletFlag(WALLET_FLAG_DISABLE_PRIVATE_KEYS);
        {
            auto spk_man = wallet->GetOrCreateLegacyScriptPubKeyMan();
            LOCK2(wallet->cs_wallet, spk_man->cs_KeyStore);
            if (with_keys) {
                wallet->SetAddressBook(GetDestinationForKey(test.coinbaseKey.GetPubKey(), wallet->m_default_address_type, spk_man->GetScanSecret()), "", "receive");
                spk_man->AddKeyPubKey(test.coinbaseKey, test.coinbaseKey.GetPubKey());
            }
            for (const CScript& script : watched) {
                const bool added{spk_man->AddWatchOnly(script, 1 /* creation time: unknown */)};
                assert(added);
            }
            wallet->SetLastBlockProcessed(::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash());
        }
        WalletRescanReserver reserver(*wallet);
        reserver.reserve();
        const CWallet::ScanResult result = wallet->ScanForWalletTransactions(Params().GetConsensus().hashGenesisBlock, 0 /* block height */, {} /* max height */, reserver, true /* fUpdate */);
        assert(result.status == CWallet::ScanResult::SUCCESS);
        return wallet;
    }
};

//! The Receive page of a new wallet with a seed and without coins, that has this default address type (-addresstype).
struct ReceivePageOfWallet {
    std::shared_ptr<CWallet> wallet;
    std::unique_ptr<WalletModel> model;
    ReceiveCoinsDialog page;
    QComboBox* const types;

    ReceivePageOfWallet(interfaces::Chain& chain, OutputType address_type, ClientModel& client_model, const PlatformStyle* platform_style)
        : wallet{std::make_shared<CWallet>(&chain, "", CreateMockWalletDatabase())}, page{platform_style}, types{page.findChild<QComboBox*>("addressType")}
    {
        bool first_run;
        wallet->LoadWallet(first_run);
        wallet->SetMinVersion(FEATURE_LATEST);
        wallet->m_default_address_type = address_type;
        {
            LOCK(wallet->cs_wallet);
            const bool has_seed{wallet->GetOrCreateLegacyScriptPubKeyMan()->SetupGeneration()};
            assert(has_seed);
            wallet->SetLastBlockProcessed(::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash());
        }
        // A wallet that the node loads knows whether the p2mr soft fork is active; this one learns it with a block
        wallet->blockConnected(CBlock{}, ::ChainActive().Height());
        AddWallet(wallet);
        model = std::make_unique<WalletModel>(interfaces::MakeWallet(wallet), client_model, platform_style);
        RemoveWallet(wallet, nullopt);
        page.setModel(model.get());
    }

    OutputType selected() const { return static_cast<OutputType>(types->currentData().toInt()); }

    //! Press "Create new receiving address" and return what the window that opens shows as the address and as the URI, in
    //! which a bech32 address is in capital letters.
    std::pair<std::string, QString> createAddress()
    {
        page.findChild<QPushButton*>("receiveButton")->click();
        std::unique_ptr<ReceiveRequestDialog> request{page.findChild<ReceiveRequestDialog*>()};
        if (!request) return {};
        return {request->findChild<QLabel*>("address_content")->text().toStdString(), request->findChild<QLabel*>("uri_content")->text()};
    }
};

//! The models the GUI makes for a loaded wallet, and its Overview page.
struct OverviewOfWallet {
    std::shared_ptr<CWallet> wallet;
    std::unique_ptr<WalletModel> model;
    OverviewPage page;

    OverviewOfWallet(std::shared_ptr<CWallet> wallet_in, ClientModel& client_model, const PlatformStyle* platform_style)
        : wallet{std::move(wallet_in)}, page{platform_style}
    {
        AddWallet(wallet);
        model = std::make_unique<WalletModel>(interfaces::MakeWallet(wallet), client_model, platform_style);
        RemoveWallet(wallet, nullopt);
        page.setWalletModel(model.get());
    }

    //! Whether the widget of that name would be seen when the page is.
    bool shown(const QString& name) const { return page.findChild<QWidget*>(name)->isVisibleTo(&page); }
    //! The text of the label of that name.
    QString text(const QString& name) const { return page.findChild<QLabel*>(name)->text(); }
    //! Those of the named widgets that would be seen when the page is.
    QStringList shownOf(const QStringList& names) const
    {
        QStringList shown_widgets;
        for (const QString& name : names) {
            if (shown(name)) shown_widgets << name;
        }
        return shown_widgets;
    }
    QStringList shownWatchOnlyColumn() const { return shownOf(WATCH_ONLY_COLUMN); }
    QStringList shownImmatureRow() const { return shownOf(IMMATURE_ROW); }
    //! An amount as the page shows it.
    QString amount(CAmount value) const
    {
        return BitcoinUnits::formatWithPrivacy(model->getOptionsModel()->getDisplayUnit(), value, BitcoinUnits::SeparatorStyle::ALWAYS, false);
    }
};

//! Sets the option "Show watch-only balances separately" as the Options dialog does.
void SetShowWatchOnly(OptionsModel& options_model, bool show)
{
    QVERIFY(options_model.setData(options_model.index(OptionsModel::ShowWatchOnlyBalances), show));
}

//! A wallet's balances as WalletModel::balanceChanged gives them: a spendable balance, the given immature and
//! watch-only amounts, and nothing pending.
interfaces::WalletBalances Balances(CAmount immature, CAmount watch_only, CAmount pending_watch_only, CAmount immature_watch_only)
{
    interfaces::WalletBalances balances;
    balances.balance = 3 * COIN;
    balances.immature_balance = immature;
    balances.have_watch_only = true;
    balances.watch_only_balance = watch_only;
    balances.unconfirmed_watch_only_balance = pending_watch_only;
    balances.immature_watch_only_balance = immature_watch_only;
    return balances;
}


//! A wallet without private keys makes a PSBT of the transaction that the send dialog prepares ("Create Unsigned"),
//! and a PSBT holds only the transparent part of a transaction. So the dialog must refuse to prepare a payment to an
//! MWEB address, with a message that says why, also with a custom transparent change address (without one, such a
//! wallet has no MWEB address for the change and fails anyway). A payment to a transparent address is still prepared.
void TestUnsignedPaymentToMWEB(interfaces::Node& node)
{
    // A chain with 105 blocks, so that the coinbase outputs of 5 of them are mature (as in TestGUI).
    TestChain100Setup test;
    for (int i = 0; i < 5; ++i) {
        test.CreateAndProcessBlock({}, GetScriptForRawPubKey(test.coinbaseKey.GetPubKey()));
    }
    node.setContext(&test.m_node);
    std::shared_ptr<CWallet> wallet = std::make_shared<CWallet>(node.context()->chain.get(), "", CreateMockWalletDatabase());
    bool firstRun;
    wallet->LoadWallet(firstRun);
    wallet->SetWalletFlag(WALLET_FLAG_DISABLE_PRIVATE_KEYS);
    const CScript coinbase_script = GetScriptForRawPubKey(test.coinbaseKey.GetPubKey());
    {
        // The wallet watches the coinbase outputs of the test chain.
        auto spk_man = wallet->GetOrCreateLegacyScriptPubKeyMan();
        LOCK2(wallet->cs_wallet, spk_man->cs_KeyStore);
        QVERIFY(spk_man->AddWatchOnly(coinbase_script, /* nCreateTime */ 1));
        wallet->SetLastBlockProcessed(::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash());
    }
    {
        WalletRescanReserver reserver(*wallet);
        reserver.reserve();
        CWallet::ScanResult result = wallet->ScanForWalletTransactions(Params().GetConsensus().hashGenesisBlock, 0 /* block height */, {} /* max height */, reserver, true /* fUpdate */);
        QCOMPARE(result.status, CWallet::ScanResult::SUCCESS);
    }

    std::unique_ptr<const PlatformStyle> platformStyle(PlatformStyle::instantiate("other"));
    OptionsModel optionsModel;
    ClientModel clientModel(node, &optionsModel);
    AddWallet(wallet);
    WalletModel walletModel(interfaces::MakeWallet(wallet), clientModel, platformStyle.get());
    RemoveWallet(wallet, nullopt);
    QVERIFY(walletModel.wallet().privateKeysDisabled());
    QString message;
    QObject::connect(&walletModel, &WalletModel::message, [&message](const QString&, const QString& text, unsigned int) { message = text; });

    // What the send dialog's coin control holds for such a wallet with a custom change address.
    CCoinControl coin_control;
    coin_control.fAllowWatchOnly = true;
    coin_control.destChange = PKHash(test.coinbaseKey.GetPubKey());

    SendCoinsRecipient to_mweb(QString::fromStdString(EncodeDestination(StealthAddress(PublicKey::Random(), PublicKey::Random()))), "", 10 * COIN, "");
    to_mweb.type = SendCoinsRecipient::REGULAR;
    WalletModelTransaction mweb_payment({to_mweb});
    QCOMPARE(walletModel.prepareTransaction(mweb_payment, coin_control).status, WalletModel::TransactionCreationFailed);
    QCOMPARE(message, QString("A wallet without private keys cannot pay an MWEB address: the PSBT that it creates holds only the transparent (non-MWEB) part of a transaction."));
    QVERIFY(!mweb_payment.getWtx());

    SendCoinsRecipient to_transparent(QString::fromStdString(EncodeDestination(PKHash(test.coinbaseKey.GetPubKey()))), "", 10 * COIN, "");
    to_transparent.type = SendCoinsRecipient::REGULAR;
    WalletModelTransaction transparent_payment({to_transparent});
    QCOMPARE(walletModel.prepareTransaction(transparent_payment, coin_control).status, WalletModel::OK);
    QVERIFY(transparent_payment.getWtx());
    QVERIFY(!transparent_payment.getWtx()->HasMWEBTx());
}

//! A wallet with five coinbase outputs to spend, and what the GUI needs to work with it. Its one key has an entry in the
//! address book.
struct SpendingWallet {
    TestChain100Setup test;
    std::shared_ptr<CWallet> wallet;
    std::unique_ptr<const PlatformStyle> platform_style{PlatformStyle::instantiate("other")};
    std::unique_ptr<OptionsModel> options_model;
    std::unique_ptr<ClientModel> client_model;
    std::unique_ptr<WalletModel> model;

    explicit SpendingWallet(interfaces::Node& node)
    {
        // TestChain100Setup makes COINBASE_MATURITY (10) blocks: five more, and the first five can be spent.
        for (int i = 0; i < 5; ++i) {
            test.CreateAndProcessBlock({}, GetScriptForRawPubKey(test.coinbaseKey.GetPubKey()));
        }
        node.setContext(&test.m_node);
        wallet = std::make_shared<CWallet>(node.context()->chain.get(), "", CreateMockWalletDatabase());
        bool first_run;
        wallet->LoadWallet(first_run);
        {
            auto spk_man = wallet->GetOrCreateLegacyScriptPubKeyMan();
            LOCK2(wallet->cs_wallet, spk_man->cs_KeyStore);
            wallet->SetAddressBook(PKHash(test.coinbaseKey.GetPubKey()), "own", "receive");
            spk_man->AddKeyPubKey(test.coinbaseKey, test.coinbaseKey.GetPubKey());
            wallet->SetLastBlockProcessed(::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash());
        }
        WalletRescanReserver reserver(*wallet);
        reserver.reserve();
        wallet->ScanForWalletTransactions(Params().GetConsensus().hashGenesisBlock, 0 /* block height */, {} /* max height */, reserver, true /* fUpdate */);
        options_model = MakeUnique<OptionsModel>();
        client_model = MakeUnique<ClientModel>(node, options_model.get());
        AddWallet(wallet);
        model = MakeUnique<WalletModel>(interfaces::MakeWallet(wallet), *client_model, platform_style.get());
        RemoveWallet(wallet, nullopt);
    }
};

//! With "Subtract fee from amount" the send dialog asks the user to confirm the amounts that the transaction pays, less
//! the fee, whatever the change address is and whoever the recipient is.
void TestConfirmedAmounts(interfaces::Node& node)
{
    SpendingWallet w(node);
    const auto new_address = [] {
        CKey key;
        key.MakeNewKey(true);
        return CTxDestination(PKHash(key.GetPubKey()));
    };
    // An address of the wallet without an entry in its address book, as one that another copy of the wallet gave out.
    CKey own_key;
    own_key.MakeNewKey(true);
    {
        auto spk_man = w.wallet->GetOrCreateLegacyScriptPubKeyMan();
        LOCK2(w.wallet->cs_wallet, spk_man->cs_KeyStore);
        QVERIFY(spk_man->AddKeyPubKey(own_key, own_key.GetPubKey()));
    }
    const CTxDestination own_unlisted{PKHash(own_key.GetPubKey())};
    const CTxDestination own_listed{PKHash(w.test.coinbaseKey.GetPubKey())};

    struct Payment {
        const char* what;
        std::vector<CTxDestination> to; //!< the recipients, with the fee taken off the first one's amount
        CTxDestination change;          //!< the change address the user typed; CNoDestination for none
    };
    const std::vector<Payment> payments{
        {"change to an address of another wallet", {new_address()}, new_address()},
        {"change to a listed address of the wallet", {new_address()}, own_listed},
        {"two recipients, change to an address of another wallet", {new_address(), new_address()}, new_address()},
        {"payment to an address of the wallet that is not listed", {own_unlisted}, new_address()},
        {"that, and another recipient", {own_unlisted, new_address()}, new_address()},
    };
    for (const Payment& payment : payments) {
        // The wallet puts the change at a random place: go on until it was once before the recipients and once after.
        bool change_first{false};
        bool change_last{false};
        for (int tries = 0; tries < 500 && !(change_first && change_last); ++tries) {
            QList<SendCoinsRecipient> recipients;
            for (size_t n = 0; n < payment.to.size(); ++n) {
                // Different amounts, so that a mix-up shows.
                SendCoinsRecipient recipient(QString::fromStdString(EncodeDestination(payment.to[n])), "", CAmount(n + 3) * COIN, "");
                recipient.type = SendCoinsRecipient::REGULAR;
                recipient.fSubtractFeeFromAmount = n == 0;
                recipients.push_back(recipient);
            }
            CCoinControl coin_control;
            coin_control.destChange = payment.change;
            WalletModelTransaction transaction(recipients);
            QVERIFY2(w.model->prepareTransaction(transaction, coin_control).status == WalletModel::OK, payment.what);
            const std::vector<CTxOut>& outputs = transaction.getWtx()->vout;
            QCOMPARE(outputs.size(), payment.to.size() + 1);
            const QList<SendCoinsRecipient> shown = transaction.getRecipients();
            CAmount total{0};
            for (size_t n = 0; n < payment.to.size(); ++n) {
                const CScript script{GetScriptForDestination(payment.to[n])};
                const auto paid = std::find_if(outputs.begin(), outputs.end(), [&](const CTxOut& out) { return out.scriptPubKey == script; });
                QVERIFY2(paid != outputs.end(), payment.what);
                QVERIFY2(shown[int(n)].amount == paid->nValue, payment.what);
                total += paid->nValue;
            }
            QVERIFY2(transaction.getTotalTransactionAmount() == total, payment.what);
            QVERIFY2(shown[0].amount == 3 * COIN - transaction.getTransactionFee(), payment.what);
            const CScript change_script{GetScriptForDestination(payment.change)};
            change_first |= outputs.front().scriptPubKey == change_script;
            change_last |= outputs.back().scriptPubKey == change_script;
        }
        QVERIFY2(change_first && change_last, payment.what);
    }
}

//! The PSBT window opens a PSBT that spends a coin the program knows nothing about, for example the input of another
//! participant of a joint payment, and says that it cannot work out the fee.
void TestPSBTWithUnknownCoin(interfaces::Node& node)
{
    SpendingWallet w(node);
    CMutableTransaction tx;
    tx.vin.emplace_back(COutPoint(InsecureRand256(), 0));
    tx.vout.emplace_back(COIN, GetScriptForDestination(PKHash(w.test.coinbaseKey.GetPubKey())));
    PSBTOperationsDialog dialog(nullptr, w.model.get(), w.client_model.get());
    dialog.openWithPSBT(PartiallySignedTransaction(tx));
    const QTextEdit* const description{dialog.findChild<QTextEdit*>("transactionDescription")};
    QVERIFY(description);
    const QString text{description->toPlainText()};
    QVERIFY(text.contains("Unable to calculate transaction fee or total transaction amount."));
    QVERIFY(text.contains("Transaction has 1 unsigned inputs."));
}

//! The send page handles no event of the program while it is being made: whatever waits, a click for example, would
//! find a wallet's page that is only half made. A new entry is scrolled into view all the same.
void TestSendPageRunsNoEventLoop()
{
    std::unique_ptr<const PlatformStyle> platform_style{PlatformStyle::instantiate("other")};
    bool handled{false};
    QObject context;
    QTimer::singleShot(0, &context, [&handled] { handled = true; });
    SendCoinsDialog dialog(platform_style.get());
    QVERIFY(!handled);

    dialog.resize(600, 300);
    dialog.show();
    const QScrollArea* const area{dialog.findChild<QScrollArea*>("scrollArea")};
    QVERIFY(area);
    const QScrollBar* const bar{area->verticalScrollBar()};
    // Each call handles the events that wait at its start. The page needs a few of them to make room for an entry.
    const auto settle = [] { for (int i = 0; i < 20; ++i) QCoreApplication::processEvents(); };
    enum { AT_REST, AFTER_ANOTHER_ENTRY, SCROLL_AREA_BEHIND };
    for (const int state : {AT_REST, AFTER_ANOTHER_ENTRY, SCROLL_AREA_BEHIND}) {
        for (int n = 0; n < 3; ++n) {
            settle();
            const int maximum{bar->maximum()};
            handled = false;
            QTimer::singleShot(0, &context, [&handled] { handled = true; });
            // The scroll area has yet to look at the size of its contents, for an earlier change: it does so before the
            // new entry is there, and once more afterwards.
            if (state == SCROLL_AREA_BEHIND) QCoreApplication::postEvent(area->viewport(), new QEvent(QEvent::LayoutRequest));
            if (state == AFTER_ANOTHER_ENTRY) QVERIFY(dialog.addEntry());
            const SendCoinsEntry* const entry{dialog.addEntry()};
            QVERIFY(entry);
            QVERIFY(!handled);
            settle();
            QVERIFY(handled);
            QVERIFY(bar->maximum() > maximum);
            QCOMPARE(bar->value(), bar->maximum());
            QVERIFY(!entry->visibleRegion().isEmpty());
        }
    }
}

//! The end of the program is no answer to "Reset Options": the options stay as they are.
void TestResetWithoutAnswer(interfaces::Node& node)
{
    QSettings settings;
    settings.setValue("aSettingOfTheUser", 7);
    OptionsModel options_model;
    options_model.setNode(node);
    OptionsDialog dialog(nullptr, true /* enableWallet */);
    dialog.setModel(&options_model);
    const LeaveUnanswered question("Do you want to proceed?");
    dialog.findChild<QPushButton*>("resetButton")->click();
    QCOMPARE(question.times(), 1);
    QCOMPARE(settings.value("aSettingOfTheUser").toInt(), 7);
    settings.remove("aSettingOfTheUser");
}

//! Nor is it an answer to the box that offers to save the PSBT of an unsigned payment: the page goes on, so that the
//! program can end in order, and the PSBT is in the clipboard.
void TestUnsignedPaymentWithoutAnswer(interfaces::Node& node)
{
    SpendingWallet w(node);
    w.wallet->SetWalletFlag(WALLET_FLAG_DISABLE_PRIVATE_KEYS);
    SendCoinsDialog dialog(w.platform_style.get());
    dialog.setModel(w.model.get());
    // The change goes to the wallet's own address: without private keys it makes no new one.
    dialog.findChild<QLineEdit*>("lineEditCoinControlChange")->setText(QString::fromStdString(EncodeDestination(PKHash(w.test.coinbaseKey.GetPubKey()))));
    dialog.findChild<QCheckBox*>("checkBoxCoinControlChange")->setChecked(true);
    CKey payee;
    payee.MakeNewKey(true);
    const LeaveUnanswered question("The PSBT has been copied to the clipboard.");
    SendCoins(*w.wallet, dialog, PKHash(payee.GetPubKey()), COIN, false /* rbf */);
    QCOMPARE(question.times(), 1);
    PartiallySignedTransaction psbt;
    std::string error;
    QVERIFY2(DecodeBase64PSBT(psbt, QApplication::clipboard()->text().toStdString(), error), error.c_str());
    QCOMPARE(psbt.tx->vout.size(), size_t{2});
}
} // namespace

void WalletTests::walletTests()
{
#ifdef Q_OS_MAC
    if (QApplication::platformName() == "minimal") {
        // Disable for mac on "minimal" platform to avoid crashes inside the Qt
        // framework when it tries to look up unimplemented cocoa functions,
        // and fails to handle returned nulls
        // (https://bugreports.qt.io/browse/QTBUG-49686).
        QWARN("Skipping WalletTests on mac build with 'minimal' platform set due to Qt bugs. To run AppTests, invoke "
              "with 'QT_QPA_PLATFORM=cocoa test_bitcoin-qt' on mac, or else use a linux or windows build.");
        return;
    }
#endif
    TestGUI(m_node);
}

//! The Receive page has one selector for the address type. It begins with the type that -addresstype sets, and each
//! entry makes an address of the type it names, "Legacy" a P2PKH address. The choice stays for the next address.
void WalletTests::receiveAddressTypes()
{
    if (SkipOnMacMinimal()) return;
    TestChain100Setup test;
    m_node.setContext(&test.m_node);
    const std::unique_ptr<const PlatformStyle> platform_style{PlatformStyle::instantiate("other")};
    OptionsModel options_model;
    ClientModel client_model{m_node, &options_model};

    for (const OutputType address_type : {OutputType::BECH32, OutputType::P2SH_SEGWIT, OutputType::LEGACY, OutputType::MWEB}) {
        ReceivePageOfWallet receive{*test.m_node.chain, address_type, client_model, platform_style.get()};
        QVERIFY2(receive.selected() == address_type, FormatOutputType(address_type).c_str());
        const std::string address{receive.createAddress().first};
        const CTxDestination dest{DecodeDestination(address)};
        QVERIFY2(IsValidDestination(dest), address.c_str());
        LOCK(receive.wallet->cs_wallet);
        QCOMPARE(receive.wallet->IsMine(dest), ISMINE_SPENDABLE);
    }

    ReceivePageOfWallet receive{*test.m_node.chain, DEFAULT_ADDRESS_TYPE, client_model, platform_style.get()};
    QVERIFY(receive.types->itemText(0).contains("rfec1q"));
    QVERIFY(receive.selected() == OutputType::BECH32);
    std::set<OutputType> seen;
    for (int i = 0; i < receive.types->count(); ++i) {
        if (!(receive.types->model()->flags(receive.types->model()->index(i, 0)) & Qt::ItemIsEnabled)) continue;
        receive.types->setCurrentIndex(i);
        const OutputType type{receive.selected()};
        seen.insert(type);
        const std::pair<std::string, QString> request{receive.createAddress()};
        QVERIFY2(request.second.contains(QString::fromStdString("ferrite:" + request.first), Qt::CaseInsensitive), request.first.c_str());
        const CTxDestination dest{DecodeDestination(request.first)};
        switch (type) {
        case OutputType::BECH32: QVERIFY(boost::get<WitnessV0KeyHash>(&dest) != nullptr); break;
        case OutputType::P2SH_SEGWIT: QVERIFY(boost::get<ScriptHash>(&dest) != nullptr); break;
        case OutputType::LEGACY: QVERIFY(boost::get<PKHash>(&dest) != nullptr); break;
        case OutputType::MWEB: QVERIFY(boost::get<StealthAddress>(&dest) != nullptr); break;
        case OutputType::P2MR: QVERIFY2(false, "chosen before the p2mr soft fork is active"); break;
        }
        QVERIFY(receive.selected() == type);
    }
    QCOMPARE(seen.size(), size_t{4});

    // A wallet without private keys may not watch the P2PKH address of its keys: it does not offer one, also when
    // -addresstype asks for it.
    const auto watching = std::make_shared<CWallet>(test.m_node.chain.get(), "", CreateMockWalletDatabase());
    bool first_run;
    watching->LoadWallet(first_run);
    watching->SetWalletFlag(WALLET_FLAG_DISABLE_PRIVATE_KEYS);
    watching->m_default_address_type = OutputType::LEGACY;
    AddWallet(watching);
    WalletModel watching_model(interfaces::MakeWallet(watching), client_model, platform_style.get());
    RemoveWallet(watching, nullopt);
    ReceiveCoinsDialog page{platform_style.get()};
    page.setModel(&watching_model);

    watching->SetMinVersion(FEATURE_LATEST);
    // The fallback to native SegWit must not issue an address that the wallet does not watch.
    // A sh(wpkh(...)) key remains available for a Compatibility request.
    CKey receive_key;
    receive_key.MakeNewKey(true);
    const CPubKey pubkey = receive_key.GetPubKey();
    const CScript redeem = GetScriptForDestination(WitnessV0KeyHash(pubkey.GetID()));
    const CTxDestination wrapped = ScriptHash(redeem);
    {
        LOCK(watching->cs_wallet);
        QVERIFY(watching->GetOrCreateLegacyScriptPubKeyMan());
        QVERIFY(watching->ImportScripts({redeem}, 1));
        QVERIFY(watching->ImportPubKeys({pubkey.GetID()}, {{pubkey.GetID(), pubkey}}, {}, true, false, 1));
        QVERIFY(watching->ImportScriptPubKeys("", {DestinationAddr(wrapped)}, true, false, 1));
        QCOMPARE(watching->GetKeyPoolSize(), 1U);
    }
    CTxDestination dest;
    QVERIFY(!watching_model.wallet().getNewDestination(OutputType::BECH32, "", dest));
    QCOMPARE(WITH_LOCK(watching->cs_wallet, return watching->GetKeyPoolSize()), 1U);
    QVERIFY(watching_model.wallet().getNewDestination(OutputType::P2SH_SEGWIT, "", dest));
    QVERIFY(dest == wrapped);
    QCOMPARE(WITH_LOCK(watching->cs_wallet, return watching->IsMine(dest)), ISMINE_WATCH_ONLY);

    const QComboBox* const types{page.findChild<QComboBox*>("addressType")};
    QVERIFY(static_cast<OutputType>(types->currentData().toInt()) == OutputType::BECH32);
    for (int i = 0; i < types->count(); ++i) {
        const bool enabled{bool(types->model()->flags(types->model()->index(i, 0)) & Qt::ItemIsEnabled)};
        const OutputType type{static_cast<OutputType>(types->itemData(i).toInt())};
        QCOMPARE(enabled, type != OutputType::LEGACY && type != OutputType::P2MR);
    }
}

//! The entry for P2MR addresses shows from the start and can be chosen as soon as the p2mr soft fork is active, without
//! a restart: a notice under the selector says when that can be, and goes away then. A reorganisation that takes the
//! soft fork back disables the entry again, and a wallet without private keys never has it.
void WalletTests::receiveP2MR()
{
    if (SkipOnMacMinimal()) return;
    TestChain100Setup test; // on this network the p2mr deployment is not scheduled
    m_node.setContext(&test.m_node);
    const std::unique_ptr<const PlatformStyle> platform_style{PlatformStyle::instantiate("other")};
    OptionsModel options_model;
    ClientModel client_model{m_node, &options_model};
    const auto schedule = [](const std::string& deployment) {
        gArgs.ForceSetArg("-vbparams", deployment);
        SelectParams(CBaseChainParams::REGTEST);
    };

    ReceivePageOfWallet receive{*test.m_node.chain, OutputType::P2MR, client_model, platform_style.get()};
    const int entry{receive.types->findData(static_cast<int>(OutputType::P2MR))};
    QVERIFY(entry != -1);
    const auto enabled = [&] { return bool(receive.types->model()->flags(receive.types->model()->index(entry, 0)) & Qt::ItemIsEnabled); };
    const QLabel* const notice{receive.page.findChild<QLabel*>("p2mrNotice")};
    //! What the page shows once the wallet has heard of another block.
    const auto next_block = [&] {
        receive.wallet->blockConnected(CBlock{}, ::ChainActive().Height() + 1);
        qApp->processEvents();
    };

    // Not scheduled
    QVERIFY(!enabled());
    QVERIFY(receive.selected() == OutputType::BECH32);
    QCOMPARE(receive.types->itemText(entry), QString("P2MR (rfec1z) - not available"));
    QCOMPARE(notice->text(), QString("P2MR addresses are not available on this network."));
    QVERIFY(!notice->isHidden());

    // Scheduled: signalling from block 1440, locked in from block 1584, active three windows of 144 blocks later. The
    // wallet hears of the height with the next block, and the page shows it when it is shown.
    schedule("p2mr:0:0:1440:99999999:3");
    next_block();
    receive.page.show();
    QVERIFY(!enabled());
    QCOMPARE(receive.types->itemText(entry), QString("P2MR (rfec1z) - pending activation"));
    QCOMPARE(notice->text(), QString("P2MR addresses become available after 10 blocks with the new rules, no earlier than block %1.").arg(QLocale().toString(2025)));
    QVERIFY(notice->isVisible());
    // Delayed activation changes the earliest wallet height, even when the tab stays open.
    schedule("p2mr:0:0:1584:99999999:3");
    next_block();
    QVERIFY(!enabled());
    QCOMPARE(notice->text(), QString("P2MR addresses become available after 10 blocks with the new rules, no earlier than block %1.").arg(QLocale().toString(2169)));

    // Active: the next block that reaches the wallet enables the entry and takes the notice away
    schedule("p2mr:-1:0");
    next_block();
    QVERIFY(enabled());
    QCOMPARE(receive.types->itemText(entry), QString("P2MR (rfec1z)"));
    QVERIFY(notice->text().isEmpty());
    QVERIFY(notice->isHidden());
    // The page finds the state without the main locks of the node and the wallet, which others can hold for long
    {
        std::promise<void> locked, updated;
        std::future<bool> in_time = std::async(std::launch::async, [&] {
            LOCK2(cs_main, receive.wallet->cs_wallet);
            locked.set_value();
            return updated.get_future().wait_for(std::chrono::seconds{10}) == std::future_status::ready;
        });
        locked.get_future().wait();
        receive.page.hide();
        receive.page.show();
        updated.set_value();
        QVERIFY2(in_time.get(), "the page waited for a lock");
        QVERIFY(enabled());
    }
    receive.types->setCurrentIndex(entry);
    const std::pair<std::string, QString> request{receive.createAddress()};
    QVERIFY2(request.first.substr(0, 6) == "rfec1z", request.first.c_str());
    QVERIFY(request.second.contains(QString::fromStdString("ferrite:" + request.first), Qt::CaseInsensitive));
    uint256 root;
    QVERIFY(GetP2MRRoot(DecodeDestination(request.first), root));
    QCOMPARE(WITH_LOCK(receive.wallet->cs_wallet, return receive.wallet->IsMine(DecodeDestination(request.first))), ISMINE_SPENDABLE);
    // A page that is opened now begins with the type that -addresstype=p2mr sets
    {
        ReceivePageOfWallet later{*test.m_node.chain, OutputType::P2MR, client_model, platform_style.get()};
        QVERIFY(later.selected() == OutputType::P2MR);
        QVERIFY(later.page.findChild<QLabel*>("p2mrNotice")->isHidden());
    }

    // Reopen a saved request and leave it visible across the change of state.
    auto* const table = receive.page.findChild<QTableView*>("recentRequestsView");
    auto* const show = receive.page.findChild<QPushButton*>("showRequestButton");
    QCOMPARE(table->model()->rowCount(), 1);
    table->selectRow(0);
    QVERIFY(show->isEnabled());
    show->click();
    QPointer<ReceiveRequestDialog> open = receive.page.findChild<ReceiveRequestDialog*>();
    QVERIFY(open && open->isVisible());

    // Not active any more, as after a reorganisation
    schedule("p2mr:0:0:1440:99999999:3");
    next_block();
    QVERIFY(!enabled());
    QVERIFY(notice->isVisible());
    QVERIFY(receive.selected() == OutputType::BECH32);
    QCOMPARE(WITH_LOCK(receive.wallet->cs_wallet, return receive.wallet->IsMine(DecodeDestination(request.first))), ISMINE_NO);

    // Keep the history, but hide old QR codes and block both Show and the context-menu shortcut.
    QVERIFY(!open || !open->isVisible());
    QVERIFY(!show->isEnabled());
    QVERIFY(receive.page.findChild<QPushButton*>("removeRequestButton")->isEnabled());
    const QModelIndex saved = table->model()->index(0, 0);
    QVERIFY(QMetaObject::invokeMethod(&receive.page, "on_recentRequestsView_doubleClicked", Q_ARG(QModelIndex, saved)));
    for (auto* dialog : receive.page.findChildren<ReceiveRequestDialog*>()) QVERIFY(!dialog->isVisible());
    QApplication::clipboard()->setText("unchanged");
    QVERIFY(QMetaObject::invokeMethod(&receive.page, "copyURI"));
    QCOMPARE(QApplication::clipboard()->text(), QString("unchanged"));
    QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);

    // Other requests still work, and the original one can be shared again when the deployment settles.
    const auto other = receive.createAddress();
    QVERIFY(other.first.substr(0, 6) == "rfec1q");
    QCOMPARE(table->model()->rowCount(), 2);
    table->selectRow(0);
    QVERIFY(show->isEnabled());
    QVERIFY(QMetaObject::invokeMethod(&receive.page, "copyURI"));
    QVERIFY(QApplication::clipboard()->text().contains(QString::fromStdString(other.first), Qt::CaseInsensitive));
    table->selectRow(1);
    QVERIFY(!show->isEnabled());
    schedule("p2mr:-1:0");
    next_block();
    QVERIFY(show->isEnabled());
    QVERIFY(QMetaObject::invokeMethod(&receive.page, "copyURI"));
    QVERIFY(QApplication::clipboard()->text().contains(QString::fromStdString(request.first), Qt::CaseInsensitive));

    // A wallet without private keys
    const auto watching = std::make_shared<CWallet>(test.m_node.chain.get(), "", CreateMockWalletDatabase());
    bool first_run;
    watching->LoadWallet(first_run);
    watching->SetWalletFlag(WALLET_FLAG_DISABLE_PRIVATE_KEYS);
    AddWallet(watching);
    WalletModel watching_model(interfaces::MakeWallet(watching), client_model, platform_style.get());
    RemoveWallet(watching, nullopt);
    ReceiveCoinsDialog page{platform_style.get()};
    page.setModel(&watching_model);
    QCOMPARE(page.findChild<QComboBox*>("addressType")->itemText(entry), QString("P2MR (rfec1z) - not available"));
    QCOMPARE(page.findChild<QLabel*>("p2mrNotice")->text(), QString("P2MR addresses are not available in a wallet without private keys."));
}

//! A wallet that the node loaded while its chain had no tip (the first start of a data directory, a start with
//! -reindex) has no last block until its first block reaches it, and the GUI opens the wallet as soon as start-up
//! has finished, which can be earlier. Opening such a wallet, with a coinbase and a payment in it, works: the
//! Overview page shows no balance, the transaction list shows both transactions as outside the chain, the details
//! of one can be read, and the balance poll finds nothing new. Once the wallet's blocks have arrived, the next poll
//! brings the page and the list up to date.
void WalletTests::walletBeforeFirstBlock()
{
    if (SkipOnMacMinimal()) return;
    TestChain100Setup test;
    m_node.setContext(&test.m_node);
    const std::unique_ptr<const PlatformStyle> platform_style{PlatformStyle::instantiate("other")};

    // The wallet's file says that the coinbase and the payment are in a block, and the node's chain does not hold
    // that block when the wallet is loaded: the wallet makes both unconfirmed, and it has no last block.
    auto wallet = std::make_shared<CWallet>(test.m_node.chain.get(), "", CreateMockWalletDatabase());
    bool first_run;
    wallet->LoadWallet(first_run);
    const CTransactionRef coinbase = test.m_coinbase_txns[0];
    CMutableTransaction payment;
    payment.vin.emplace_back(COutPoint(coinbase->GetHash(), 0));
    payment.vout.emplace_back(1 * COIN, GetScriptForDestination(PKHash()));
    const uint256 payment_hash = payment.GetHash();
    {
        auto spk_man = wallet->GetOrCreateLegacyScriptPubKeyMan();
        LOCK2(wallet->cs_wallet, spk_man->cs_KeyStore);
        spk_man->AddKeyPubKey(test.coinbaseKey, test.coinbaseKey.GetPubKey());
    }
    {
        LOCK(wallet->cs_wallet);
        for (const CTransactionRef& tx : {coinbase, MakeTransactionRef(payment)}) {
            QVERIFY(wallet->LoadToWallet(tx->GetHash(), [&](CWalletTx& wtx, bool) {
                wtx.SetTx(tx);
                wtx.m_confirm = {CWalletTx::Status::CONFIRMED, 1, uint256S("01"), 0};
                return true;
            }));
            QVERIFY(wallet->mapWallet.at(tx->GetHash()).isUnconfirmed());
        }
        QVERIFY(!wallet->HasLastBlock());
    }

    OptionsModel options_model;
    ClientModel client_model{m_node, &options_model};
    OverviewOfWallet overview{wallet, client_model, platform_style.get()};
    TransactionView transaction_view{platform_style.get()};
    transaction_view.setModel(overview.model.get());
    TransactionTableModel& table = *overview.model->getTransactionTableModel();
    const auto status_of = [&](const uint256& txid) {
        const QModelIndex row = FindTx(table, txid);
        return row.isValid() ? table.data(row, TransactionTableModel::StatusRole).toInt() : -1;
    };
    const auto shows_no_balance = [&] {
        return overview.text("labelBalance") == overview.amount(0) && overview.text("labelUnconfirmed") == overview.amount(0) &&
               overview.text("labelTotal") == overview.amount(0) && overview.shownImmatureRow().isEmpty();
    };

    QVERIFY(shows_no_balance());
    QCOMPARE(table.rowCount({}), 2);
    QCOMPARE(status_of(coinbase->GetHash()), int(WalletTxStatus::NotAccepted));
    QCOMPARE(status_of(payment_hash), int(WalletTxStatus::Unconfirmed));
    const QString details = table.data(FindTx(table, coinbase->GetHash()), TransactionTableModel::LongDescriptionRole).toString();
    QVERIFY2(details.contains("0/unconfirmed, not in memory pool"), qPrintable(details));
    overview.model->pollBalanceChanged();
    QVERIFY(shows_no_balance());

    // The wallet's blocks arrive: the genesis block first, then the block with the wallet's coinbase.
    for (const int height : {0, 1}) {
        CBlock block;
        QVERIFY(ReadBlockFromDisk(block, WITH_LOCK(cs_main, return ::ChainActive()[height]), Params().GetConsensus()));
        wallet->blockConnected(block, height);
        QApplication::processEvents();
        overview.model->pollBalanceChanged();
        if (height == 0) QVERIFY(shows_no_balance());
    }
    QCOMPARE(overview.shownImmatureRow(), IMMATURE_ROW_ONE_COLUMN);
    QCOMPARE(overview.text("labelImmature"), overview.amount(coinbase->GetValueOut()));
    QCOMPARE(overview.text("labelTotal"), overview.amount(coinbase->GetValueOut()));
    QCOMPARE(status_of(coinbase->GetHash()), int(WalletTxStatus::Immature));
    QCOMPARE(status_of(payment_hash), int(WalletTxStatus::Unconfirmed));
}

void WalletTests::opReturnOutputs()
{
#ifdef Q_OS_MAC
    if (QApplication::platformName() == "minimal") {
        // As in walletTests above.
        QWARN("Skipping WalletTests on mac build with 'minimal' platform set due to Qt bugs.");
        return;
    }
#endif
    TestOpReturnOutputs(m_node);
}

//! The program deletes the client model when it starts to shut down, before it unloads the wallets. No wallet's model
//! may use it from then on: neither that of a wallet loaded a moment before, which has no page yet, nor that of a
//! wallet that finishes loading only then.
void WalletTests::walletLoadedAtShutdown()
{
    if (SkipOnMacMinimal()) return;
    TestChain100Setup test;
    m_node.setContext(&test.m_node);
    const std::unique_ptr<interfaces::WalletClient> wallet_client{interfaces::MakeWalletClient(*test.m_node.chain, *test.m_node.args)};
    test.m_node.wallet_client = wallet_client.get();
    const auto load_wallet = [&](const std::string& name) {
        auto wallet = std::make_shared<CWallet>(test.m_node.chain.get(), name, CreateMockWalletDatabase());
        bool first_run;
        wallet->LoadWallet(first_run);
        return interfaces::MakeWallet(wallet);
    };
    const std::unique_ptr<const PlatformStyle> platform_style{PlatformStyle::instantiate("other")};
    OptionsModel options_model;
    std::unique_ptr<ClientModel> client_model{new ClientModel{m_node, &options_model}};
    WalletController controller{*client_model, platform_style.get(), nullptr};
    // Most wallets are loaded by another thread than the one of the window.
    std::thread{[&] { controller.getOrCreateWallet(load_wallet("before")); }}.join();
    QCOMPARE(controller.getOpenWallets().size(), size_t{1});

    client_model.reset();

    // The model of a new wallet starts to poll the balance through a queued call.
    QCoreApplication::processEvents();
    const QList<QTimer*> timers{controller.findChildren<QTimer*>()};
    QCOMPARE(timers.size(), 1);
    QVERIFY(!timers[0]->isActive());
    QVERIFY(!controller.getOrCreateWallet(load_wallet("after")));
    QCOMPARE(controller.getOpenWallets().size(), size_t{1});
}

//! "Open Wallet" and "Create Wallet" in the menu work in a thread of their own, which may still be busy when the program
//! shuts down. No box may ask for an answer then, no window may keep the node from unloading its wallets, and the node
//! may only end after that thread.
void WalletTests::walletOpenedAtShutdown()
{
    if (SkipOnMacMinimal()) return;
    TestChain100Setup test;
    m_node.setContext(&test.m_node);
    const std::unique_ptr<interfaces::WalletClient> wallet_client{interfaces::MakeWalletClient(*test.m_node.chain, *test.m_node.args)};
    test.m_node.wallet_client = wallet_client.get();
    const auto wallet = std::make_shared<CWallet>(test.m_node.chain.get(), "open", CreateMockWalletDatabase());
    bool first_run;
    wallet->LoadWallet(first_run);
    const std::unique_ptr<const PlatformStyle> platform_style{PlatformStyle::instantiate("other")};
    OptionsModel options_model;
    std::unique_ptr<ClientModel> client_model{new ClientModel{m_node, &options_model}};
    QSemaphore busy, go_on;
    QObject work;
    WalletController controller{*client_model, platform_style.get(), nullptr};
    QVERIFY(controller.getOrCreateWallet(interfaces::MakeWallet(wallet)));

    QThread* const thread{controller.findChild<QThread*>()};
    QVERIFY(thread);
    work.moveToThread(thread);
    const auto keep_thread_busy = [&] {
        QTimer::singleShot(0, &work, [&] { busy.release(); go_on.tryAcquire(1, 60000); });
        busy.acquire();
    };
    bool asked{false};
    QTimer close_boxes;
    connect(&close_boxes, &QTimer::timeout, [&] {
        for (QWidget* const box : QApplication::topLevelWidgets()) {
            if (!qobject_cast<QMessageBox*>(box) || !box->isVisible()) continue;
            asked = true;
            box->close();
        }
    });
    close_boxes.start(10);

    // The program starts to shut down while a wallet is being opened. There is no such wallet, but nobody is told.
    std::unique_ptr<QWidget> window{new QWidget};
    keep_thread_busy();
    (new OpenWalletActivity{&controller, window.get()})->open("none");
    QCOMPARE(window->findChildren<QProgressDialog*>().size(), 1);
    client_model.reset();
    go_on.release();
    QTRY_COMPARE(window->findChildren<QProgressDialog*>().size(), 0);
    QVERIFY(!asked);

    // The node unloads its wallets while a window is open that lets nobody use the others.
    keep_thread_busy();
    OpenWalletActivity* const activity{new OpenWalletActivity{&controller, window.get()}};
    activity->open("none");
    window->findChild<QProgressDialog*>()->show();
    QVERIFY(QApplication::activeModalWidget());
    wallet->NotifyUnload();
    QCoreApplication::processEvents();
    QCOMPARE(controller.getOpenWallets().size(), size_t{0});

    // The thread ends when it is done with its work, and not before.
    QCOMPARE(controller.endActivities(), thread);
    QVERIFY(!thread->wait(50));
    go_on.release();
    QVERIFY(thread->wait(60000));

    // The program deletes the window first, and the progress dialog with it.
    window.reset();
    delete activity;
}

//! With a fresh settings store the option is off and is stored as off, and the Overview page of a wallet with private
//! keys and watch-only funds shows one column: the spendable amounts, and none of the watch-only column.
void WalletTests::watchOnlyHiddenByDefault()
{
    if (SkipOnMacMinimal()) return;
    QVERIFY(ClearSettings());
    WatchOnlyChain chain{m_node};
    OptionsModel options_model;
    QVERIFY(!options_model.getShowWatchOnlyBalances());
    QVERIFY(QSettings{}.contains(SHOW_WATCH_ONLY_KEY));
    QCOMPARE(QSettings{}.value(SHOW_WATCH_ONLY_KEY).toBool(), false);
    ClientModel client_model{m_node, &options_model};

    OverviewOfWallet overview{chain.MakeWallet(/*with_keys=*/true, {chain.watched_script}), client_model, chain.platform_style.get()};
    const interfaces::WalletBalances balances{overview.model->wallet().getBalances()};
    QVERIFY(balances.watch_only_balance > 0 && balances.immature_watch_only_balance > 0);
    QCOMPARE(overview.shownWatchOnlyColumn(), QStringList{});
    QCOMPARE(overview.text("labelBalance"), overview.amount(balances.balance));
    QCOMPARE(overview.text("labelTotal"), overview.amount(balances.balance + balances.unconfirmed_balance + balances.immature_balance));
}

//! Settings stored by a version without the option, here with coin control on: the option is off and is now stored
//! as off, and the other settings stay as they were; the Overview page shows one column.
void WalletTests::watchOnlyHiddenAfterUpgrade()
{
    if (SkipOnMacMinimal()) return;
    QVERIFY(ClearSettings());
    {
        QSettings settings;
        settings.setValue("nSettingsVersion", 3030000); // Ferrite Core 3.3.0
        settings.setValue("fCoinControlFeatures", true);
    }
    WatchOnlyChain chain{m_node};
    OptionsModel options_model;
    QVERIFY(!options_model.getShowWatchOnlyBalances());
    QVERIFY(QSettings{}.contains(SHOW_WATCH_ONLY_KEY));
    QCOMPARE(QSettings{}.value(SHOW_WATCH_ONLY_KEY).toBool(), false);
    QVERIFY(options_model.getCoinControlFeatures());
    ClientModel client_model{m_node, &options_model};
    OverviewOfWallet overview{chain.MakeWallet(/*with_keys=*/true, {chain.watched_script}), client_model, chain.platform_style.get()};
    QCOMPARE(overview.shownWatchOnlyColumn(), QStringList{});
}

//! Turning the option on shows the whole watch-only column at once, with the wallet's amounts, and stores the choice,
//! which the next start reads; turning it off hides the column again and stores that.
void WalletTests::watchOnlyShownWhenEnabled()
{
    if (SkipOnMacMinimal()) return;
    QVERIFY(ClearSettings());
    WatchOnlyChain chain{m_node};
    const std::shared_ptr<CWallet> wallet{chain.MakeWallet(/*with_keys=*/true, {chain.watched_script})};
    {
        OptionsModel options_model;
        ClientModel client_model{m_node, &options_model};
        OverviewOfWallet overview{wallet, client_model, chain.platform_style.get()};
        QCOMPARE(overview.shownWatchOnlyColumn(), QStringList{});

        SetShowWatchOnly(options_model, true);
        QCOMPARE(overview.shownWatchOnlyColumn(), WATCH_ONLY_COLUMN);
        const interfaces::WalletBalances balances{overview.model->wallet().getBalances()};
        QCOMPARE(overview.text("labelBalance"), overview.amount(balances.balance));
        QCOMPARE(overview.text("labelWatchAvailable"), overview.amount(balances.watch_only_balance));
        QCOMPARE(overview.text("labelWatchPending"), overview.amount(balances.unconfirmed_watch_only_balance));
        QCOMPARE(overview.text("labelWatchImmature"), overview.amount(balances.immature_watch_only_balance));
        QCOMPARE(overview.text("labelWatchTotal"), overview.amount(balances.watch_only_balance + balances.unconfirmed_watch_only_balance + balances.immature_watch_only_balance));
        QCOMPARE(QSettings{}.value(SHOW_WATCH_ONLY_KEY).toBool(), true);
    }
    // The next start.
    OptionsModel options_model;
    QVERIFY(options_model.getShowWatchOnlyBalances());
    ClientModel client_model{m_node, &options_model};
    OverviewOfWallet overview{wallet, client_model, chain.platform_style.get()};
    QCOMPARE(overview.shownWatchOnlyColumn(), WATCH_ONLY_COLUMN);

    SetShowWatchOnly(options_model, false);
    QCOMPARE(overview.shownWatchOnlyColumn(), QStringList{});
    QCOMPARE(QSettings{}.value(SHOW_WATCH_ONLY_KEY).toBool(), false);
}

//! While the watch-only column is hidden, an immature watch-only amount does not show, and does not make the Immature
//! row appear, also when the balances come again; an immature spendable amount still does. While the column is shown,
//! either amount shows the row.
void WalletTests::immatureRowFollows()
{
    if (SkipOnMacMinimal()) return;
    QVERIFY(ClearSettings());
    WatchOnlyChain chain{m_node};
    OptionsModel options_model;
    ClientModel client_model{m_node, &options_model};
    OverviewOfWallet overview{chain.MakeWallet(/*with_keys=*/true, {chain.watched_script}), client_model, chain.platform_style.get()};
    const interfaces::WalletBalances balances{overview.model->wallet().getBalances()};
    QCOMPARE(balances.immature_balance, CAmount{0});
    QVERIFY(balances.immature_watch_only_balance > 0);

    QCOMPARE(overview.shownImmatureRow(), QStringList{});
    Q_EMIT overview.model->balanceChanged(balances);
    QCOMPARE(overview.shownImmatureRow(), QStringList{});
    Q_EMIT overview.model->balanceChanged(Balances(/*immature=*/COIN, 0, 0, /*immature_watch_only=*/COIN));
    QCOMPARE(overview.shownImmatureRow(), IMMATURE_ROW_ONE_COLUMN);

    SetShowWatchOnly(options_model, true);
    QCOMPARE(overview.shownImmatureRow(), IMMATURE_ROW);
    Q_EMIT overview.model->balanceChanged(balances);
    QCOMPARE(overview.shownImmatureRow(), IMMATURE_ROW);
    Q_EMIT overview.model->balanceChanged(Balances(0, COIN, 0, 0));
    QCOMPARE(overview.shownImmatureRow(), QStringList{});

    SetShowWatchOnly(options_model, false);
    Q_EMIT overview.model->balanceChanged(balances);
    QCOMPARE(overview.shownImmatureRow(), QStringList{});
}

//! The line under Total that says the watch-only balances are hidden: shown while the option hides the column of a
//! wallet with private keys and any watch-only amount is not zero, and never with an amount in it; not shown when the
//! option is on, when the watch-only amounts are zero, in privacy mode, or for a wallet without private keys or
//! without watch-only addresses.
void WalletTests::hintWhenHidden()
{
    if (SkipOnMacMinimal()) return;
    QVERIFY(ClearSettings());
    WatchOnlyChain chain{m_node};
    OptionsModel options_model;
    ClientModel client_model{m_node, &options_model};
    OverviewOfWallet overview{chain.MakeWallet(/*with_keys=*/true, {chain.watched_script}), client_model, chain.platform_style.get()};
    const interfaces::WalletBalances balances{overview.model->wallet().getBalances()};
    QVERIFY(overview.shown("labelWatchHidden"));
    // The hint shows no amount: it holds no digit. (No QRegularExpression: the Qt of release builds has none.)
    const QString hint{overview.text("labelWatchHidden")};
    QVERIFY(std::none_of(hint.begin(), hint.end(), [](QChar c) { return c.isDigit(); }));

    // Each watch-only amount alone shows it; none does not.
    for (const interfaces::WalletBalances& one : {Balances(0, COIN, 0, 0), Balances(0, 0, COIN, 0), Balances(0, 0, 0, COIN)}) {
        Q_EMIT overview.model->balanceChanged(one);
        QVERIFY(overview.shown("labelWatchHidden"));
    }
    Q_EMIT overview.model->balanceChanged(Balances(COIN, 0, 0, 0));
    QVERIFY(!overview.shown("labelWatchHidden"));
    Q_EMIT overview.model->balanceChanged(balances);
    QVERIFY(overview.shown("labelWatchHidden"));

    overview.page.setPrivacy(true);
    QVERIFY(!overview.shown("labelWatchHidden"));
    overview.page.setPrivacy(false);
    QVERIFY(overview.shown("labelWatchHidden"));

    SetShowWatchOnly(options_model, true);
    QVERIFY(!overview.shown("labelWatchHidden"));
    SetShowWatchOnly(options_model, false);
    QVERIFY(overview.shown("labelWatchHidden"));

    // Wallets whose watch-only amounts are zero, that have no private keys, or that have no watch-only address.
    for (const auto& wallet : {chain.MakeWallet(/*with_keys=*/true, {chain.unpaid_script}),
             chain.MakeWallet(/*with_keys=*/false, {chain.watched_script}), chain.MakeWallet(/*with_keys=*/true, {})}) {
        OverviewOfWallet other{wallet, client_model, chain.platform_style.get()};
        QVERIFY(!other.shown("labelWatchHidden"));
    }
}

//! A wallet without private keys shows its watch-only balances in its one column, Immature row included, whether the
//! option is on or off, and the Send page calls its balance "Watch-only balance:".
void WalletTests::watchOnlyWalletUnchanged()
{
    if (SkipOnMacMinimal()) return;
    QVERIFY(ClearSettings());
    WatchOnlyChain chain{m_node};
    OptionsModel options_model;
    ClientModel client_model{m_node, &options_model};
    OverviewOfWallet overview{chain.MakeWallet(/*with_keys=*/false, {chain.watched_script}), client_model, chain.platform_style.get()};
    const interfaces::WalletBalances balances{overview.model->wallet().getBalances()};
    QVERIFY(balances.watch_only_balance > 0 && balances.immature_watch_only_balance > 0);
    for (const bool show : {false, true}) {
        SetShowWatchOnly(options_model, show);
        QCOMPARE(overview.shownWatchOnlyColumn(), QStringList{});
        QCOMPARE(overview.text("labelBalance"), overview.amount(balances.watch_only_balance));
        QCOMPARE(overview.text("labelImmature"), overview.amount(balances.immature_watch_only_balance));
        QCOMPARE(overview.text("labelTotal"), overview.amount(balances.watch_only_balance + balances.unconfirmed_watch_only_balance + balances.immature_watch_only_balance));
        QCOMPARE(overview.shownImmatureRow(), IMMATURE_ROW_ONE_COLUMN);
        QVERIFY(!overview.shown("labelWatchHidden"));

        SendCoinsDialog send_page(chain.platform_style.get());
        send_page.setModel(overview.model.get());
        QCOMPARE(send_page.findChild<QLabel*>("labelBalanceName")->text(), QString("Watch-only balance:"));
        QCOMPARE(send_page.findChild<QLabel*>("labelBalance")->text(), BitcoinUnits::formatWithUnit(options_model.getDisplayUnit(), balances.watch_only_balance));
    }
}

//! A wallet without watch-only addresses shows one column also with the option on.
void WalletTests::noWatchOnlyNoColumn()
{
    if (SkipOnMacMinimal()) return;
    QVERIFY(ClearSettings());
    WatchOnlyChain chain{m_node};
    OptionsModel options_model;
    SetShowWatchOnly(options_model, true);
    ClientModel client_model{m_node, &options_model};
    OverviewOfWallet overview{chain.MakeWallet(/*with_keys=*/true, {}), client_model, chain.platform_style.get()};
    QCOMPARE(overview.shownWatchOnlyColumn(), QStringList{});
    QVERIFY(!overview.shown("labelWatchHidden"));
    QCOMPARE(overview.text("labelBalance"), overview.amount(overview.model->wallet().getBalance()));
}

void WalletTests::confirmedAmountsArePaid()
{
    if (SkipOnMacMinimal()) return;
    TestConfirmedAmounts(m_node);
}

void WalletTests::psbtWithUnknownCoin()
{
    if (SkipOnMacMinimal()) return;
    TestPSBTWithUnknownCoin(m_node);
}

void WalletTests::sendPageRunsNoEventLoop()
{
    if (SkipOnMacMinimal()) return;
    TestSendPageRunsNoEventLoop();
}

void WalletTests::resetWithoutAnswer()
{
    if (SkipOnMacMinimal()) return;
    TestResetWithoutAnswer(m_node);
}

void WalletTests::unsignedPaymentWithoutAnswer()
{
    if (SkipOnMacMinimal()) return;
    TestUnsignedPaymentWithoutAnswer(m_node);
}

//! The check box on the Wallet tab of the Options dialog reads and writes the option: it shows the stored value;
//! ticking it changes nothing until OK, Cancel keeps the option and the settings as they were, and OK stores the box's
//! value and the Overview page follows at once. A dialog without the Wallet tab (-disablewallet) leaves the option as
//! it is. Options > Reset, which takes effect at the next start, and -resetguisettings turn the option off again.
void WalletTests::optionsDialogMaps()
{
    if (SkipOnMacMinimal()) return;
    QVERIFY(ClearSettings());
    WatchOnlyChain chain{m_node};
    OptionsModel options_model;
    // The dialog asks the node for its proxies, and OK passes the UPnP choice to the node.
    options_model.setNode(m_node);
    ClientModel client_model{m_node, &options_model};
    OverviewOfWallet overview{chain.MakeWallet(/*with_keys=*/true, {chain.watched_script}), client_model, chain.platform_style.get()};
    for (const bool show : {false, true}) {
        SetShowWatchOnly(options_model, show);
        OptionsDialog dialog{nullptr, /*enableWallet=*/true};
        dialog.setModel(&options_model);
        QCheckBox* box{dialog.findChild<QCheckBox*>("showWatchOnlyBalances")};
        QVERIFY(box->isVisibleTo(dialog.findChild<QWidget*>("tabWallet")));
        QCOMPARE(box->isChecked(), show);
        QCOMPARE(dialog.findChild<QDataWidgetMapper*>()->mappedSection(box), int{OptionsModel::ShowWatchOnlyBalances});
    }
    SetShowWatchOnly(options_model, false);

    {
        OptionsDialog dialog{nullptr, /*enableWallet=*/true};
        dialog.setModel(&options_model);
        dialog.findChild<QCheckBox*>("showWatchOnlyBalances")->setChecked(true);
        QVERIFY(!options_model.getShowWatchOnlyBalances());
        dialog.findChild<QPushButton*>("cancelButton")->click();
        QVERIFY(!options_model.getShowWatchOnlyBalances());
        QCOMPARE(QSettings{}.value(SHOW_WATCH_ONLY_KEY).toBool(), false);
        QCOMPARE(overview.shownWatchOnlyColumn(), QStringList{});
    }
    for (const bool show : {true, false}) {
        OptionsDialog dialog{nullptr, /*enableWallet=*/true};
        dialog.setModel(&options_model);
        QCheckBox* box{dialog.findChild<QCheckBox*>("showWatchOnlyBalances")};
        QCOMPARE(box->isChecked(), !show);
        box->setChecked(show);
        dialog.findChild<QPushButton*>("okButton")->click();
        QCOMPARE(options_model.getShowWatchOnlyBalances(), show);
        QCOMPARE(QSettings{}.value(SHOW_WATCH_ONLY_KEY).toBool(), show);
        QCOMPARE(overview.shownWatchOnlyColumn(), show ? WATCH_ONLY_COLUMN : QStringList{});
        QCOMPARE(overview.shown("labelWatchHidden"), !show);
    }
    {
        SetShowWatchOnly(options_model, true);
        OptionsDialog dialog{nullptr, /*enableWallet=*/false};
        dialog.setModel(&options_model);
        dialog.findChild<QPushButton*>("okButton")->click();
        QVERIFY(options_model.getShowWatchOnlyBalances());
    }

    // After Options > Reset, or with -resetguisettings, the next start makes its options model with resetSettings.
    OptionsModel reset_model{nullptr, /*resetSettings=*/true};
    QVERIFY(!reset_model.getShowWatchOnlyBalances());
    QVERIFY(QSettings{}.contains(SHOW_WATCH_ONLY_KEY));
    QCOMPARE(QSettings{}.value(SHOW_WATCH_ONLY_KEY).toBool(), false);
}

//! The page follows the wallet's watch-only addresses while it is open, through the wallet's own notification
//! (WalletModel::notifyWatchonlyChanged): with the option on, the column appears at once when the wallet gets a
//! watch-only address and goes when it loses it; with the option off, an added address whose funds are found brings
//! the line under Total with the next balances, and removing the last address takes the line away at once.
void WalletTests::columnFollowsWatchOnlyAddresses()
{
    if (SkipOnMacMinimal()) return;
    QVERIFY(ClearSettings());
    WatchOnlyChain chain{m_node};
    OptionsModel options_model;
    ClientModel client_model{m_node, &options_model};
    const std::shared_ptr<CWallet> wallet{chain.MakeWallet(/*with_keys=*/true, {})};
    OverviewOfWallet overview{wallet, client_model, chain.platform_style.get()};
    LegacyScriptPubKeyMan* spk_man{wallet->GetLegacyScriptPubKeyMan()};
    // An address without funds shows the column without its Immature amount, which shows only when it is not zero.
    QStringList column_without_immature{WATCH_ONLY_COLUMN};
    column_without_immature.removeAll("labelWatchImmature");

    SetShowWatchOnly(options_model, true);
    QCOMPARE(overview.shownWatchOnlyColumn(), QStringList{});
    {
        LOCK2(wallet->cs_wallet, spk_man->cs_KeyStore);
        QVERIFY(spk_man->AddWatchOnly(chain.unpaid_script, 1 /* creation time: unknown */));
    }
    // The wallet's notification reaches the page through a queued call.
    QCoreApplication::processEvents();
    QCOMPARE(overview.shownWatchOnlyColumn(), column_without_immature);
    QVERIFY(!overview.shown("labelWatchHidden"));
    QVERIFY(spk_man->RemoveWatchOnly(chain.unpaid_script));
    QCoreApplication::processEvents();
    QCOMPARE(overview.shownWatchOnlyColumn(), QStringList{});

    SetShowWatchOnly(options_model, false);
    {
        LOCK2(wallet->cs_wallet, spk_man->cs_KeyStore);
        QVERIFY(spk_man->AddWatchOnly(chain.watched_script, 1 /* creation time: unknown */));
    }
    QCoreApplication::processEvents();
    QVERIFY(!overview.shown("labelWatchHidden"));
    {
        WalletRescanReserver reserver(*wallet);
        reserver.reserve();
        const CWallet::ScanResult result = wallet->ScanForWalletTransactions(Params().GetConsensus().hashGenesisBlock, 0 /* block height */, {} /* max height */, reserver, true /* fUpdate */);
        QCOMPARE(result.status, CWallet::ScanResult::SUCCESS);
    }
    // The rescan's transactions reach the model through queued calls; then the model's poll emits the balances.
    QCoreApplication::processEvents();
    overview.model->pollBalanceChanged();
    QVERIFY(overview.model->wallet().getBalances().watch_only_balance > 0);
    QVERIFY(overview.shown("labelWatchHidden"));
    QCOMPARE(overview.shownWatchOnlyColumn(), QStringList{});
    QVERIFY(spk_man->RemoveWatchOnly(chain.watched_script));
    QCoreApplication::processEvents();
    QVERIFY(!overview.shown("labelWatchHidden"));
    QCOMPARE(overview.shownWatchOnlyColumn(), QStringList{});
}

//! The Transactions tab keeps its watch-only column and filter whatever the option says.
void WalletTests::transactionsTabUnchanged()
{
    if (SkipOnMacMinimal()) return;
    QVERIFY(ClearSettings());
    WatchOnlyChain chain{m_node};
    OptionsModel options_model;
    ClientModel client_model{m_node, &options_model};
    OverviewOfWallet overview{chain.MakeWallet(/*with_keys=*/true, {chain.watched_script}), client_model, chain.platform_style.get()};
    TransactionView view{chain.platform_style.get()};
    view.setModel(overview.model.get());
    const QTableView* table{view.findChild<QTableView*>("transactionView")};
    const QComboBox* filter{nullptr};
    for (const QComboBox* box : view.findChildren<QComboBox*>()) {
        if (box->findData(TransactionFilterProxy::WatchOnlyFilter_Yes) != -1) filter = box;
    }
    QVERIFY(filter);
    for (const bool show : {false, true, false}) {
        SetShowWatchOnly(options_model, show);
        QVERIFY(!table->isColumnHidden(TransactionTableModel::Watchonly));
        QVERIFY(filter->isVisibleTo(&view));
    }
}

void WalletTests::unsignedPaymentToMWEB()
{
    TestUnsignedPaymentToMWEB(m_node);
}

//! The wallet erases an entry, as removeprunedfunds does, while the transaction list shows it. The list hears of that
//! through a queued call, so the entry's row stays for a moment. Until the call has run, the row's details say that
//! the transaction is no longer in the wallet, its hex is empty, and its ID, tooltip and copied text come from what
//! the list kept; nothing reads the erased entry. Then the row goes.
void WalletTests::entryRemovedWhileListed()
{
    if (SkipOnMacMinimal()) return;
    WatchOnlyChain chain{m_node};
    const std::shared_ptr<CWallet> wallet{chain.MakeWallet(/*with_keys=*/true, {})};
    OptionsModel options_model;
    ClientModel client_model{m_node, &options_model};
    AddWallet(wallet);
    WalletModel wallet_model{interfaces::MakeWallet(wallet), client_model, chain.platform_style.get()};
    RemoveWallet(wallet, nullopt);
    const TransactionTableModel& list{*wallet_model.getTransactionTableModel()};
    const int rows{list.rowCount({})};
    QVERIFY(rows > 0);
    const QModelIndex row{list.index(0, TransactionTableModel::ToAddress)};
    const QString id{row.data(TransactionTableModel::TxHashRole).toString()};
    const uint256 txid{uint256S(id.toStdString())};
    const QString gone{"This transaction is no longer in the wallet."};
    // While the wallet has the entry, the details are those of the transaction.
    const QString details{row.data(TransactionTableModel::LongDescriptionRole).toString()};
    QVERIFY(details.contains(id));
    QVERIFY(!details.contains(gone));
    QVERIFY(!row.data(TransactionTableModel::TxHexRole).toString().isEmpty());
    const QString tooltip{row.data(Qt::ToolTipRole).toString()};
    const QString copied{row.data(TransactionTableModel::TxPlainTextRole).toString()};
    {
        LOCK(wallet->cs_wallet);
        std::vector<uint256> erase{txid};
        std::vector<uint256> erased;
        QCOMPARE(wallet->ZapSelectTx(erase, erased), DBErrors::LOAD_OK);
        QCOMPARE(erased.size(), size_t{1});
    }
    // The list has not handled the notification yet: the row is still there.
    QCOMPARE(list.rowCount({}), rows);
    QCOMPARE(row.data(TransactionTableModel::LongDescriptionRole).toString(), "<html>" + gone + "</html>");
    QVERIFY(row.data(TransactionTableModel::TxHexRole).toString().isEmpty());
    QCOMPARE(row.data(TransactionTableModel::TxHashRole).toString(), id);
    QCOMPARE(row.data(Qt::ToolTipRole).toString(), tooltip);
    QCOMPARE(row.data(TransactionTableModel::TxPlainTextRole).toString(), copied);
    QCoreApplication::processEvents();
    QVERIFY(list.rowCount({}) < rows);
    QVERIFY(!FindTx(list, txid).isValid());
}

//! The rows of the transaction list are read for the first time while another thread holds the wallet's lock, as a
//! rescan or a block being connected does. The list cannot read their status then, and shows each row as an
//! unconfirmed transaction, its amount in brackets, until it gets the lock: then the rows show their own status.
void WalletTests::statusWhileWalletIsBusy()
{
    if (SkipOnMacMinimal()) return;
    WatchOnlyChain chain{m_node};
    const std::shared_ptr<CWallet> wallet{chain.MakeWallet(/*with_keys=*/true, {})};
    OptionsModel options_model;
    ClientModel client_model{m_node, &options_model};
    AddWallet(wallet);
    WalletModel wallet_model{interfaces::MakeWallet(wallet), client_model, chain.platform_style.get()};
    RemoveWallet(wallet, nullopt);
    const TransactionTableModel& list{*wallet_model.getTransactionTableModel()};
    const int rows{list.rowCount({})};
    QVERIFY(rows > 0);
    const auto status = [&](int row) { return list.index(row, TransactionTableModel::Status).data(TransactionTableModel::StatusRole).toInt(); };
    const auto amount = [&](int row) { return list.index(row, TransactionTableModel::Amount).data().toString(); };
    const auto tooltip = [&](int row) { return list.index(row, TransactionTableModel::Status).data(Qt::ToolTipRole).toString(); };
    std::vector<int> busy_status;
    QStringList busy_amounts;
    QStringList busy_tooltips;
    {
        // Another thread holds the wallet's lock while this one reads every row for the first time.
        std::promise<void> held;
        std::promise<void> release;
        std::thread holder([&] {
            LOCK(wallet->cs_wallet);
            held.set_value();
            release.get_future().wait();
        });
        held.get_future().wait();
        for (int row = 0; row < rows; ++row) {
            busy_status.push_back(status(row));
            busy_amounts << amount(row);
            busy_tooltips << tooltip(row);
        }
        release.set_value();
        holder.join();
    }
    for (int row = 0; row < rows; ++row) {
        QCOMPARE(busy_status[size_t(row)], int(WalletTxStatus::Unconfirmed));
        QVERIFY2(busy_tooltips[row].startsWith("Unconfirmed"), qPrintable(busy_tooltips[row]));
        // The chain's coinbases that pay this wallet are all mature: once read, each is confirmed and counts.
        QCOMPARE(status(row), int(WalletTxStatus::Confirmed));
        const QString counted{amount(row)};
        QVERIFY2(!counted.startsWith('['), qPrintable(counted));
        QCOMPARE(busy_amounts[row], "[" + counted + "]");
    }
}
