// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/test/fextpagetests.h>

#include <qt/fext/fextcarddelegate.h>
#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fextpage.h>
#include <qt/fext/fextsettings.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/fexttableview.h>
#include <qt/guiutil.h>
#include <qt/test/fexttestutil.h>
#include <test/util/opreturn.h>

#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <QApplication>
#include <QHeaderView>
#include <QImage>
#include <QItemSelectionModel>
#include <QLocale>
#include <QScrollBar>
#include <QSettings>
#include <QTest>
#include <QToolButton>

using namespace fexttest;
using opreturn::GapReason;
using opreturn::RecordChange;
using Column = FextMessageModel::Column;

namespace {

//! Every case's record of Qt's messages; made by init(), checked and destroyed by cleanup().
std::unique_ptr<QtMessageLog> g_qt_messages;

//! The first row on a view's screen, and the key of a row.
int TopRow(const FextTableView& view) { return view.rowAt(0); }
opreturn::RowKey KeyAt(const FextMessageModel& model, int row)
{
    return model.index(row, 0).data(FextMessageModel::KeyRole).value<FextItemKey>().key;
}

//! The rows a view has selected, in order.
std::set<int> SelectedRows(const FextTableView& view)
{
    std::set<int> rows;
    for (const QModelIndex& index : view.selectionModel()->selectedRows(FextMessageModel::CARD_COLUMN)) rows.insert(index.row());
    for (const QModelIndex& index : view.selectionModel()->selectedRows(FextMessageModel::STATE_COLUMN)) rows.insert(index.row());
    return rows;
}

bool AtBottom(const FextTableView& view)
{
    return view.verticalScrollBar()->value() == view.verticalScrollBar()->maximum();
}

/**
 * A page in the card view with three messages: "first", `middle` and "third", each of transaction 7 at heights 0 to
 * 2, so that every fact the card header shows is the same for any `middle` of one length. `layout` is where the
 * middle card draws its two lines in the returned picture of the view.
 */
QImage RenderCards(const std::string& middle, FextCardDelegate::CardLayout& layout)
{
    PageFixture f(false);
    f.page->showView(fext::ListView::CARDS);
    AddMessage(*f.record, 0, 0, "first", 7);
    AddMessage(*f.record, 1, 0, middle, 7);
    AddMessage(*f.record, 2, 0, "third", 7);
    f.record->Show({{0, 2}});
    // An inactive window paints with other colours: the same colours either way, whichever window has the focus.
    QPalette palette{f.page->palette()};
    for (int role = 0; role < QPalette::NColorRoles; ++role) {
        palette.setColor(QPalette::Inactive, QPalette::ColorRole(role), palette.color(QPalette::Active, QPalette::ColorRole(role)));
    }
    f.page->setPalette(palette);
    f.page->attachRecord(f.record);
    if (f.messages().size() != 3) return {};
    FextTableView& view{*f.page->cardView()};
    layout = FextCardDelegate::Layout(view.visualRect(f.model().index(1, FextMessageModel::CARD_COLUMN)), view.font());
    return Grab(*view.viewport());
}

//! Whether two pictures are the same outside a rectangle (inside it when `inside`).
bool Same(const QImage& a, const QImage& b, const QRect& rect, bool inside)
{
    if (a.size() != b.size()) return false;
    for (int y = 0; y < a.height(); ++y) {
        for (int x = 0; x < a.width(); ++x) {
            if (rect.contains(x, y) == inside && a.pixel(x, y) != b.pixel(x, y)) return false;
        }
    }
    return true;
}

//! The number of different colours in a rectangle of a picture: 1 where only a background is.
int Colors(const QImage& image, const QRect& rect)
{
    std::set<QRgb> colors;
    for (int y = rect.top(); y <= rect.bottom(); ++y) {
        for (int x = rect.left(); x <= rect.right(); ++x) colors.insert(image.pixel(x, y));
    }
    return int(colors.size());
}

//! The width of the end of a card's header that the tests look at: where an unconfirmed card's chip has its frame.
constexpr int HEADER_END_WIDTH{6};

//! Whether a rectangle of a picture holds a dark pixel: text drawn in it.
bool HasInk(const QImage& image, const QRect& rect)
{
    for (int y = rect.top(); y <= rect.bottom(); ++y) {
        for (int x = rect.left(); x <= rect.right(); ++x) {
            if (qGray(image.pixel(x, y)) < 128) return true;
        }
    }
    return false;
}

} // namespace

void FextPageTests::initTestCase()
{
    QVERIFY2(FontsDrawText(), "no font draws text: the platform needs fonts (minimal:enable_fonts or offscreen)");
    // Numbers are written as in English, so that the expected texts are fixed.
    QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
}

void FextPageTests::init()
{
    QSettings().remove(QStringLiteral("fext"));
    g_qt_messages = std::make_unique<QtMessageLog>();
}

void FextPageTests::cleanup()
{
    const QStringList messages{g_qt_messages->messages()};
    g_qt_messages.reset();
    QSettings().remove(QStringLiteral("fext"));
    QVERIFY2(messages.isEmpty(), qPrintable(messages.join(QStringLiteral("\n"))));
}

void FextPageTests::cleanupTestCase()
{
    QLocale::setDefault(QLocale::system());
}

//! The switch between the table and the chat cards keeps the place in the list (the first row on the screen, or the
//! newest end that the view followed), the selection and the current row, in both directions, by the buttons and by
//! Ctrl+Shift+V. Only the view shown holds the model, and a new message that comes while the cards are shown is
//! followed there.
void FextPageTests::switchKeepsPosition()
{
    PageFixture f(false);
    AddMessageRun(*f.record, 0, 1999);
    f.record->Show({{0, 1999}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextTableView& table{*f.page->tableView()};
    FextTableView& cards{*f.page->cardView()};
    QCOMPARE(f.page->shownView(), &table);
    QVERIFY(!cards.model());

    // In the middle of the list, with a selection of two runs and the current row between them.
    table.verticalScrollBar()->setValue(table.verticalScrollBar()->maximum() / 2);
    QVERIFY(f.settle());
    const int top{TopRow(table)};
    const opreturn::RowKey top_key{KeyAt(f.model(), top)};
    QVERIFY(top > 100);
    table.selectionModel()->select(QItemSelection(f.model().index(top + 1, 0), f.model().index(top + 3, Column::COLUMN_COUNT - 1)),
                                   QItemSelectionModel::Select);
    table.selectionModel()->select(QItemSelection(f.model().index(top + 6, 0), f.model().index(top + 6, Column::COLUMN_COUNT - 1)),
                                   QItemSelectionModel::Select);
    table.selectionModel()->setCurrentIndex(f.model().index(top + 2, Column::MESSAGE_COLUMN), QItemSelectionModel::NoUpdate);
    const std::set<int> selected{top + 1, top + 2, top + 3, top + 6};
    QVERIFY(SelectedRows(table) == selected);

    f.page->findChild<QToolButton*>(QStringLiteral("viewCardsButton"))->click();
    QCOMPARE(f.page->shownView(), &cards);
    QVERIFY(!table.model());
    QCOMPARE(cards.model(), &f.model());
    QVERIFY(f.model().cardsShown());
    QVERIFY(WaitFor([&] { return TopRow(cards) == top; }));
    QVERIFY(KeyAt(f.model(), TopRow(cards)) == top_key);
    QVERIFY(SelectedRows(cards) == selected);
    QCOMPARE(cards.currentIndex().row(), top + 2);
    // Only the card column shows, as wide as the view.
    for (int column = 0; column < Column::COLUMN_COUNT; ++column) {
        QCOMPARE(cards.isColumnHidden(column), column != FextMessageModel::CARD_COLUMN);
    }
    QVERIFY(QSettings().value(QStringLiteral("fext/view")).toString() == QStringLiteral("cards"));

    // Scrolled on in the cards and back to the table with the keyboard: the table takes the cards' place.
    cards.verticalScrollBar()->setValue(cards.verticalScrollBar()->value() + 5 * cards.verticalHeader()->defaultSectionSize());
    QVERIFY(f.settle());
    const int card_top{TopRow(cards)};
    QCOMPARE(card_top, top + 5);
    f.page->activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(f.page.get()));
    cards.setFocus();
    QTest::keyClick(&cards, Qt::Key_V, Qt::ControlModifier | Qt::ShiftModifier);
    QCOMPARE(f.page->shownView(), &table);
    QVERIFY(table.hasFocus());
    QVERIFY(!cards.model());
    QVERIFY(!f.model().cardsShown());
    QVERIFY(WaitFor([&] { return TopRow(table) == card_top; }));
    QVERIFY(SelectedRows(table) == selected);
    QCOMPARE(table.currentIndex().row(), top + 2);
    QVERIFY(QSettings().value(QStringLiteral("fext/view")).toString() == QStringLiteral("table"));
    // The table's columns are as they were: the hidden ones hidden, the message stretching.
    QVERIFY(table.isColumnHidden(Column::TRANSACTION_COLUMN));
    QVERIFY(!table.isColumnHidden(Column::TIME_COLUMN));
    QCOMPARE(table.horizontalHeader()->sectionResizeMode(Column::MESSAGE_COLUMN), QHeaderView::Stretch);

    // At the newest end: the cards show it too, and follow a new message.
    table.verticalScrollBar()->setValue(table.verticalScrollBar()->maximum());
    QVERIFY(f.settle());
    f.page->showView(fext::ListView::CARDS);
    QVERIFY(WaitFor([&] { return AtBottom(cards) && cards.verticalScrollBar()->maximum() > 0; }));
    AddMessage(*f.record, 2000, 0, "message 2000", 2001);
    f.record->Show({{0, 2000}});
    f.record->Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {2000, 2000}));
    QCOMPARE(f.messages().last(), QStringLiteral("message 2000"));
    QVERIFY(WaitFor([&] { return AtBottom(cards); }));
    QCOMPARE(cards.rowAt(cards.viewport()->height() - 1), f.model().rowCount() - 1);
    f.page->showView(fext::ListView::TABLE);
    QVERIFY(WaitFor([&] { return AtBottom(table) && table.verticalScrollBar()->maximum() > 0; }));
}

//! The view chosen is stored and a new page opens in it; a stored value that is not one of the two views opens the
//! table and is replaced by "table".
void FextPageTests::viewStoredAndChecked()
{
    {
        PageFixture f(false);
        QCOMPARE(f.page->view(), fext::ListView::TABLE);
        f.page->showView(fext::ListView::CARDS);
    }
    PageFixture cards(false);
    QCOMPARE(cards.page->view(), fext::ListView::CARDS);
    QCOMPARE(cards.page->shownView(), cards.page->cardView());
    QVERIFY(cards.page->findChild<QToolButton*>(QStringLiteral("viewCardsButton"))->isChecked());
    QVERIFY(!cards.page->findChild<QToolButton*>(QStringLiteral("viewTableButton"))->isChecked());
    for (const QVariant& bad : {QVariant{7}, QVariant{QStringLiteral("Cards")}, QVariant{QStringList{QStringLiteral("cards")}}, QVariant{true}}) {
        QSettings().setValue(QStringLiteral("fext/view"), bad);
        PageFixture f(false);
        QCOMPARE(f.page->view(), fext::ListView::TABLE);
        QCOMPARE(QSettings().value(QStringLiteral("fext/view")), QVariant{QStringLiteral("table")});
    }
}

//! Every kind of row as a card: a confirmed message, unconfirmed and confirming ones with their chip, a gap in the
//! history, a message with nothing visible, one that is longer than the card, and right-to-left ones. Screen readers
//! get the message as the card's text and its time, size and state (never a part of the message) as its
//! description; in the table, the message cell has no description.
void FextPageTests::cardsShowEveryKindOfRow()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessage(record, 10, 0, "a confirmed message", 11);
    AddMessage(record, 11, 0, std::string(3, ' '), 12);
    AddMessage(record, 20, 0, std::string(300, 'w') + " the end", 21);
    AddMessage(record, 21, 0, "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d \xd7\xa2\xd7\x95\xd7\x9c\xd7\x9d", 22);
    record.SetGapReason({12, 19}, GapReason::PRUNED);
    record.Show({{10, 11}, {20, 21}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "waiting for a block"));
    opreturn::MempoolEntry confirming{Unconfirmed(501, "in a block soon")};
    confirming.confirming = true;
    confirming.confirming_height = 22;
    confirming.confirming_hash = BlockId(22);
    record.PutUnconfirmed(confirming);
    record.PublishMempool();
    f.page->showView(fext::ListView::CARDS);
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages().size(), 8);
    QCOMPARE(f.kinds(), QStringLiteral("GMMGMMUU"));
    const FextMessageModel& model{f.model()};
    const auto card = [&](int row, int role) { return model.index(row, FextMessageModel::CARD_COLUMN).data(role).toString(); };
    QCOMPARE(card(0, Qt::DisplayRole), QStringLiteral("History not read yet: blocks 0 to 9"));
    QCOMPARE(card(3, Qt::AccessibleTextRole), QStringLiteral("History missing: blocks 12 to 19 (pruned before FEXT read them)"));
    QCOMPARE(card(1, Qt::DisplayRole), QStringLiteral("a confirmed message"));
    QCOMPARE(card(1, Qt::AccessibleTextRole), card(1, Qt::DisplayRole));
    const QString time{GUIUtil::dateTimeStr(1700000010)};
    QCOMPARE(card(1, Qt::AccessibleDescriptionRole), QStringLiteral("%1, 19 bytes").arg(time));
    const QString payer{model.index(1, 0).data(FextMessageModel::PaidByRole).toString()};
    const QString dot{QStringLiteral(" ") + QChar(0x00B7) + QStringLiteral(" ")};
    QCOMPARE(card(1, FextMessageModel::CardHeaderRole), time + dot + payer.left(12) + QChar(0x2026) + payer.right(8) + dot + QStringLiteral("19 B") + dot +
                                                         QStringLiteral("5.0 atom/vB"));
    QCOMPARE(card(2, Qt::DisplayRole), QStringLiteral("(no visible text, 3 spaces)"));
    QCOMPARE(model.index(6, 0).data(FextMessageModel::StateRole).toInt(), int(fext::MessageState::UNCONFIRMED));
    QCOMPARE(model.index(7, 0).data(FextMessageModel::StateRole).toInt(), int(fext::MessageState::CONFIRMING));
    QCOMPARE(card(6, Qt::AccessibleDescriptionRole), QStringLiteral("%1, 19 bytes, unconfirmed").arg(GUIUtil::dateTimeStr(1800000000)));
    QCOMPARE(card(7, Qt::AccessibleDescriptionRole), QStringLiteral("%1, 15 bytes, confirming").arg(GUIUtil::dateTimeStr(1800000000)));
    // The header of an unconfirmed message whose fee is not known yet has no fee rate.
    QVERIFY(!card(6, FextMessageModel::CardHeaderRole).contains(QStringLiteral("atom/vB")));
    FextTableView& view{*f.page->cardView()};
    // Three lines of the view's font.
    for (int row = 0; row < model.rowCount(); ++row) QCOMPARE(view.rowHeight(row), 3 * QFontMetrics(view.font()).height());
    Shot(*f.page, QStringLiteral("cards-every-kind"));
    // The chip of an unconfirmed card at the end of its header, and none on a confirmed card: the end of the header
    // holds more than its background only there.
    QVERIFY(f.settle());
    const QImage picture{Grab(*view.viewport())};
    const auto header_end = [&](int row) {
        const QRect header{FextCardDelegate::Layout(view.visualRect(model.index(row, FextMessageModel::CARD_COLUMN)), view.font()).header};
        return QRect(header.right() - HEADER_END_WIDTH + 1, header.top(), HEADER_END_WIDTH, header.height());
    };
    QVERIFY(Colors(picture, header_end(6)) > 1);
    QVERIFY(Colors(picture, header_end(7)) > 1);
    QCOMPARE(Colors(picture, header_end(1)), 1);

    // A dark palette and a large font.
    QPalette dark;
    dark.setColor(QPalette::Window, QColor(37, 37, 38));
    dark.setColor(QPalette::WindowText, QColor(230, 230, 230));
    dark.setColor(QPalette::Base, QColor(30, 30, 30));
    dark.setColor(QPalette::AlternateBase, QColor(45, 45, 48));
    dark.setColor(QPalette::Text, QColor(230, 230, 230));
    dark.setColor(QPalette::Button, QColor(50, 50, 52));
    dark.setColor(QPalette::ButtonText, QColor(230, 230, 230));
    dark.setColor(QPalette::Highlight, QColor(38, 79, 120));
    dark.setColor(QPalette::HighlightedText, QColor(255, 255, 255));
    f.page->setPalette(dark);
    // The keyboard moves through the cards and selects them (the keys go to the view itself, focused or not).
    view.setCurrentIndex(model.index(1, FextMessageModel::CARD_COLUMN));
    QTest::keyClick(&view, Qt::Key_Down);
    QCOMPARE(view.currentIndex().row(), 2);
    QVERIFY(view.selectionModel()->isRowSelected(2, QModelIndex()));
    QTest::keyClick(&view, Qt::Key_Up);
    QCOMPARE(view.currentIndex().row(), 1);
    QVERIFY(view.selectionModel()->isRowSelected(1, QModelIndex()));
    Shot(*f.page, QStringLiteral("cards-dark-palette"));
    f.page->setPalette(QApplication::palette());
    // A large font makes every card higher at once, as high as its lines need.
    const int normal_height{view.rowHeight(0)};
    QFont large{f.page->font()};
    large.setPointSizeF(large.pointSizeF() * 1.6);
    f.page->setFont(large);
    QVERIFY(FextCardDelegate::CardHeight(view.font()) > normal_height);
    for (int row = 0; row < model.rowCount(); ++row) QCOMPARE(view.rowHeight(row), FextCardDelegate::CardHeight(view.font()));
    // The picture once the page around the cards is laid out for the font too.
    const QToolButton& chat{*f.page->findChild<QToolButton*>(QStringLiteral("viewCardsButton"))};
    QVERIFY(WaitFor([&] { return chat.width() >= chat.sizeHint().width(); }));
    Shot(*f.page, QStringLiteral("cards-large-font"));
    f.page->setFont(QFont{});

    // In the table the message cell has no description.
    f.page->showView(fext::ListView::TABLE);
    QVERIFY(model.index(1, FextMessageModel::MESSAGE_COLUMN).data(Qt::AccessibleDescriptionRole).toString().isEmpty());
    QVERIFY(model.index(0, FextMessageModel::MESSAGE_COLUMN).data(Qt::DisplayRole).toString().isEmpty());
}

//! The rows that say a read failed show their text in a card too: a height whose rows could not be read across its
//! card, a message whose read failed in its message line. Back in the table, their text spans the row as the model
//! says, also for rows that failed or were read again while the cards were shown (the table held no model then).
void FextPageTests::cardsShowFailedReads()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t height = 0; height < 10; ++height) AddMessage(record, height, 0, "a message", uint32_t(height + 1));
    record.Show({{0, 9}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages().size(), 10);
    const QString failed{"This message could not be read. Try again."};
    // A message whose read fails (row 5), then a new height whose rows cannot be read (row 10).
    record.FailRow({5, 0});
    RecordChange update{Change(RecordChange::ROWS_UPDATED)};
    update.updated = {5, 5};
    record.Notify(update);
    QVERIFY(WaitFor([&] { return f.model().index(5, Column::PAID_BY_COLUMN).data().toString() == failed; }));
    AddMessage(record, 10, 0, "message 10", 11);
    record.FailRow({10, 0});
    record.Show({{0, 10}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {10, 10}));
    QVERIFY(WaitFor([&] { return f.kinds() == QStringLiteral("MMMMMMMMMMF"); }));
    FextTableView& table{*f.page->tableView()};
    QVERIFY(WaitFor([&] { return table.columnSpan(5, Column::PAID_BY_COLUMN) == Column::COLUMN_COUNT - Column::PAID_BY_COLUMN; }));
    QCOMPARE(table.columnSpan(10, 0), int(Column::COLUMN_COUNT));

    f.page->showView(fext::ListView::CARDS);
    for (const int row : {5, 10}) {
        const QModelIndex card{f.model().index(row, FextMessageModel::CARD_COLUMN)};
        QCOMPARE(card.data(Qt::DisplayRole).toString(), row == 5 ? failed : QStringLiteral("The messages of block 10 could not be read. Try again."));
        QVERIFY(card.data(FextMessageModel::ProgramTextRole).toBool());
        QCOMPARE(card.data(Qt::ToolTipRole).toString(), QStringLiteral("Press Enter to read it again"));
    }
    Shot(*f.page, QStringLiteral("cards-failed-reads"));
    // While the cards are shown, row 5 is read again and the read of row 3 fails.
    record.Repair({5, 0});
    f.model().retryRow(5);
    QVERIFY(WaitFor([&] { return f.model().index(5, FextMessageModel::CARD_COLUMN).data().toString() == QStringLiteral("a message"); }));
    record.FailRow({3, 0});
    update.updated = {3, 3};
    record.Notify(update);
    QVERIFY(WaitFor([&] { return f.model().index(3, FextMessageModel::CARD_COLUMN).data().toString() == failed; }));

    f.page->showView(fext::ListView::TABLE);
    QCOMPARE(table.columnSpan(3, Column::PAID_BY_COLUMN), Column::COLUMN_COUNT - Column::PAID_BY_COLUMN);
    QCOMPARE(table.columnSpan(5, Column::PAID_BY_COLUMN), 1);
    QCOMPARE(table.columnSpan(10, 0), int(Column::COLUMN_COUNT));
}

//! A message that holds line breaks and text that looks like the header of a card draws nothing in its card's
//! header, and nothing outside its message line: the card's pixels are those of a plain message of the same size
//! everywhere but in the message line. Run for samples of the hostile corpus too.
void FextPageTests::cardHeaderNotFromText()
{
    const std::string fake_header{"x\n14 Nov 2026 09:12 \xc2\xb7 mfhXeSLceNue\xe2\x80\xa6MmyEM2c5 \xc2\xb7 44 B \xc2\xb7 5.0 atom/vB\nblock 1,094,000"};
    std::vector<std::string> hostile{fake_header, std::string{"\xe2\x80\xae"} + fake_header,
                                     "Z\xcc\xb6\xcc\xb7\xcc\xb8\xcc\xb9\xcd\x81\xcd\x82\xcc\x96\xcc\x97\xcc\x98\xcc\xb6\xcc\xb7\xcc\xb8\xcc\xb9\xcd\x81"};
    for (const opreturn::test::HostileSample& sample : opreturn::test::HostileCorpus()) {
        // Bytes that are not UTF-8 are not listed by default (binary messages are hidden).
        if (sample.utf8) hostile.emplace_back(sample.bytes.begin(), sample.bytes.end());
    }
    for (const std::string& text : hostile) {
        FextCardDelegate::CardLayout plain_layout, layout;
        const QImage plain{RenderCards(std::string(text.size(), 'p'), plain_layout)};
        QVERIFY(!plain.isNull());
        const QImage drawn{RenderCards(text, layout)};
        QVERIFY(!drawn.isNull());
        QCOMPARE(layout.header, plain_layout.header);
        QCOMPARE(layout.message, plain_layout.message);
        QVERIFY(HasInk(plain, layout.header));
        // The same pixels everywhere but in the message line.
        QVERIFY2(Same(plain, drawn, layout.message, false), text.c_str());
    }
    FextCardDelegate::CardLayout layout;
    const QImage drawn{RenderCards(fake_header, layout)};
    QVERIFY(HasInk(drawn, layout.message));

    // A card too narrow for its header: the header is cut to its rectangle, and the card's margin beside it stays
    // empty.
    {
        PageFixture narrow(false);
        AddMessage(*narrow.record, 0, 0, "a message", 7);
        narrow.record->Show({{0, 0}});
        narrow.page->showView(fext::ListView::CARDS);
        narrow.page->attachRecord(narrow.record);
        QVERIFY(narrow.settle());
        FextTableView& view{*narrow.page->cardView()};
        narrow.page->resize(240, 680);
        QVERIFY(WaitFor([&] { return view.viewport()->width() < 300; }));
        QVERIFY(narrow.settle());
        const QModelIndex card{narrow.model().index(0, FextMessageModel::CARD_COLUMN)};
        const QRect rect{view.visualRect(card)};
        const QRect header{FextCardDelegate::Layout(rect, view.font()).header};
        QVERIFY(GUIUtil::TextWidth(QFontMetrics(fext::CardHeaderFont(view.font())), card.data(FextMessageModel::CardHeaderRole).toString()) > header.width());
        const QImage picture{Grab(*view.viewport())};
        QVERIFY(HasInk(picture, header));
        QCOMPARE(Colors(picture, QRect(header.right() + 1, header.top(), rect.right() - header.right(), header.height())), 1);
    }

    // A page of them, for the picture: each card's text is its message as the display rules give it.
    PageFixture f(false);
    for (size_t i = 0; i < hostile.size(); ++i) AddMessage(*f.record, int32_t(i), 0, hostile[i], 7);
    f.record->Show({{0, int32_t(hostile.size()) - 1}});
    f.page->showView(fext::ListView::CARDS);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    QCOMPARE(f.messages().size(), int(hostile.size()));
    for (size_t i = 0; i < hostile.size(); ++i) {
        const QModelIndex card{f.model().index(int(i), FextMessageModel::CARD_COLUMN)};
        QCOMPARE(card.data(Qt::AccessibleTextRole), card.data(Qt::DisplayRole));
        QVERIFY(!card.data(FextMessageModel::CardHeaderRole).toString().contains(QStringLiteral("mfhXeSLceNue")));
    }
    f.page->cardView()->scrollToTop();
    Shot(*f.page, QStringLiteral("cards-hostile-samples"));
}
