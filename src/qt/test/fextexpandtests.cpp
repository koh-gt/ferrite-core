// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/test/fextexpandtests.h>

#include <qt/fext/fextexpandedrows.h>
#include <qt/fext/fextmessageactions.h>
#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fextmoderation.h>
#include <qt/fext/fextpage.h>
#include <qt/fext/fextsearchbar.h>
#include <qt/fext/fextsettings.h>
#include <qt/fext/fextsortedlist.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/fexttableview.h>
#include <qt/test/fexttestutil.h>
#include <test/util/opreturn.h>
#include <util/string.h>

#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include <QAction>
#include <QApplication>
#include <QElapsedTimer>
#include <QHeaderView>
#include <QLineEdit>
#include <QMenu>
#include <QScrollBar>
#include <QSettings>
#include <QTest>
#include <QTimer>
#include <QToolButton>

using namespace fexttest;
using fext::SortKey;
using opreturn::RecordChange;
using opreturn::RowKey;
using RowState = FextExpandedRows::Row::State;

namespace {

std::unique_ptr<QtMessageLog> g_qt_messages;

//! A message of `n` words, each with its number: "word1 word2 …".
std::string Words(int n, const std::string& word = "word")
{
    std::string text;
    for (int i = 1; i <= n; ++i) text += (i > 1 ? " " : "") + word + ToString(i);
    return text;
}

//! The place of the row's arrow in the table's viewport; empty for a row without one.
QRect Arrow(FextPage& page, int row)
{
    return page.tableView()->arrowRect(row);
}

void ClickArrow(FextPage& page, int row)
{
    QTest::mouseClick(page.tableView()->viewport(), Qt::LeftButton, Qt::NoModifier, Arrow(page, row).center());
}

//! Whether every text asked for has come.
bool TextsRead(FextPage& page)
{
    return WaitFor([&] {
        for (const FextExpandedRows::Row& row : page.tableView()->expandedRows().rows()) {
            if (row.state == RowState::READING) return false;
        }
        return true;
    });
}

//! Expands a row and waits for its text; whether its text shows then.
bool Expand(FextPage& page, int row)
{
    page.tableView()->setExpanded(row, true);
    if (!TextsRead(page)) return false;
    const FextExpandedRows::Row* const expanded{page.tableView()->expandedRows().find(row)};
    return expanded && expanded->state == RowState::SHOWN;
}

//! The expanded rows by their message cells' first letters, in the list's order.
QStringList ExpandedRows(FextPage& page)
{
    QStringList texts;
    FextTableView& view{*page.tableView()};
    for (int row = 0; view.model() && row < view.model()->rowCount(); ++row) {
        if (view.isExpanded(row)) texts << view.model()->index(row, FextMessageModel::MESSAGE_COLUMN).data().toString().section(QLatin1Char(' '), 0, 0);
    }
    return texts;
}

//! The heights of all rows are those of their texts: one line's, but for the expanded ones.
bool HeightsRight(FextPage& page)
{
    FextTableView& view{*page.tableView()};
    const int one_line{view.verticalHeader()->defaultSectionSize()};
    for (int row = 0; row < view.model()->rowCount(); ++row) {
        FextExpandedRows::Row* const expanded{view.expandedRows().find(row)};
        const int height{expanded ? expanded->height(view.font(), expanded->width, one_line) : one_line};
        if (view.rowHeight(row) != height) {
            qWarning("row %d is %d pixels high, not %d", row, view.rowHeight(row), height);
            return false;
        }
    }
    return true;
}

//! A page whose list holds these messages, one a block from height 0 on.
struct ExpandFixture : public PageFixture {
    explicit ExpandFixture(const std::vector<std::string>& texts) : PageFixture(false)
    {
        for (size_t i = 0; i < texts.size(); ++i) AddMessage(*record, int32_t(i), 0, texts[i], uint32_t(i + 1));
        record->Show({{0, int32_t(texts.size()) - 1}});
        page->attachRecord(record);
        if (!settle()) qWarning("the page did not settle");
    }
    FextTableView& view() const { return *page->tableView(); }
    int oneLine() const { return view().verticalHeader()->defaultSectionSize(); }
    int top(int row) const { return view().rowViewportPosition(row); }
};

//! `n` messages "m<i> word1 word2 …", each longer than its cell.
std::vector<std::string> LongMessages(int n, int words = 40)
{
    std::vector<std::string> texts;
    for (int i = 0; i < n; ++i) texts.push_back("m" + ToString(i) + " " + Words(words));
    return texts;
}

} // namespace

void FextExpandTests::init()
{
    QSettings().remove(QStringLiteral("fext"));
    QSettings().setValue(QStringLiteral("fext/introShown"), true);
    g_qt_messages = std::make_unique<QtMessageLog>();
}

void FextExpandTests::cleanup()
{
    g_qt_messages.reset();
    QApplication::setLayoutDirection(Qt::LeftToRight);
}

//! A row has an arrow when its cell does not show its message whole: it is too long, it was cut for the list or it has
//! a line break inside. A short message, one with line breaks at its end only, a gap row and a failed row have none.
void FextExpandTests::whichRowsExpand()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    const std::vector<std::pair<std::string, bool>> messages{
        {"short", false}, {Words(60), true}, {"two\nlines", true}, {"one line\n\n", false}, {"\n", false}, {"\nafter a break", true},
        {std::string(5000, 'x'), true}};
    for (size_t i = 0; i < messages.size(); ++i) AddMessage(record, int32_t(i), 0, messages[i].first, uint32_t(i + 1));
    AddMessage(record, 7, 0, Words(50), 8);
    AddMessage(record, 12, 0, Words(50), 13);
    record.FailRow({7, 0});
    record.Show({{0, 7}, {12, 12}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextTableView& view{*f.page->tableView()};
    QCOMPARE(f.kinds(), QStringLiteral("MMMMMMMFGM"));
    for (size_t i = 0; i < messages.size(); ++i) {
        QVERIFY2(view.canExpand(int(i)) == messages[i].second, qPrintable(QString::number(i)));
        QCOMPARE(Arrow(*f.page, int(i)).isEmpty(), !messages[i].second);
    }
    for (const int row : {7, 8, -1, 10}) {
        QVERIFY(!view.canExpand(row));
        view.setExpanded(row, true);
    }
    view.setExpanded(0, true);
    QVERIFY(view.expandedRows().empty());
    QVERIFY(view.canExpand(9));
    // The arrow stands at the cell's end, inside it, and a message that fits beside no arrow has none.
    const QRect cell{view.visualRect(view.model()->index(1, FextMessageModel::MESSAGE_COLUMN))};
    QVERIFY(cell.contains(Arrow(*f.page, 1)));
    QVERIFY(Arrow(*f.page, 1).left() > cell.center().x());
    // The cards show a message in full and expand nothing.
    f.page->showView(fext::ListView::CARDS);
    QVERIFY(f.settle());
    QVERIFY(!view.canExpand(1));
    Shot(*f.page, QStringLiteral("expand-none"));
}

//! A click on the arrow expands the row downwards and a second one folds it; neither chooses a row. A press that ends
//! elsewhere does nothing, and a double click counts as one click and opens nothing.
void FextExpandTests::arrowClicks()
{
    ExpandFixture f({"a first message", Words(60), "between", Words(60, "other"), "a last message"});
    FextTableView& view{f.view()};
    const int one_line{f.oneLine()};
    const std::vector<int> tops{f.top(0), f.top(1), f.top(2)};
    ClickArrow(*f.page, 1);
    QVERIFY(view.isExpanded(1));
    QVERIFY(TextsRead(*f.page));
    QVERIFY(view.rowHeight(1) > 2 * one_line);
    QVERIFY(HeightsRight(*f.page));
    QCOMPARE(f.top(0), tops[0]);
    QCOMPARE(f.top(1), tops[1]);
    QCOMPARE(f.top(2), tops[2] + view.rowHeight(1) - one_line);
    QVERIFY(!view.selectionModel()->hasSelection());
    ClickArrow(*f.page, 3);
    QVERIFY(TextsRead(*f.page));
    QCOMPARE(ExpandedRows(*f.page), (QStringList{QStringLiteral("word1"), QStringLiteral("other1")}));
    Shot(*f.page, QStringLiteral("expanded"));
    ClickArrow(*f.page, 1);
    QVERIFY(!view.isExpanded(1));
    QCOMPARE(f.top(2), tops[2]);
    QVERIFY(HeightsRight(*f.page));

    // Pressed on the arrow and let go elsewhere, and the other way round.
    QWidget* const viewport{view.viewport()};
    const QPoint arrow{Arrow(*f.page, 1).center()}, text{view.visualRect(view.model()->index(1, FextMessageModel::MESSAGE_COLUMN)).left() + 5, arrow.y()};
    QTest::mousePress(viewport, Qt::LeftButton, Qt::NoModifier, arrow);
    QTest::mouseRelease(viewport, Qt::LeftButton, Qt::NoModifier, text);
    QVERIFY(!view.isExpanded(1));
    QTest::mousePress(viewport, Qt::LeftButton, Qt::NoModifier, text);
    QTest::mouseRelease(viewport, Qt::LeftButton, Qt::NoModifier, arrow);
    QVERIFY(!view.isExpanded(1));
    QTest::mouseClick(viewport, Qt::RightButton, Qt::NoModifier, arrow);
    QVERIFY(!view.isExpanded(1));
    // A click beside the arrow chooses the row, as before.
    QTest::mouseClick(viewport, Qt::LeftButton, Qt::NoModifier, text);
    QCOMPARE(view.currentIndex().row(), 1);
    QVERIFY(view.selectionModel()->isRowSelected(1, {}));

    QTest::mousePress(viewport, Qt::LeftButton, Qt::NoModifier, arrow);
    QTest::mouseRelease(viewport, Qt::LeftButton, Qt::NoModifier, arrow);
    QTest::mouseDClick(viewport, Qt::LeftButton, Qt::NoModifier, arrow);
    QTest::mouseRelease(viewport, Qt::LeftButton, Qt::NoModifier, arrow);
    QVERIFY(view.isExpanded(1));
    QVERIFY(TextsRead(*f.page));
    QVERIFY(f.page->messageActions()->detailsWindows().empty());
    // A double click on the text opens the message, expanded or not.
    QTest::mouseDClick(viewport, Qt::LeftButton, Qt::NoModifier, text);
    QCOMPARE(int(f.page->messageActions()->detailsWindows().size()), 1);
    QVERIFY(view.isExpanded(1));
}

//! + and - expand and fold the current row, and the row menu says what it would do.
void FextExpandTests::keysAndMenu()
{
    ExpandFixture f({"short", Words(60), Words(60, "other")});
    FextTableView& view{f.view()};
    view.setFocus();
    view.setCurrentIndex(view.model()->index(1, 0));
    QTest::keyClick(&view, Qt::Key_Minus);
    QVERIFY(!view.isExpanded(1));
    QTest::keyClick(&view, Qt::Key_Plus, Qt::ControlModifier);
    QVERIFY(!view.isExpanded(1));
    QTest::keyClick(&view, Qt::Key_Plus);
    QVERIFY(TextsRead(*f.page));
    QVERIFY(view.isExpanded(1));
    QTest::keyClick(&view, Qt::Key_Plus);
    QCOMPARE(int(view.expandedRows().size()), 1);
    QTest::keyClick(&view, Qt::Key_Minus, Qt::KeypadModifier);
    QVERIFY(view.expandedRows().empty());
    QVERIFY(HeightsRight(*f.page));
    view.setCurrentIndex(view.model()->index(0, 0));
    QTest::keyClick(&view, Qt::Key_Plus);
    QVERIFY(view.expandedRows().empty());

    FextMessageActions& actions{*f.page->messageActions()};
    const auto open_menu = [&](int row) {
        // As a right click does; the test closes the menu at once.
        QTimer::singleShot(0, actions.rowMenu(), &QMenu::close);
        Q_EMIT view.customContextMenuRequested(view.visualRect(view.model()->index(row, FextMessageModel::MESSAGE_COLUMN)).center());
        QAction* const entry{actions.rowMenu()->actions().at(0)};
        return entry->isVisible() ? entry : nullptr;
    };
    QAction* entry{open_menu(1)};
    QVERIFY(entry && entry->isEnabled());
    QCOMPARE(entry->text(), QStringLiteral("Expand this row"));
    entry->trigger();
    QVERIFY(TextsRead(*f.page));
    QVERIFY(view.isExpanded(1));
    entry = open_menu(1);
    QVERIFY(entry && entry->isEnabled());
    QCOMPARE(entry->text(), QStringLiteral("Fold this row"));
    entry->trigger();
    QVERIFY(!view.isExpanded(1));
    entry = open_menu(0);
    QVERIFY(entry && !entry->isEnabled());
    // Not on a chat card.
    f.page->showView(fext::ListView::CARDS);
    QVERIFY(f.settle());
    actions.prepareRowMenu(1);
    QVERIFY(!actions.rowMenu()->actions().at(0)->isVisible());
}

//! An expanded row shows the message's lines, wrapped to its cell, in place of the one line; the rest of the row stays
//! as it was, and everything is drawn inside it.
void FextExpandTests::linesAndText()
{
    ExpandFixture f({"first\nsecond\n\nfourth\n\n", Words(60), "a short message"});
    FextTableView& view{f.view()};
    QVERIFY(FontsDrawText());
    const QImage folded{Grab(view)};
    QVERIFY(Expand(*f.page, 0));
    const FextExpandedRows::Row& row{*view.expandedRows().find(0)};
    QCOMPARE(int(row.lines.size()), 4);
    QCOMPARE(row.lines[0].layout->text(), QStringLiteral("first"));
    QCOMPARE(row.lines[1].layout->text(), QStringLiteral("second"));
    QCOMPARE(row.lines[2].layout->text(), QString());
    QCOMPARE(row.lines[3].layout->text(), QStringLiteral("fourth"));
    QVERIFY(!row.more);
    QVERIFY(!row.hasProgramLine());
    QCOMPARE(view.rowHeight(0), row.lines.back().top > 0 ? f.oneLine() + int(std::ceil(row.lines.back().top)) : 0);
    const QImage expanded{Grab(view)};
    // The other cells of the row look as they did.
    const QRect block{view.visualRect(view.model()->index(0, FextMessageModel::BLOCK_COLUMN))};
    const QPoint place{view.viewport()->mapTo(&view, block.topLeft())};
    const QRect was{place, QSize(block.width() - 1, f.oneLine() - 2)};
    QCOMPARE(expanded.copy(was), folded.copy(was));
    QVERIFY(expanded != folded);

    QVERIFY(Expand(*f.page, 1));
    const FextExpandedRows::Row& wrapped{*view.expandedRows().find(1)};
    QCOMPARE(int(wrapped.lines.size()), 1);
    QCOMPARE(wrapped.lines[0].layout->text(), QString::fromStdString(Words(60)));
    QVERIFY(wrapped.lines[0].layout->lineCount() > 1);
    for (int i = 0; i < wrapped.lines[0].layout->lineCount(); ++i) {
        QVERIFY(wrapped.lines[0].layout->lineAt(i).naturalTextWidth() <= wrapped.width);
    }
    // The text ends before the arrow.
    QVERIFY(view.visualRect(view.model()->index(1, FextMessageModel::MESSAGE_COLUMN)).left() + wrapped.width <= Arrow(*f.page, 1).left());
    Shot(*f.page, QStringLiteral("expanded-lines"));
    // Selected, the row is drawn in the selection's colours over its whole height.
    view.setCurrentIndex(view.model()->index(1, 0));
    const QImage selected{Grab(*view.viewport())};
    const QRect message{view.visualRect(view.model()->index(1, FextMessageModel::BLOCK_COLUMN))};
    QCOMPARE(selected.pixelColor(message.left() + 3, message.bottom() - 4), selected.pixelColor(message.left() + 3, message.top() + 3));
    Shot(*f.page, QStringLiteral("expanded-selected"));
}

//! At most 12 lines show, of a long line and of many short ones, and a line of the program's own says there is more.
void FextExpandTests::boundedLines()
{
    std::string breaks;
    for (int i = 1; i <= 40; ++i) breaks += "line " + ToString(i) + "\n";
    std::string twelve;
    for (int i = 1; i <= 12; ++i) twelve += "line " + ToString(i) + "\n";
    ExpandFixture f({breaks, Words(3000), twelve, std::string(90000, 'x')});
    FextTableView& view{f.view()};
    const int most{(FextExpandedRows::MAX_LINES + 3) * f.oneLine()};
    for (const int row : {0, 1, 3}) {
        QVERIFY(Expand(*f.page, row));
        const FextExpandedRows::Row& expanded{*view.expandedRows().find(row)};
        QVERIFY(expanded.more);
        QVERIFY(expanded.hasProgramLine());
        int lines{0};
        for (const auto& line : expanded.lines) lines += line.layout->lineCount();
        QCOMPARE(lines, int(FextExpandedRows::MAX_LINES));
        QVERIFY(view.rowHeight(row) <= most);
        if (row == 0) Shot(*f.page, QStringLiteral("expanded-more"));
        view.setExpanded(row, false);
    }
    QVERIFY(Expand(*f.page, 2));
    QVERIFY(!view.expandedRows().find(2)->more);
    QCOMPARE(int(view.expandedRows().find(2)->lines.size()), 12);
}

//! At most 16 rows are expanded at once: one more folds the first, and the row that expands stays in its place.
void FextExpandTests::boundedRows()
{
    ExpandFixture f(LongMessages(40, 60));
    FextTableView& view{f.view()};
    for (int row = 0; row < int(FextExpandedRows::MAX_ROWS); ++row) QVERIFY(Expand(*f.page, row));
    QCOMPARE(view.expandedRows().size(), FextExpandedRows::MAX_ROWS);
    QVERIFY(view.isExpanded(0));
    view.scrollTo(view.model()->index(20, 0), QAbstractItemView::PositionAtTop);
    const int top{f.top(22)};
    QVERIFY(Expand(*f.page, 22));
    QCOMPARE(view.expandedRows().size(), FextExpandedRows::MAX_ROWS);
    QVERIFY(!view.isExpanded(0));
    QVERIFY(view.isExpanded(1));
    QCOMPARE(f.top(22), top);
    QVERIFY(HeightsRight(*f.page));
}

//! A message whose text cannot be read says so under its beginning; folded and expanded again, it is read again.
void FextExpandTests::failedReads()
{
    ExpandFixture f({"a message", Words(600), "another"});
    FextTableView& view{f.view()};
    f.record->FailScript({1, 0});
    view.setExpanded(1, true);
    QVERIFY(TextsRead(*f.page));
    const FextExpandedRows::Row* row{view.expandedRows().find(1)};
    QVERIFY(row && row->state == RowState::FAILED);
    QVERIFY(row->hasProgramLine());
    QCOMPARE(view.rowHeight(1), 2 * f.oneLine());
    Shot(*f.page, QStringLiteral("expanded-failed"));
    view.setExpanded(1, false);
    QCOMPARE(view.rowHeight(1), f.oneLine());
    f.record->Repair({1, 0});
    QVERIFY(Expand(*f.page, 1));
    QVERIFY(HeightsRight(*f.page));
}

//! A row that folds before its text has come takes no text; the row does not change its height until the text comes.
void FextExpandTests::foldedWhileRead()
{
    ExpandFixture f({"a message", Words(60), Words(60, "other")});
    FextTableView& view{f.view()};
    ReadGate gate(*f.record);
    gate.Hold();
    ClickArrow(*f.page, 1);
    QVERIFY(WaitFor([&] { return gate.waiting.load() > 0; }));
    QVERIFY(view.isExpanded(1));
    QCOMPARE(view.rowHeight(1), f.oneLine());
    Grab(*f.page);
    ClickArrow(*f.page, 1);
    QVERIFY(!view.isExpanded(1));
    // Expanded again before the first read ended: only the second text counts.
    ClickArrow(*f.page, 1);
    view.setExpanded(2, true);
    view.setExpanded(2, false);
    gate.Release();
    QVERIFY(TextsRead(*f.page));
    QTest::qWait(20);
    QCOMPARE(ExpandedRows(*f.page), QStringList{QStringLiteral("word1")});
    QVERIFY(HeightsRight(*f.page));
    QCOMPARE(gate.on_gui.load(), 0);
}

//! A row that would end below the screen moves up, but never above its top; the rows on the screen stay in their places
//! when a row above the screen changes its height.
void FextExpandTests::placesKept()
{
    ExpandFixture f(LongMessages(60, 60));
    FextTableView& view{f.view()};
    const int screen{view.viewport()->height()};
    view.scrollTo(view.model()->index(20, 0), QAbstractItemView::PositionAtTop);
    QCOMPARE(f.top(20), 0);
    // In the middle: the first line stays.
    const int middle{f.top(25)};
    QVERIFY(Expand(*f.page, 25));
    QCOMPARE(f.top(25), middle);
    QCOMPARE(f.top(20), 0);
    view.setExpanded(25, false);
    QCOMPARE(f.top(25), middle);
    // The last whole row on the screen: it moves up as far as its end.
    int last{20};
    while (f.top(last + 1) + f.oneLine() <= screen) ++last;
    QVERIFY(Expand(*f.page, last));
    QCOMPARE(f.top(last) + view.rowHeight(last), screen);
    view.setExpanded(last, false);
    // A row above the screen, expanded from the program: the screen stays.
    view.scrollTo(view.model()->index(30, 0), QAbstractItemView::PositionAtTop);
    QVERIFY(Expand(*f.page, 10));
    QCOMPARE(f.top(30), 0);
    view.setExpanded(10, false);
    QCOMPARE(f.top(30), 0);
    // An expanded row whose first line is above the screen comes to the top when it folds.
    QVERIFY(Expand(*f.page, 30));
    view.verticalScrollBar()->setValue(view.verticalScrollBar()->value() + 2 * f.oneLine());
    QVERIFY(f.top(30) < 0);
    view.setExpanded(30, false);
    QCOMPARE(f.top(30), 0);
    QVERIFY(HeightsRight(*f.page));
}

//! The newest end: its last row expands inside the screen and new messages come in below it; a row further up that
//! expands keeps its place, and the list follows new messages again once the user is back at the end.
void FextExpandTests::newestEndFollowed()
{
    ExpandFixture f(LongMessages(60, 60));
    FakeRecord& record{*f.record};
    FextTableView& view{f.view()};
    QScrollBar& bar{*view.verticalScrollBar()};
    QCOMPARE(bar.value(), bar.maximum());
    QVERIFY(Expand(*f.page, 59));
    QCOMPARE(bar.value(), bar.maximum());
    const auto new_block = [&](int32_t height) {
        AddMessage(record, height, 0, "new " + Words(40), uint32_t(height + 1));
        record.Show({{0, height}});
        record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {height, height}));
        return WaitFor([&] { return f.model().rowCount() == height + 1; }) && f.settle();
    };
    QVERIFY(new_block(60));
    QCOMPARE(bar.value(), bar.maximum());
    QCOMPARE(ExpandedRows(*f.page), QStringList{QStringLiteral("m59")});
    QVERIFY(HeightsRight(*f.page));
    view.setExpanded(59, false);
    bar.setValue(bar.maximum());
    // A row in the middle of the screen grows downwards, so the newest message leaves the screen.
    const int top{f.top(50)};
    QVERIFY(top > 0);
    QVERIFY(Expand(*f.page, 50));
    QCOMPARE(f.top(50), top);
    QVERIFY(bar.value() < bar.maximum());
    QVERIFY(new_block(61));
    QCOMPARE(f.top(50), top);
    bar.setValue(bar.maximum());
    QVERIFY(new_block(62));
    QCOMPARE(bar.value(), bar.maximum());
    QCOMPARE(ExpandedRows(*f.page), QStringList{QStringLiteral("m50")});
}

//! Rows go and come around an expanded row: it stays expanded, at its height, and so does the place on the screen. A
//! row that goes itself folds, also when the user undoes it.
void FextExpandTests::listChanges()
{
    ExpandFixture f(LongMessages(60, 50));
    FakeRecord& record{*f.record};
    FextTableView& view{f.view()};
    view.scrollTo(view.model()->index(20, 0), QAbstractItemView::PositionAtTop);
    for (const int row : {21, 23, 40}) QVERIFY(Expand(*f.page, row));
    const auto shown = [&] { return ExpandedRows(*f.page); };
    const QStringList three{QStringLiteral("m21"), QStringLiteral("m23"), QStringLiteral("m40")};
    QCOMPARE(shown(), three);
    QAction* const hide{f.page->findChild<QAction*>(QStringLiteral("hideAction"))};
    QVERIFY(hide);
    // Rows above the screen go in one change.
    const int top{f.top(21)};
    for (int row = 2; row <= 5; ++row) f.page->moderation()->hideText(f.model().rowDataAt(row)->text_hash, "text");
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), 56);
    QCOMPARE(shown(), three);
    QVERIFY(HeightsRight(*f.page));
    QCOMPARE(f.top(17), top);
    // An expanded row goes: Undo brings it back folded.
    view.setCurrentIndex(view.model()->index(17, 0));
    hide->trigger();
    QVERIFY(f.settle());
    QCOMPARE(shown(), (QStringList{QStringLiteral("m23"), QStringLiteral("m40")}));
    QVERIFY(HeightsRight(*f.page));
    QVERIFY(f.page->statusLine()->undoButton()->isVisible());
    f.page->statusLine()->undoButton()->click();
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), 56);
    QCOMPARE(shown(), (QStringList{QStringLiteral("m23"), QStringLiteral("m40")}));
    QVERIFY(HeightsRight(*f.page));
    // The newest blocks go, with an expanded row in them, and others take their heights.
    record.RaiseRemovals();
    record.EraseRows({40, 59});
    for (int32_t h = 40; h < 45; ++h) AddMessage(record, h, 0, "again " + Words(40), uint32_t(h + 101));
    record.Show({{0, 44}});
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {40, 44}, {40, 59}));
    QVERIFY(WaitFor([&] { return f.model().rowCount() == 41; }));
    QVERIFY(f.settle());
    QVERIFY(!shown().contains(QStringLiteral("again")));
    QVERIFY(!shown().contains(QStringLiteral("m40")));
    QVERIFY(HeightsRight(*f.page));
}

//! A row that now holds another message folds: the text shown is always that of the message in the row.
void FextExpandTests::anotherMessageInTheRow()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h < 5; ++h) AddMessage(record, h, 0, "m" + ToString(h) + " " + Words(50), uint32_t(h + 1));
    record.Show({{0, 4}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "waiting " + Words(30)));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    QCOMPARE(f.kinds(), QStringLiteral("MMMMMU"));
    QVERIFY(Expand(*f.page, 2));
    // An unconfirmed message expands too, and folds when it gets into a block: that is another row of the list.
    QVERIFY(Expand(*f.page, 5));
    QCOMPARE(ExpandedRows(*f.page), (QStringList{QStringLiteral("m2"), QStringLiteral("waiting")}));
    AddMessage(record, 5, 0, "waiting " + Words(30), 500);
    record.SetBlock(5, BlockId(5), 1700000005);
    record.Show({{0, 5}});
    record.RemoveUnconfirmed(Txid(500), opreturn::MempoolRemovalReason::CONFIRMED, BlockId(5));
    record.PublishMempool();
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}));
    QVERIFY(WaitFor([&] { return f.model().rowCount() == 6 && f.kinds() == QStringLiteral("MMMMMM"); }));
    QCOMPARE(ExpandedRows(*f.page), QStringList{QStringLiteral("m2")});
    QVERIFY(HeightsRight(*f.page));
    // Block 2 is replaced by one with another message at the same place.
    record.RaiseRemovals();
    record.EraseRows({2, 2});
    AddMessage(record, 2, 0, "replaced " + Words(50), 202);
    record.Show({{0, 5}});
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {2, 2}, {2, 2}));
    QVERIFY(WaitFor([&] { return f.settle() && f.messages().at(2).startsWith(QStringLiteral("replaced")); }));
    QVERIFY(ExpandedRows(*f.page).isEmpty());
    QVERIFY(HeightsRight(*f.page));
}

//! A sorted list expands rows as the list in chain order does, and every switch of the order folds them all. Rows that
//! are hidden take nothing from the others.
void FextExpandTests::sortedList()
{
    ExpandFixture f(LongMessages(50, 50));
    FextTableView& view{f.view()};
    const auto sorted = [&](SortKey key, bool descending) {
        f.page->sortBy({key, descending});
        return WaitFor([&] { return !f.page->sortedModel()->state().reading; }) && f.settle();
    };
    QVERIFY(Expand(*f.page, 45));
    QVERIFY(sorted(SortKey::NEWEST, false));
    QVERIFY(f.page->sortedShown());
    QVERIFY(view.expandedRows().empty());
    QVERIFY(HeightsRight(*f.page));
    ClickArrow(*f.page, 3);
    QVERIFY(TextsRead(*f.page));
    QVERIFY(Expand(*f.page, 6));
    QCOMPARE(ExpandedRows(*f.page), (QStringList{QStringLiteral("m46"), QStringLiteral("m43")}));
    QVERIFY(view.rowHeight(3) > f.oneLine());
    Shot(*f.page, QStringLiteral("expanded-sorted"));
    // Row 1 goes: the rows after it move up, with their heights.
    view.setCurrentIndex(view.model()->index(1, 0));
    f.page->findChild<QAction*>(QStringLiteral("hideAction"))->trigger();
    QVERIFY(f.settle());
    QCOMPARE(view.model()->rowCount(), 49);
    QCOMPARE(ExpandedRows(*f.page), (QStringList{QStringLiteral("m46"), QStringLiteral("m43")}));
    QVERIFY(HeightsRight(*f.page));
    QVERIFY(sorted(SortKey::SIZE, true));
    QVERIFY(view.expandedRows().empty());
    QVERIFY(Expand(*f.page, 2));
    QVERIFY(sorted(SortKey::CHAIN, false));
    QVERIFY(view.expandedRows().empty());
    QVERIFY(HeightsRight(*f.page));
}

//! The texts wrap anew when the message column or the font changes, and the first row on the screen keeps its place.
void FextExpandTests::widthAndFont()
{
    ExpandFixture f(LongMessages(60, 60));
    FextTableView& view{f.view()};
    view.scrollTo(view.model()->index(20, 0), QAbstractItemView::PositionAtTop);
    QVERIFY(Expand(*f.page, 18));
    QVERIFY(Expand(*f.page, 22));
    const int height{view.rowHeight(22)};
    f.page->resize(1500, 680);
    QVERIFY(f.settle());
    QVERIFY(view.rowHeight(22) < height);
    QVERIFY(HeightsRight(*f.page));
    QCOMPARE(view.rowAt(0), 20);
    f.page->resize(1000, 680);
    QVERIFY(f.settle());
    QCOMPARE(view.rowHeight(22), height);
    QCOMPARE(view.horizontalScrollBar()->maximum(), 0);
    QVERIFY(HeightsRight(*f.page));
    QCOMPARE(view.rowAt(0), 20);
    // Every expanded row has the width of its cell now.
    for (FextExpandedRows::Row& row : view.expandedRows().rows()) {
        QCOMPARE(view.visualRect(row.index).left() + row.width <= Arrow(*f.page, row.index.row()).left(), true);
    }
    QFont larger{f.page->font()};
    larger.setPointSizeF(larger.pointSizeF() * 1.5);
    f.page->setFont(larger);
    QVERIFY(f.settle());
    QCOMPARE(view.verticalHeader()->defaultSectionSize(), fext::RowHeight(view.font()));
    QVERIFY(view.rowHeight(22) > height);
    QVERIFY(HeightsRight(*f.page));
}

//! A message runs in its own direction, line by line, and in a window that runs from right to left the arrow stands at
//! the left.
void FextExpandTests::rightToLeft()
{
    const std::string hebrew{Utf8Repeated({0x05E9, 0x05DC, 0x05D5, 0x05DD, 0x0020}, 300)};
    const std::vector<std::string> texts{"english line\n" + hebrew, hebrew, Words(60)};
    {
        ExpandFixture f(texts);
        QVERIFY(Expand(*f.page, 0));
        const FextExpandedRows::Row& row{*f.view().expandedRows().find(0)};
        QCOMPARE(row.lines[0].layout->textOption().textDirection(), Qt::LeftToRight);
        QCOMPARE(row.lines[1].layout->textOption().textDirection(), Qt::RightToLeft);
        QVERIFY(Expand(*f.page, 1));
        Shot(*f.page, QStringLiteral("expanded-hebrew"));
    }
    QApplication::setLayoutDirection(Qt::RightToLeft);
    ExpandFixture f(texts);
    FextTableView& view{f.view()};
    const QRect cell{view.visualRect(view.model()->index(2, FextMessageModel::MESSAGE_COLUMN))};
    const QRect arrow{Arrow(*f.page, 2)};
    QVERIFY(cell.contains(arrow));
    QVERIFY(arrow.right() < cell.center().x());
    ClickArrow(*f.page, 2);
    QVERIFY(TextsRead(*f.page));
    QVERIFY(view.isExpanded(2));
    QVERIFY(HeightsRight(*f.page));
    Shot(*f.page, QStringLiteral("expanded-rtl"));
}

//! The chat cards and a search show other lists: every row is folded in them, and back in the table.
void FextExpandTests::cardsAndSearch()
{
    ExpandFixture f(LongMessages(30, 50));
    FextTableView& view{f.view()};
    QVERIFY(Expand(*f.page, 28));
    f.page->showView(fext::ListView::CARDS);
    QVERIFY(f.settle());
    QVERIFY(view.expandedRows().empty());
    f.page->showView(fext::ListView::TABLE);
    QVERIFY(f.settle());
    QVERIFY(view.expandedRows().empty());
    QVERIFY(HeightsRight(*f.page));
    QVERIFY(Expand(*f.page, 28));
    QLineEdit* const box{f.page->searchBar()->edit()};
    QVERIFY(box);
    box->setText(QStringLiteral("m1"));
    QTest::keyClick(box, Qt::Key_Return);
    QVERIFY(WaitFor([&] { return f.settle() && f.model().rowCount() == 11; }));
    QVERIFY(view.expandedRows().empty());
    QVERIFY(HeightsRight(*f.page));
    QVERIFY(Expand(*f.page, 1));
    QCOMPARE(ExpandedRows(*f.page), QStringList{QStringLiteral("m10")});
    box->clear();
    QTest::keyClick(box, Qt::Key_Return);
    QVERIFY(WaitFor([&] { return f.settle() && f.model().rowCount() == 30; }));
    QVERIFY(view.expandedRows().empty());
    QVERIFY(HeightsRight(*f.page));
}

//! The page goes, and the program quits, while a text is read: nothing waits for it and nothing comes after.
void FextExpandTests::pageGoesWhileItReads()
{
    for (const bool shut_down_first : {false, true}) {
        ExpandFixture f(LongMessages(20, 50));
        ReadGate gate(*f.record);
        gate.Hold();
        f.view().setExpanded(5, true);
        QVERIFY(WaitFor([&] { return gate.waiting.load() > 0; }));
        if (shut_down_first) {
            f.page->shutdown();
            QVERIFY(f.view().expandedRows().empty());
            f.view().setExpanded(6, true);
            QVERIFY(f.view().expandedRows().empty());
            Grab(*f.page);
        }
        f.mirror.reset();
        f.page.reset();
        gate.Release();
        QTest::qWait(20);
        QVERIFY(WaitFor([&] { return f.record.use_count() == 1; }));
    }
}

//! Expanding and folding a row of a long list costs a layout of one row. With FEXT_MEASURE set, prints the time.
void FextExpandTests::largeListStaysFast()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h < 5000; ++h) AddMessage(record, h, 0, "m" + ToString(h) + " " + Words(300), uint32_t(h + 1));
    record.Show({{0, 4999}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextTableView& view{*f.page->tableView()};
    const int rows{view.model()->rowCount()};
    QVERIFY(rows > 16);
    QElapsedTimer timer;
    timer.start();
    for (int i = 0; i < 16; ++i) QVERIFY(Expand(*f.page, rows - 1 - i));
    Grab(*f.page);
    for (int i = 0; i < 16; ++i) view.setExpanded(rows - 1 - i, false);
    if (qEnvironmentVariableIsSet("FEXT_MEASURE")) qInfo("16 of %d rows expanded and folded in %lld ms", rows, static_cast<long long>(timer.elapsed()));
    QVERIFY(HeightsRight(*f.page));
}

//! Arrivals during expansion and sorting must not turn untrusted text into markup or active controls.
void FextExpandTests::hostileBurst()
{
    const std::string bad = u8"<b>plain</b> <> & \u202eUSD\u2066 \x01 end\n";
    auto series = LongMessages(250, 65);
    series[0] = bad + std::string(90000, 'x');
    ExpandFixture f(series);
    auto& page = *f.page;
    auto& view = f.view();
    auto& record = *f.record;
    const auto settled = [&] { return WaitFor([&] { return !page.sortedModel()->state().reading; }) && f.settle(); };
    page.sortBy({SortKey::SIZE, true});
    QVERIFY(settled());
    QVERIFY(Expand(page, 0));
    const auto* first = view.expandedRows().find(0);
    QVERIFY(first && !first->text.empty());
    const QString text{first->text.at(0).text.text()};
    QVERIFY(text.contains("<b>plain</b>"));
    QVERIFY(!text.contains(QChar(0x202e)) && !text.contains(QChar(0x2066)) && !text.contains(QChar(1)));
    int height{250};
    const std::string next = bad + Words(50);
    for (int batch = 0; batch < 10; ++batch) {
        for (int i = 0; i < 20; ++i) view.setExpanded(i, true);
        const int start{height};
        for (int i = 0; i < 200; ++i, ++height) AddMessage(record, height, 0, next, height + 1);
        record.Show({{0, height - 1}});
        record.Notify(Change(RecordChange::ROWS_ADDED, {start, height - 1}));
        QVERIFY(TextsRead(page));
        QVERIFY(view.expandedRows().size() <= FextExpandedRows::MAX_ROWS);
        QCOMPARE(view.model()->rowCount(), start);
        QVERIFY(HeightsRight(page));
        page.sortBy({SortKey::NEWEST, false});
        page.sortBy({SortKey::SIZE, true});
        QVERIFY(settled());
        QCOMPARE(view.model()->rowCount(), height);
        QVERIFY(Expand(page, 0));
        QVERIFY(HeightsRight(page));
    }
    QCOMPARE(view.model()->rowCount(), 2250);
}
