// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/test/fextsafetytests.h>

#include <fext/log.h>

#include <fext/text.h>
#include <qt/fext/displaytext.h>
#include <qt/fext/fexthistorydialog.h>
#include <qt/fext/fextmessageactions.h>
#include <qt/fext/fextmessagedetails.h>
#include <qt/fext/fextmessagedialog.h>
#include <qt/fext/fextmessageexport.h>
#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fextpage.h>
#include <qt/fext/fextsettingsdialog.h>
#include <qt/fext/fexttableview.h>
#include <qt/fext/fexttextview.h>
#include <qt/fext/fexttransactiondialog.h>
#include <qt/test/fexttestutil.h>
#include <test/util/opreturn.h>

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QFile>
#include <QHeaderView>
#include <QLabel>
#include <QMenu>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalSpy>
#include <QTabWidget>
#include <QTableView>
#include <QTemporaryDir>
#include <QTest>
#include <QTextEdit>
#include <QUrl>

using namespace fexttest;

namespace {

//! The text every hostile sample holds. A function, not a constant: the test library's string may not be made yet
//! when this file's constants are.
QString Marker()
{
    return QString::fromStdString(opreturn::test::HOSTILE_MARKER);
}

//! Every sample of the hostile corpus as a message, each in a block of its own, and some with links, on a page.
void AddHostileMessages(FakeRecord& record)
{
    int32_t height{0};
    for (const opreturn::test::HostileSample& sample : opreturn::test::HostileCorpus()) {
        record.AddRow({height, 0}, opreturn::test::OneDataPush(sample.bytes), Brief(uint32_t(height + 1), 1700000000));
        ++height;
    }
    for (const std::string& link : {"https://example.com/" + opreturn::test::HOSTILE_MARKER, "file:///etc/passwd " + opreturn::test::HOSTILE_MARKER,
                                    "ferrite:fe1qexample?amount=100&message=" + opreturn::test::HOSTILE_MARKER,
                                    "<a href=\"https://example.com\">" + opreturn::test::HOSTILE_MARKER + "</a>"}) {
        AddMessage(record, height, 0, link, uint32_t(height + 1));
        ++height;
    }
    record.Show({{0, height - 1}});
}

//! Every row of the page's list, in the view it shows (the table or the cards), scrolled into view once, so that each
//! cell is read and painted.
void ShowEveryRow(PageFixture& f)
{
    FextTableView& view{*f.page->shownView()};
    const int column{f.page->view() == fext::ListView::CARDS ? int(FextMessageModel::CARD_COLUMN) : int(FextMessageModel::MESSAGE_COLUMN)};
    // The rows first: the loader reads them after the page gets the index.
    QVERIFY(f.settle());
    QVERIFY(f.model().rowCount() > 0);
    for (int row = 0; row < f.model().rowCount(); ++row) {
        view.scrollTo(f.model().index(row, column));
        f.settle();
        // Painted now, whether or not the window is exposed yet (a repaint() would wait for that).
        view.viewport()->grab();
    }
}

//! Collects the Qt messages written while it lives.
class QtMessages
{
public:
    QtMessages() { s_messages = this; m_previous = qInstallMessageHandler(&Handle); }
    ~QtMessages() { qInstallMessageHandler(m_previous); s_messages = nullptr; }
    QStringList texts()
    {
        std::lock_guard<std::mutex> lock{m_mutex};
        return m_texts;
    }

private:
    static void Handle(QtMsgType type, const QMessageLogContext& context, const QString& text)
    {
        if (!s_messages) return;
        {
            std::lock_guard<std::mutex> lock{s_messages->m_mutex};
            s_messages->m_texts << text;
        }
        // On to the handler before it (the recorder of the case).
        if (s_messages->m_previous) s_messages->m_previous(type, context, text);
    }
    static QtMessages* s_messages;
    QtMessageHandler m_previous;
    std::mutex m_mutex;
    QStringList m_texts;
};
QtMessages* QtMessages::s_messages{nullptr};

} // namespace

void FextSafetyTests::init()
{
    // Each case starts with no Qt message recorded and every place of the log free to write its lines.
    m_recorder = std::make_unique<fexttest::QtMessageRecorder>();
    fext::ResetLogCountsForTest();
}

void FextSafetyTests::cleanup()
{
    const QStringList messages{m_recorder->unexpected()};
    m_recorder.reset();
    QVERIFY2(messages.isEmpty(), qPrintable("Qt complained: " + messages.join(" | ")));
}

//! Every label of the tab, with each banner shown, the chat cards and its two dialogs open, is plain text and offers
//! no link, and the tab has no widget that shows rich text.
void FextSafetyTests::widgetsArePlain()
{
    PageFixture f(false);
    QVERIFY(!f.page->findChildren<QLabel*>().isEmpty());
    AddHostileMessages(*f.record);
    f.record->SetState(opreturn::State::FAILED, opreturn::FailReason::READ_FAILED);
    f.record->EditStatus([](opreturn::RecordStatus& status) {
        status.node_known = true;
        status.initial_download = true;
        status.node_tip = 1;
        status.header_tip = 2;
    });
    f.page->attachRecord(f.record);
    f.messages();
    f.page->showView(fext::ListView::CARDS);
    f.page->openHistory();
    f.page->openSettings();
    ShowEveryRow(f);
    QVERIFY(f.page->findChild<FextHistoryDialog*>() && f.page->findChild<FextSettingsDialog*>());
    for (const QLabel* label : f.page->findChildren<QLabel*>()) {
        QCOMPARE(label->textFormat(), Qt::PlainText);
        QVERIFY(!(label->textInteractionFlags() & (Qt::LinksAccessibleByMouse | Qt::LinksAccessibleByKeyboard)));
        QVERIFY(!label->openExternalLinks());
        QVERIFY(!label->text().contains(Marker()));
    }
    // A text browser is a text edit (and the release Qt is built without text browsers).
    QVERIFY(f.page->findChildren<QTextEdit*>().isEmpty());
    QVERIFY(f.page->findChildren<QPlainTextEdit*>().isEmpty());
    Shot(*f.page, "hostile-with-banners");
}

//! No widget of the tab, of its chat cards or of its two dialogs has a part of a message in its accessible name or
//! description; the message cells' and the cards' accessible text is their display text, which went through the
//! display rules, and a card's description and header are the program's.
void FextSafetyTests::accessibleTextPlain()
{
    PageFixture f(false);
    AddHostileMessages(*f.record);
    f.page->attachRecord(f.record);
    ShowEveryRow(f);
    f.page->showView(fext::ListView::CARDS);
    ShowEveryRow(f);
    f.page->openHistory();
    f.page->openSettings();
    QVERIFY(f.page->findChild<FextHistoryDialog*>() && f.page->findChild<FextSettingsDialog*>());
    for (const QWidget* widget : f.page->findChildren<QWidget*>()) {
        QVERIFY(!widget->accessibleName().contains(Marker()));
        QVERIFY(!widget->accessibleDescription().contains(Marker()));
    }
    for (int row = 0; row < f.model().rowCount(); ++row) {
        const QModelIndex card{f.model().index(row, FextMessageModel::CARD_COLUMN)};
        QCOMPARE(card.data(Qt::AccessibleTextRole).toString(), card.data(Qt::DisplayRole).toString());
        QVERIFY(!card.data(Qt::AccessibleDescriptionRole).toString().contains(Marker()));
        QVERIFY(!card.data(FextMessageModel::CardHeaderRole).toString().contains(Marker()));
    }
    f.page->showView(fext::ListView::TABLE);
    // Every row's cells read.
    const QStringList texts{f.messages()};
    int with_marker{0};
    for (int row = 0; row < f.model().rowCount(); ++row) {
        const QModelIndex cell{f.model().index(row, FextMessageModel::MESSAGE_COLUMN)};
        QCOMPARE(cell.data(Qt::AccessibleTextRole).toString(), cell.data(Qt::DisplayRole).toString());
        if (cell.data().toString().contains(Marker())) ++with_marker;
        QVERIFY(cell.data(Qt::AccessibleDescriptionRole).toString().isEmpty());
    }
    QVERIFY(with_marker > 0);
}

//! Showing every hostile message, painting it and scrolling through the list makes Qt write no message that holds
//! any part of one (Qt's messages reach the debug log).
void FextSafetyTests::qtWarningsClean()
{
    PageFixture f(false);
    AddHostileMessages(*f.record);
    QtMessages messages;
    f.page->attachRecord(f.record);
    ShowEveryRow(f);
    f.page->resize(700, 500);
    f.settle();
    f.page->repaint();
    for (const QString& text : messages.texts()) QVERIFY2(!text.contains(Marker()), qPrintable(text));
}

//! No click, double click or key on a row that holds a link opens anything: the handlers of the web, of files and
//! of payment requests are never called.
void FextSafetyTests::nothingOpens()
{
    FextUrlCatcher catcher;
    for (const char* scheme : {"http", "https", "file", "ferrite"}) QDesktopServices::setUrlHandler(scheme, &catcher, "open");
    {
        PageFixture f(false);
        AddHostileMessages(*f.record);
        f.page->attachRecord(f.record);
        f.messages();
        FextTableView& view{*f.page->tableView()};
        for (int row = 0; row < f.model().rowCount(); ++row) {
            const QModelIndex cell{f.model().index(row, FextMessageModel::MESSAGE_COLUMN)};
            view.scrollTo(cell);
            const QPoint centre{view.visualRect(cell).center()};
            QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::NoModifier, centre);
            QTest::mouseDClick(view.viewport(), Qt::LeftButton, Qt::NoModifier, centre);
            QTest::keyClick(&view, Qt::Key_Return);
            QTest::keyClick(&view, Qt::Key_Space);
        }
        f.settle();
    }
    for (const char* scheme : {"http", "https", "file", "ferrite"}) QDesktopServices::unsetUrlHandler(scheme);
    QVERIFY(catcher.urls.isEmpty());
}

//! Nothing can be dragged out of the list, and nothing dropped into it.
void FextSafetyTests::dragAndDropRefused()
{
    PageFixture f(false);
    AddHostileMessages(*f.record);
    f.page->attachRecord(f.record);
    f.messages();
    const FextTableView& view{*f.page->tableView()};
    QVERIFY(!view.dragEnabled());
    QVERIFY(!view.acceptDrops());
    QVERIFY(!view.viewport()->acceptDrops());
    QCOMPARE(view.dragDropMode(), QAbstractItemView::NoDragDrop);
    for (int row = 0; row < f.model().rowCount(); ++row) {
        const Qt::ItemFlags flags{f.model().flags(f.model().index(row, FextMessageModel::MESSAGE_COLUMN))};
        QVERIFY(!(flags & (Qt::ItemIsDragEnabled | Qt::ItemIsDropEnabled | Qt::ItemIsEditable)));
    }
}

// ---- the details window, the transaction view, the row menu and copying ----

namespace {

//! The hostile messages, each with its transaction as the index keeps it: the message, and a payment back to the
//! payer.
void AddHostileMessagesWithTransactions(FakeRecord& record)
{
    AddHostileMessages(record);
    const opreturn::VisibilityRef visibility{record.getVisibility()};
    for (int32_t height = 0; height <= visibility->live_tip; ++height) {
        opreturn::RowView row;
        if (record.readRow({height, 0}, row, visibility) != opreturn::ReadResult::FOUND) continue;
        opreturn::TxView view;
        view.key = {height, 0};
        view.txid = row.tx.txid;
        view.size = 200;
        view.vsize = 200;
        view.weight = 800;
        view.fee = 1000;
        opreturn::TxInView in;
        in.prevout = COutPoint(Txid(uint32_t(height) + 1000), 0);
        in.spent_state = opreturn::SpentState::KNOWN;
        in.spent = Coin(CTxOut(10000, row.tx.paid_by), 1, false, false);
        in.spent_script_size = uint32_t(row.tx.paid_by.size());
        view.vin.push_back(in);
        opreturn::TxOutView message;
        message.is_row = true;
        message.script = CScript(row.script_prefix.begin(), row.script_prefix.end());
        message.script_size = row.script_size;
        view.vout.push_back(message);
        opreturn::TxOutView change;
        change.value = 9000;
        change.script = row.tx.paid_by;
        change.script_size = uint32_t(row.tx.paid_by.size());
        view.vout.push_back(change);
        record.AddTransaction(view);
    }
}

//! Opens the details window and the transaction view of a row and waits for their reads; shows the hex tab.
std::pair<FextMessageDialog*, FextTransactionDialog*> OpenWindows(PageFixture& f, int row)
{
    FextMessageActions& actions{*f.page->messageActions()};
    const FextRowData* const data{f.model().rowDataAt(row)};
    if (!data) return {nullptr, nullptr};
    const uint256 txid{data->txid};
    actions.showDetails(row);
    actions.showTransaction(row);
    FextMessageDialog* details{nullptr};
    FextTransactionDialog* transaction{nullptr};
    for (FextMessageDialog* const window : actions.detailsWindows()) {
        if (window->messageId().txid == txid) details = window;
    }
    for (FextTransactionDialog* const window : actions.transactionWindows()) {
        if (window->messageId().txid == txid) transaction = window;
    }
    if (!details || !transaction) return {nullptr, nullptr};
    if (!WaitFor([&] { return !details->reading() && !transaction->reading(); })) return {nullptr, nullptr};
    details->findChild<QTabWidget*>()->setCurrentWidget(details->hexView()->parentWidget());
    if (!WaitFor([&] { return details->hexShown(); })) return {nullptr, nullptr};
    return {details, transaction};
}

//! Whether a window holds a part of a message anywhere but in its text views and its tables' cells: in a label, its
//! title, a tooltip, or an accessible name or description. Also checks that every label is plain and offers no
//! link, and that every text edit is a read-only FextTextView.
QString WhereTheMarkerIs(QWidget& window)
{
    if (window.windowTitle().contains(Marker())) return "title";
    for (const QLabel* label : window.findChildren<QLabel*>()) {
        if (label->textFormat() != Qt::PlainText) return "a label that is not plain text: " + label->text();
        if (label->textInteractionFlags() & (Qt::LinksAccessibleByMouse | Qt::LinksAccessibleByKeyboard)) return "a label with links";
        if (label->openExternalLinks()) return "a label that opens links";
        if (label->text().contains(Marker())) return "a label";
    }
    for (const QWidget* widget : window.findChildren<QWidget*>()) {
        if (widget->accessibleName().contains(Marker()) || widget->accessibleDescription().contains(Marker())) return "an accessible name";
        if (widget->toolTip().contains(Marker()) || widget->statusTip().contains(Marker()) || widget->whatsThis().contains(Marker())) return "a tip";
    }
    if (!window.findChildren<QTextEdit*>().isEmpty()) return "a text edit";
    for (QPlainTextEdit* const edit : window.findChildren<QPlainTextEdit*>()) {
        if (!dynamic_cast<FextTextView*>(edit) || !edit->isReadOnly() || edit->acceptDrops()) return "a text edit that is not a read-only FextTextView";
    }
    return {};
}

//! The first control of a window that a user works (a button, a view, a header, a box, a text view) and that has no
//! accessible name; empty when each has one.
QString UnnamedControl(QWidget& window)
{
    for (QWidget* const widget : window.findChildren<QWidget*>()) {
        const bool control{qobject_cast<QAbstractButton*>(widget) || qobject_cast<QAbstractSpinBox*>(widget) || qobject_cast<QAbstractItemView*>(widget) ||
                           qobject_cast<QHeaderView*>(widget) || qobject_cast<QPlainTextEdit*>(widget)};
        if (!control || !widget->isVisibleTo(&window)) continue;
        if (widget->accessibleName().isEmpty()) return widget->objectName() + " (" + widget->metaObject()->className() + ")";
    }
    return {};
}

//! A text view whose copy and drop handlers a test can call.
class OpenTextView : public FextTextView
{
public:
    using FextTextView::canInsertFromMimeData;
    using FextTextView::createMimeDataFromSelection;
    using FextTextView::insertFromMimeData;
};

} // namespace

//! The details window and the transaction view of every hostile message hold its text only in their text views and
//! their tables' cells, through the display rules: every label is plain text without links, no title, tip or
//! accessible name holds any of it, nothing is rich text, and Qt writes no message that holds any of it. The row
//! menu's entries are the program's own texts. The export's dialog is plain too, and its file holds each text as
//! the list shows it, without a control character. Every control of the windows and of the dialog has an
//! accessible name.
void FextSafetyTests::windowsArePlain()
{
    PageFixture f(false);
    AddHostileMessagesWithTransactions(*f.record);
    QtMessages messages;
    f.page->attachRecord(f.record);
    f.messages();
    int texts_with_marker{0};
    for (int row = 0; row < f.model().rowCount(); ++row) {
        const auto windows = OpenWindows(f, row);
        QVERIFY(windows.first && windows.second);
        QVERIFY(windows.first->details()->read && windows.second->details()->read);
        const QString details{WhereTheMarkerIs(*windows.first)};
        QVERIFY2(details.isEmpty(), qPrintable(QString("details of row %1: %2").arg(row).arg(details)));
        const QString transaction{WhereTheMarkerIs(*windows.second)};
        QVERIFY2(transaction.isEmpty(), qPrintable(QString("transaction of row %1: %2").arg(row).arg(transaction)));
        // Every control has a name of the program's for a screen reader.
        QVERIFY2(UnnamedControl(*windows.first).isEmpty(), qPrintable(UnnamedControl(*windows.first)));
        QVERIFY2(UnnamedControl(*windows.second).isEmpty(), qPrintable(UnnamedControl(*windows.second)));
        // Every label is plain text, whatever it holds now: an id or an address too, which could hold no markup.
        for (QWidget* const window : {static_cast<QWidget*>(windows.first), static_cast<QWidget*>(windows.second)}) {
            for (const QLabel* const label : window->findChildren<QLabel*>()) {
                QVERIFY2(label->textFormat() == Qt::PlainText, qPrintable(label->objectName() + ": " + label->text()));
            }
        }
        if (windows.first->textView()->toPlainText().contains(Marker())) ++texts_with_marker;
        // The table holds the message's first characters, shown as display text, and no tip.
        const QAbstractItemModel& outputs{*windows.second->outputsModel()};
        for (int column = 0; column < outputs.columnCount(); ++column) {
            QVERIFY(!outputs.index(0, column).data(Qt::ToolTipRole).isValid());
            QVERIFY(!outputs.index(0, column).data(Qt::StatusTipRole).isValid());
            QVERIFY(!outputs.index(0, column).data(Qt::WhatsThisRole).isValid());
        }
        if (row == 0) {
            Shot(*windows.first, "details-hostile");
            Shot(*windows.second, "transaction-hostile");
        }
        windows.first->close();
        windows.second->close();
    }
    QVERIFY(texts_with_marker > 0);
    // An id label is plain text from the start, also before a text reaches it through the display rules (which make
    // any label plain).
    const FextIdLabel fresh{nullptr};
    QCOMPARE(fresh.textFormat(), Qt::PlainText);
    FextMessageActions& actions{*f.page->messageActions()};
    actions.prepareRowMenu(0);
    for (const QAction* action : actions.rowMenu()->findChildren<QAction*>()) QVERIFY(!action->text().contains(Marker()));
    // The export of every hostile message: its dialog is plain, and the file holds each text as the list shows it.
    QTemporaryDir directory;
    const QString path{directory.filePath("hostile.csv")};
    actions.setExportFileForTest(path);
    f.page->tableView()->selectAll();
    actions.exportMessages(f.page->tableView());
    FextExportDialog* const dialog{actions.exportDialog()};
    QVERIFY(dialog);
    QVERIFY2(WhereTheMarkerIs(*dialog).isEmpty(), qPrintable(WhereTheMarkerIs(*dialog)));
    QVERIFY2(UnnamedControl(*dialog).isEmpty(), qPrintable(UnnamedControl(*dialog)));
    MessageBoxAnswerer answerer{QString{}};
    dialog->exportButton()->click();
    QVERIFY(WaitFor([&] { return !actions.exportDialog() && !answerer.texts.isEmpty(); }));
    QVERIFY(answerer.texts.front().startsWith("Exported "));
    QVERIFY(!answerer.texts.front().contains(Marker()));
    QFile file{path};
    QVERIFY(file.open(QIODevice::ReadOnly));
    const QString exported{QString::fromUtf8(file.readAll())};
    QVERIFY(exported.contains(Marker()));
    // No control character but the line feeds that end the lines: the text is the display text, on one line.
    for (const QChar c : exported) QVERIFY(c == QChar(QChar::LineFeed) || c.category() != QChar::Other_Control);
    for (const QString& text : messages.texts()) QVERIFY2(!text.contains(Marker()), qPrintable(text));
}

//! The clipboard changes only on a copy action, each time once and with exactly the text expected, as plain text
//! only: browsing, opening the windows, selecting text and opening the row menu leave it alone.
void FextSafetyTests::clipboardOnlyOnCopy()
{
    PageFixture f(false);
    AddHostileMessagesWithTransactions(*f.record);
    f.page->attachRecord(f.record);
    f.messages();
    QClipboard& clipboard{*QApplication::clipboard()};
    QSignalSpy changes{&clipboard, &QClipboard::dataChanged};
    // Browsing.
    FextTableView& view{*f.page->tableView()};
    for (int row = 0; row < f.model().rowCount(); ++row) {
        view.setCurrentIndex(f.model().index(row, FextMessageModel::MESSAGE_COLUMN));
        view.scrollTo(f.model().index(row, FextMessageModel::MESSAGE_COLUMN));
    }
    FextMessageActions& actions{*f.page->messageActions()};
    actions.prepareRowMenu(0);
    const auto windows = OpenWindows(f, 0);
    QVERIFY(windows.first && windows.second);
    windows.first->textView()->selectAll();
    windows.first->hexView()->selectAll();
    windows.second->outputsView()->selectRow(0);
    f.settle();
    QCOMPARE(changes.count(), 0);

    // Each copy: one change, the text expected, plain text only.
    const FextMessageDetails& details{*windows.first->details()};
    const auto copies_once = [&](const std::function<void()>& copy, const QString& expected) {
        const int before{changes.count()};
        copy();
        if (!WaitFor([&] { return actions.copySettled() && changes.count() > before; })) return QString{"no change"};
        if (changes.count() != before + 1) return QString{"%1 changes"}.arg(changes.count() - before);
        if (clipboard.mimeData()->formats() != QStringList{"text/plain"}) return clipboard.mimeData()->formats().join(",");
        return clipboard.text() == expected ? QString{} : "copied " + clipboard.text();
    };
    const auto button = [](QWidget& window, const QString& text) {
        for (QPushButton* candidate : window.findChildren<QPushButton*>()) {
            if (candidate->text() == text) return candidate;
        }
        return static_cast<QPushButton*>(nullptr);
    };
    const QString txid{fext::TxidText(details.txid)};
    const QString text{fext::JoinedText(details.text)};
    const QString hex{fext::HexText(fext::MessageBytes(details.script))};
    QCOMPARE(copies_once([&] { button(*windows.first, "Copy text")->click(); }, text), QString{});
    QCOMPARE(copies_once([&] { button(*windows.first, "Copy as hex")->click(); }, hex), QString{});
    QCOMPARE(copies_once([&] { button(*windows.first, "Copy transaction ID")->click(); }, txid), QString{});
    QCOMPARE(copies_once([&] { button(*windows.second, "Copy transaction ID")->click(); }, txid), QString{});
    QCOMPARE(copies_once([&] { windows.first->textView()->copy(); }, text), QString{});
    std::map<QString, QAction*> entries;
    for (QAction* const action : actions.rowMenu()->findChildren<QAction*>()) entries[action->text()] = action;
    actions.prepareRowMenu(0);
    QCOMPARE(copies_once([&] { entries["Copy text"]->trigger(); }, text), QString{});
    QCOMPARE(copies_once([&] { entries["Message bytes"]->trigger(); }, hex), QString{});
    QCOMPARE(copies_once([&] { entries["Whole script"]->trigger(); }, fext::HexText(details.script)), QString{});
    QCOMPARE(copies_once([&] { entries["Copy transaction ID"]->trigger(); }, txid), QString{});
    QCOMPARE(copies_once([&] { entries["Copy message ID"]->trigger(); }, txid + ":0"), QString{});
    QCOMPARE(copies_once([&] { entries["Copy paid-by address"]->trigger(); }, details.paid_by_address), QString{});
    QCOMPARE(copies_once([&] { entries["Copy block height"]->trigger(); }, QString{"0"}), QString{});
}

//! A drag out of a text view carries plain text only, never a list of URLs or HTML, and nothing can be dropped or
//! pasted into one.
void FextSafetyTests::dragIsPlain()
{
    OpenTextView view;
    std::vector<uint32_t> decoded;
    for (const opreturn::test::HostileSample& sample : opreturn::test::HostileCorpus()) {
        std::vector<uint32_t> part;
        fext::DecodeUtf8(sample.bytes, part);
        decoded.insert(decoded.end(), part.begin(), part.end());
        decoded.push_back('\n');
    }
    for (const char c : std::string{"ferrite:fe1qexample?amount=100 https://example.com/"}) decoded.push_back(uint32_t(c));
    view.showBlocks(fext::MakeDisplayBlocks(fext::DisplayMap(decoded, fext::DisplayMode::MULTI_LINE), fext::DETAILS_TEXT_CODE_POINTS, fext::DISPLAY_BLOCK_CODE_POINTS));
    view.selectAll();
    const std::unique_ptr<QMimeData> data{view.createMimeDataFromSelection()};
    QCOMPARE(data->formats(), QStringList{"text/plain"});
    QVERIFY(!data->hasUrls() && !data->hasHtml());
    QCOMPARE(data->text(), view.copiedText());
    QVERIFY(data->text().contains(Marker()));
    // Nothing goes in: not a drop, not a paste, not typing.
    QVERIFY(!view.acceptDrops());
    QVERIFY(!view.viewport()->acceptDrops());
    QVERIFY(view.isReadOnly());
    QMimeData offered;
    offered.setText("dropped");
    offered.setUrls({QUrl("ferrite:fe1qexample?amount=100")});
    QVERIFY(!view.canInsertFromMimeData(&offered));
    const QString before{view.toPlainText()};
    view.insertFromMimeData(&offered);
    QApplication::clipboard()->setText("pasted");
    view.paste();
    QTest::keyClicks(&view, "typed");
    QCOMPARE(view.toPlainText(), before);
}

//! No action of the row menu and no button or double click of the windows, on messages that hold links, opens
//! anything: the handlers of the web, of files and of payment requests are never called.
void FextSafetyTests::windowsOpenNothing()
{
    FextUrlCatcher catcher;
    for (const char* scheme : {"http", "https", "file", "ferrite"}) QDesktopServices::setUrlHandler(scheme, &catcher, "open");
    {
        PageFixture f(false);
        AddHostileMessagesWithTransactions(*f.record);
        f.page->attachRecord(f.record);
        f.messages();
        FextMessageActions& actions{*f.page->messageActions()};
        // The rows of links are the last ones.
        for (int row = std::max(0, f.model().rowCount() - 4); row < f.model().rowCount(); ++row) {
            actions.prepareRowMenu(row);
            for (QAction* const action : actions.rowMenu()->findChildren<QAction*>()) {
                if (!action->isEnabled() || action->menu()) continue;
                action->trigger();
                QVERIFY(WaitFor([&] { return actions.copySettled(); }));
            }
            const auto windows = OpenWindows(f, row);
            QVERIFY(windows.first && windows.second);
            for (QWidget* const window : std::vector<QWidget*>{windows.first, windows.second}) {
                for (QPushButton* const push : window->findChildren<QPushButton*>()) {
                    if (push->text() != "Close") push->click();
                }
            }
            FextTextView& text{*windows.first->textView()};
            QTest::mouseClick(text.viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(5, 5));
            QTest::mouseDClick(text.viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(5, 5));
            QTableView& outputs{*windows.second->outputsView()};
            const QPoint message{outputs.visualRect(outputs.model()->index(0, 2)).center()};
            QTest::mouseClick(outputs.viewport(), Qt::LeftButton, Qt::NoModifier, message);
            QTest::mouseDClick(outputs.viewport(), Qt::LeftButton, Qt::NoModifier, message);
        }
        f.settle();
    }
    for (const char* scheme : {"http", "https", "file", "ferrite"}) QDesktopServices::unsetUrlHandler(scheme);
    QVERIFY(catcher.urls.isEmpty());
}
