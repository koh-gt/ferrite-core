// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/test/fextsafetytests.h>

#include <fext/log.h>

#include <qt/fext/fexthistorydialog.h>
#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fextpage.h>
#include <qt/fext/fextsettingsdialog.h>
#include <qt/fext/fexttableview.h>
#include <qt/test/fexttestutil.h>
#include <test/util/opreturn.h>

#include <mutex>
#include <string>
#include <vector>

#include <QAbstractItemView>
#include <QDesktopServices>
#include <QLabel>
#include <QPlainTextEdit>
#include <QScrollBar>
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

