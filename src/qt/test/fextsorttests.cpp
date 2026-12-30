// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/test/fextsorttests.h>

#include <key_io.h>
#include <qt/fext/fextmessageactions.h>
#include <qt/fext/fextmessagedialog.h>
#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fextmoderation.h>
#include <qt/fext/fextpage.h>
#include <qt/fext/fextsearchbar.h>
#include <qt/fext/fextsettings.h>
#include <qt/fext/fextsortbar.h>
#include <qt/fext/fextsortedlist.h>
#include <qt/fext/fexttableview.h>
#include <qt/test/fexttestutil.h>
#include <script/standard.h>
#include <test/util/opreturn.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QElapsedTimer>
#include <QHeaderView>
#include <QLineEdit>
#include <QMenu>
#include <QScrollBar>
#include <QSettings>
#include <QTest>
#include <QThread>
#include <QToolButton>

using namespace fexttest;
using fext::SortKey;
using fext::SortOrder;
using opreturn::RecordChange;
using opreturn::RowKey;
using opreturn::TxBrief;
using opreturn::VisibilityRef;

namespace {

std::unique_ptr<QtMessageLog> g_qt_messages;

//! The message at (height, 0) with transaction height + 1, its fee and payer as given (fee -1: not known).
void AddPriced(FakeRecord& record, int32_t height, const std::string& text, CAmount fee, uint32_t vsize = 200)
{
    TxBrief tx{Brief(uint32_t(height + 1), 1700000000 + uint32_t(height))};
    tx.fee = fee;
    tx.vsize = vsize;
    record.AddRow({height, 0}, Script(text), tx);
}

//! Whether the read of the sorted list has ended, and the page has handled it.
bool Sorted(PageFixture& f)
{
    const bool ended{WaitFor([&] { return !f.page->sortedModel()->state().reading; })};
    return ended && f.settle();
}

//! The message texts of the table, top to bottom, whichever model it shows.
QStringList Shown(PageFixture& f)
{
    QStringList texts;
    const QAbstractItemModel& model{*f.page->tableView()->model()};
    for (int row = 0; row < model.rowCount(); ++row) texts << model.index(row, FextMessageModel::MESSAGE_COLUMN).data().toString();
    return texts;
}

//! Clicks the header of a column as the user does.
void ClickHeader(FextPage& page, int column)
{
    QHeaderView& header{*page.tableView()->horizontalHeader()};
    const QPoint place(header.sectionViewportPosition(column) + header.sectionSize(column) / 2, header.height() / 2);
    QTest::mouseClick(header.viewport(), Qt::LeftButton, Qt::NoModifier, place);
}

void Choose(FextPage& page, int row)
{
    FextTableView& view{*page.tableView()};
    view.selectionModel()->setCurrentIndex(view.model()->index(row, FextMessageModel::MESSAGE_COLUMN), QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
}

//! Holds every read of the record that is not made on the GUI thread, from Hold to Release.
class ReadGate
{
public:
    explicit ReadGate(FakeRecord& record)
    {
        QThread* const gui{QCoreApplication::instance()->thread()};
        record.BeforeRead([this, gui](const VisibilityRef&) {
            ++reads;
            if (QThread::currentThread() == gui) {
                ++on_gui;
                return;
            }
            std::unique_lock<std::mutex> lock(m_mutex);
            if (m_held) ++waiting;
            m_changed.wait(lock, [this] { return !m_held; });
        });
    }
    ~ReadGate() { Release(); }
    void Hold()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_held = true;
    }
    void Release()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_held = false;
        m_changed.notify_all();
    }
    std::atomic<int> reads{0};
    std::atomic<int> on_gui{0};
    std::atomic<int> waiting{0};

private:
    std::mutex m_mutex;
    std::condition_variable m_changed;
    bool m_held{false};
};

} // namespace

void FextSortTests::init()
{
    QSettings().remove(QStringLiteral("fext"));
    QSettings().setValue(QStringLiteral("fext/introShown"), true);
    g_qt_messages = std::make_unique<QtMessageLog>();
}

void FextSortTests::cleanup()
{
    const QStringList messages{g_qt_messages->messages()};
    g_qt_messages.reset();
    QSettings().remove(QStringLiteral("fext"));
    QVERIFY2(messages.isEmpty(), qPrintable(messages.join(QStringLiteral("\n"))));
}

//! Every order puts the messages where it says, confirmed and unconfirmed alike: messages that are equal in it stand
//! newest first, and those whose fee or payer is not known stand after the others in both directions.
void FextSortTests::eachOrder()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddPriced(record, 0, "oldest, dear", 90000);
    AddPriced(record, 1, "same size a", 2000);
    AddPriced(record, 2, "same size b", 2000);
    AddPriced(record, 3, "fee not known", -1);
    // A fee of 3 atoms more on 200 vbytes: orders compare more than the one digit the column shows.
    AddPriced(record, 4, "a longer message than all the others here", 2003);
    TxBrief burning{Brief(6, 1700000005)};
    burning.fee = 500;
    opreturn::RowView view;
    const opreturn::ParsedScript parsed{opreturn::ParseOpReturn(Script("burned five"), opreturn::PARSE_FACTS)};
    view.key = {5, 0};
    view.flags = parsed.flags;
    view.data_size = uint32_t(parsed.data_size);
    view.value = 5 * COIN;
    view.tx = burning;
    record.AddView(view, Script("burned five"));
    TxBrief coinbase{Brief(7, 1700000006)};
    coinbase.paid_by_kind = opreturn::PaidByKind::COINBASE;
    coinbase.paid_by.clear();
    coinbase.fee = -1;
    record.AddRow({6, 0}, Script("coinbase"), coinbase);
    record.Show({{0, 6}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "unconfirmed one"));
    opreturn::MempoolEntry known{Unconfirmed(501, "unconfirmed, paid well")};
    known.tx.paid_by_kind = opreturn::PaidByKind::SCRIPT;
    known.tx.paid_by = Brief(501, 0).paid_by;
    known.tx.fee = 100000;
    record.PutUnconfirmed(known);
    record.PublishMempool();
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    const auto sorted = [&](SortKey key, bool descending) {
        f.page->sortBy({key, descending});
        if (!Sorted(f) || !f.page->sortedShown()) return QStringList{};
        return Shown(f);
    };

    const QString one{QStringLiteral("unconfirmed one")}, well{QStringLiteral("unconfirmed, paid well")}, base{QStringLiteral("coinbase")},
        burned{QStringLiteral("burned five")}, longer{QStringLiteral("a longer message than all the others here")}, unknown{QStringLiteral("fee not known")},
        b{QStringLiteral("same size b")}, a{QStringLiteral("same size a")}, dear{QStringLiteral("oldest, dear")};
    QCOMPARE(sorted(SortKey::NEWEST, false), (QStringList{well, one, base, burned, longer, unknown, b, a, dear}));
    QCOMPARE(sorted(SortKey::SIZE, true), (QStringList{longer, well, one, unknown, dear, burned, b, a, base}));
    QCOMPARE(sorted(SortKey::SIZE, false), (QStringList{base, burned, b, a, dear, unknown, one, well, longer}));
    QCOMPARE(sorted(SortKey::FEE_RATE, true), (QStringList{well, dear, longer, b, a, burned, one, base, unknown}));
    QCOMPARE(sorted(SortKey::FEE_RATE, false), (QStringList{burned, b, a, longer, dear, well, one, base, unknown}));
    QCOMPARE(sorted(SortKey::BURNED, true), (QStringList{burned, well, one, base, longer, unknown, b, a, dear}));
    QCOMPARE(sorted(SortKey::BURNED, false), (QStringList{well, one, base, longer, unknown, b, a, dear, burned}));
    // The payers by their addresses, as the user reads them.
    std::vector<std::pair<QString, QString>> payers;
    for (const auto& message : std::vector<std::pair<uint32_t, QString>>{{1, dear}, {2, a}, {3, b}, {4, unknown}, {5, longer}, {6, burned}, {501, well}}) {
        CTxDestination destination;
        QVERIFY(ExtractDestination(Brief(message.first, 0).paid_by, destination));
        payers.emplace_back(QString::fromStdString(EncodeDestination(destination)), message.second);
    }
    std::sort(payers.begin(), payers.end());
    QStringList up, down;
    for (const auto& payer : payers) {
        up << payer.second;
        down.prepend(payer.second);
    }
    QCOMPARE(sorted(SortKey::PAID_BY, false), up + QStringList({one, base}));
    QCOMPARE(sorted(SortKey::PAID_BY, true), down + QStringList({one, base}));
    // A row looks as it does in chain order: every cell is the same.
    const FextSortedModel& model{*f.page->sortedModel()};
    for (int row = 0; row < model.rowCount(); ++row) {
        const int chain{f.model().rowOfItem(model.itemKeyAt(row))};
        QVERIFY(chain >= 0);
        for (int column = 0; column < FextMessageModel::COLUMN_COUNT; ++column) {
            for (const int role : {int(Qt::DisplayRole), int(Qt::AccessibleTextRole), int(FextMessageModel::PaidByRole), int(FextMessageModel::TxidRole), int(FextMessageModel::StateRole)}) {
                QCOMPARE(model.index(row, column).data(role), f.model().index(chain, column).data(role));
            }
        }
    }
    QCOMPARE(f.page->sortBar()->text(), QStringLiteral("Paid by, Z to A: 9 messages."));
}

//! A click on a header sorts by its column, a second one the other way round and a third shows chain order again;
//! Time and Block know the newest first and chain order; the others do not sort. The arrow follows.
void FextSortTests::headerClicks()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h < 30; ++h) AddPriced(record, h, std::string(size_t(h * 7 % 30 + 1), 'x'), 1000 + h);
    record.Show({{0, 29}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    // Wide enough for every column but Burned and the others hidden by default.
    f.page->resize(1500, 680);
    QVERIFY(f.settle());
    QHeaderView& header{*f.page->tableView()->horizontalHeader()};
    QVERIFY(!header.isSectionHidden(FextMessageModel::SIZE_COLUMN));
    QVERIFY(header.isSortIndicatorShown());
    // Chain order: the blocks go up from top to bottom.
    QCOMPARE(header.sortIndicatorSection(), int(FextMessageModel::BLOCK_COLUMN));
    QCOMPARE(header.sortIndicatorOrder(), Qt::AscendingOrder);
    QVERIFY(f.page->sortBar()->isHidden());
    const auto click = [&](int column) {
        ClickHeader(*f.page, column);
        return Sorted(f);
    };
    struct Step {
        int column;
        SortOrder order;
        int arrow;
        Qt::SortOrder direction;
    };
    const int size{FextMessageModel::SIZE_COLUMN}, block{FextMessageModel::BLOCK_COLUMN}, time{FextMessageModel::TIME_COLUMN}, fee{FextMessageModel::FEE_RATE_COLUMN},
        payer{FextMessageModel::PAID_BY_COLUMN}, message{FextMessageModel::MESSAGE_COLUMN};
    const std::vector<Step> steps{
        {size, {SortKey::SIZE, true}, size, Qt::DescendingOrder},
        {size, {SortKey::SIZE, false}, size, Qt::AscendingOrder},
        {size, {}, block, Qt::AscendingOrder},
        {payer, {SortKey::PAID_BY, false}, payer, Qt::AscendingOrder},
        {payer, {SortKey::PAID_BY, true}, payer, Qt::DescendingOrder},
        {fee, {SortKey::FEE_RATE, true}, fee, Qt::DescendingOrder},
        {message, {SortKey::FEE_RATE, true}, fee, Qt::DescendingOrder},
        {time, {SortKey::NEWEST, false}, time, Qt::DescendingOrder},
        {time, {}, time, Qt::AscendingOrder},
        {message, {}, time, Qt::AscendingOrder},
        {block, {SortKey::NEWEST, false}, block, Qt::DescendingOrder},
        {block, {}, block, Qt::AscendingOrder},
    };
    for (size_t i = 0; i < steps.size(); ++i) {
        const Step& step{steps[i]};
        QVERIFY(click(step.column));
        QVERIFY2(f.page->sortedModel()->order() == step.order, qPrintable(QString::number(i)));
        QCOMPARE(f.page->sortedShown(), step.order.key != SortKey::CHAIN);
        QCOMPARE(f.page->sortBar()->isHidden(), step.order.key == SortKey::CHAIN);
        QCOMPARE(header.sortIndicatorSection(), step.arrow);
        QCOMPARE(header.sortIndicatorOrder(), step.direction);
        if (step.order.key == SortKey::CHAIN) {
            QCOMPARE(f.page->tableView()->model(), static_cast<const QAbstractItemModel*>(&f.model()));
            QCOMPARE(f.messages().size(), 30);
        }
    }
    // A click on a header chooses no row.
    QVERIFY(!f.page->tableView()->selectionModel()->hasSelection());
}

//! "Sort table by" in the More menu offers every order, from the keyboard too, marks the one there is, and is not
//! offered while the cards are shown.
void FextSortTests::menuSorts()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h < 5; ++h) AddMessage(record, h, 0, std::string(size_t(5 - h), 'm'), uint32_t(h + 1));
    record.Show({{0, 4}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    QAction* const entry{f.page->findChild<QAction*>(QStringLiteral("sortMenuAction"))};
    QVERIFY(entry && entry->menu());
    const QList<QAction*> actions{entry->menu()->actions()};
    QStringList names;
    for (const QAction* const action : actions) names << action->text();
    QCOMPARE(names, (QStringList{QStringLiteral("Newest at the bottom"), QStringLiteral("Newest first"), QStringLiteral("Largest first"), QStringLiteral("Smallest first"),
                                 QStringLiteral("Highest fee rate first"), QStringLiteral("Lowest fee rate first"), QStringLiteral("Most burned first"),
                                 QStringLiteral("Least burned first"), QStringLiteral("Paid by, A to Z"), QStringLiteral("Paid by, Z to A")}));
    QVERIFY(actions[0]->isChecked());
    for (int i = actions.size() - 1; i >= 0; --i) {
        actions[i]->trigger();
        QVERIFY(Sorted(f));
        for (int j = 0; j < actions.size(); ++j) QCOMPARE(actions[j]->isChecked(), i == j);
        QCOMPARE(f.page->sortBar()->text().startsWith(names[i] + QStringLiteral(":")), i > 0);
        QCOMPARE(f.page->sortedShown(), i > 0);
    }
    f.page->showView(fext::ListView::CARDS);
    QMenu* const more{entry->associatedWidgets().isEmpty() ? nullptr : qobject_cast<QMenu*>(entry->associatedWidgets().at(0))};
    QVERIFY(more);
    Q_EMIT more->aboutToShow();
    QVERIFY(!entry->isEnabled());
    f.page->showView(fext::ListView::TABLE);
    Q_EMIT more->aboutToShow();
    QVERIFY(entry->isEnabled());
}

//! A sorted list stands still while messages arrive: the line above it says so, and Refresh reads it again, with the
//! place on the screen and the current row where they were.
void FextSortTests::standsStillAndRefreshes()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h < 300; ++h) AddMessage(record, h, 0, "message " + std::string(size_t(h), 'x'), uint32_t(h + 1));
    record.Show({{0, 299}});
    record.SetMempool(true);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    f.page->sortBy({SortKey::SIZE, true});
    QVERIFY(Sorted(f));
    FextTableView& view{*f.page->tableView()};
    const FextSortBar& bar{*f.page->sortBar()};
    QCOMPARE(bar.text(), QStringLiteral("Largest first: 300 messages."));
    QCOMPARE(view.verticalScrollBar()->value(), 0);
    QCOMPARE(view.rowAt(0), 0);
    Shot(*f.page, "sorted-largest");
    const QStringList before{Shown(f)};

    // A block with a message of the size of the 100th, and an unconfirmed one larger than all.
    AddMessage(record, 300, 0, "message " + std::string(200, 'y'), 9000);
    record.Show({{0, 300}});
    record.Notify(Change(RecordChange::ROWS_ADDED, {300, 300}));
    record.PutUnconfirmed(Unconfirmed(9001, std::string(1000, 'z')));
    record.PublishMempool();
    QVERIFY(WaitFor([&] { return bar.text().contains(QStringLiteral("New messages")); }));
    QVERIFY(f.settle());
    QCOMPARE(Shown(f), before);
    QCOMPARE(bar.text(), QStringLiteral("Largest first: 300 messages. New messages arrived."));
    QVERIFY(bar.refreshButton()->isVisible() && !bar.stopButton()->isVisible());
    Shot(*f.page, "sorted-new-messages");

    // Scrolled down with a row chosen: both stay. The two new rows stand above, or among them.
    view.verticalScrollBar()->setValue(view.verticalHeader()->sectionPosition(150) + 3);
    const QString first{view.model()->index(150, FextMessageModel::MESSAGE_COLUMN).data().toString()};
    Choose(*f.page, 155);
    const QString chosen{view.currentIndex().data().toString()};
    view.verticalScrollBar()->setValue(view.verticalHeader()->sectionPosition(150) + 3);
    bar.refreshButton()->click();
    QVERIFY(Sorted(f));
    QCOMPARE(Shown(f).size(), 302);
    QCOMPARE(bar.text(), QStringLiteral("Largest first: 302 messages."));
    QCOMPARE(view.rowAt(0), 152);
    QCOMPARE(view.model()->index(152, FextMessageModel::MESSAGE_COLUMN).data().toString(), first);
    QCOMPARE(view.rowViewportPosition(152), -3);
    QCOMPARE(view.currentIndex().data().toString(), chosen);
    QVERIFY(view.selectionModel()->isRowSelected(157, QModelIndex()));
    // At the top, a refresh shows the new first row.
    view.verticalScrollBar()->setValue(0);
    record.PutUnconfirmed(Unconfirmed(9002, std::string(1500, 'w')));
    record.PublishMempool();
    QVERIFY(WaitFor([&] { return bar.text().contains(QStringLiteral("New messages")); }));
    bar.refreshButton()->click();
    QVERIFY(Sorted(f));
    QCOMPARE(view.rowAt(0), 0);
    QVERIFY(Shown(f).at(0).startsWith(QStringLiteral("www")));
    // An unconfirmed message that a block took in is a change, not a new message.
    AddMessage(record, 301, 0, std::string(1500, 'w'), 9002);
    record.Show({{0, 301}});
    record.RemoveUnconfirmed(Txid(9002), opreturn::MempoolRemovalReason::CONFIRMED, FakeRecord::BlockHash(301));
    record.PublishMempool();
    QVERIFY(WaitFor([&] { return bar.text().contains(QStringLiteral("have changed")); }));
}

//! What the user hides leaves a sorted list at once, with the current row handed on; Undo brings it back to its place
//! without a read.
void FextSortTests::hiddenRowsGoAtOnce()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h < 200; ++h) AddMessage(record, h, 0, "text " + std::string(size_t(h + 1), 'x'), uint32_t(h + 1));
    record.Show({{0, 199}});
    ReadGate gate(record);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    f.page->sortBy({SortKey::SIZE, false});
    QVERIFY(Sorted(f));
    FextTableView& view{*f.page->tableView()};
    const QStringList all{Shown(f)};
    view.verticalScrollBar()->setValue(view.verticalHeader()->sectionPosition(100));
    Choose(*f.page, 105);
    view.verticalScrollBar()->setValue(view.verticalHeader()->sectionPosition(100));
    view.setFocus();
    QAction* const hide{f.page->findChild<QAction*>(QStringLiteral("hideAction"))};
    QVERIFY(hide);
    hide->trigger();
    QStringList left{all};
    left.removeAt(105);
    QCOMPARE(Shown(f), left);
    QCOMPARE(view.currentIndex().data().toString(), all[106]);
    QCOMPARE(view.rowAt(0), 100);
    hide->trigger();
    left.removeAt(105);
    QCOMPARE(Shown(f), left);
    QCOMPARE(view.currentIndex().data().toString(), all[107]);
    QVERIFY(f.settle());
    QCOMPARE(f.page->sortBar()->text(), QStringLiteral("Smallest first: 198 messages."));
    // Undo takes back the last one, in place.
    f.page->statusLine()->undoButton()->click();
    left.insert(105, all[106]);
    QCOMPARE(Shown(f), left);
    QCOMPARE(view.currentIndex().data().toString(), all[107]);
    // The first row on the screen may be the one that goes.
    Choose(*f.page, 100);
    view.verticalScrollBar()->setValue(view.verticalHeader()->sectionPosition(100) + 5);
    hide->trigger();
    QCOMPARE(view.model()->index(view.rowAt(0), FextMessageModel::MESSAGE_COLUMN).data().toString(), all[101]);
    // A muted payer and a hidden text go too, and the list in chain order follows: it is right when it is shown again.
    QVERIFY(f.settle());
    f.page->moderation()->mutePayer(Brief(11, 0).paid_by);
    QVERIFY(!Shown(f).contains(all[10]));
    const FextRowData* const row{f.page->sortedModel()->rowDataAt(20)};
    QVERIFY(row && row->has_text_hash);
    const QString text{Shown(f).at(20)};
    f.page->moderation()->hideText(row->text_hash, "text");
    QVERIFY(!Shown(f).contains(text));
    const int listed{f.page->tableView()->model()->rowCount()};
    f.page->sortBy({});
    QVERIFY(!f.page->sortedShown());
    QCOMPARE(f.messages().size(), listed);
    QVERIFY(!f.messages().contains(text));
    QCOMPARE(gate.on_gui.load(), 0);
}

//! A search and an order go together: the list found is sorted, and an ended search sorts every message again.
void FextSortTests::searchedAndSorted()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h < 100; ++h) AddMessage(record, h, 0, (h % 10 == 0 ? "find me " : "other ") + std::string(size_t(100 - h), 'x'), uint32_t(h + 1));
    record.Show({{0, 99}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    const auto search = [&](const QString& text) {
        f.page->searchBar()->setMode(FextSearchBar::Mode::TEXT);
        f.page->searchBar()->edit()->setText(text);
        QTest::keyClick(f.page->searchBar()->edit(), Qt::Key_Return);
        return Sorted(f);
    };
    f.page->sortBy({SortKey::SIZE, false});
    QVERIFY(Sorted(f));
    QVERIFY(search(QStringLiteral("find")));
    QStringList found{Shown(f)};
    QCOMPARE(found.size(), 10);
    QVERIFY(std::is_sorted(found.begin(), found.end(), [](const QString& a, const QString& b) { return a.size() < b.size(); }));
    // The line above the sorted list speaks for the search too; the search's own line would tell of the other list.
    QCOMPARE(f.page->sortBar()->text(), QStringLiteral("Smallest first: 10 messages."));
    QVERIFY(f.page->statusLine()->text().isEmpty());
    // Another order of what was found.
    f.page->sortBy({SortKey::NEWEST, false});
    QVERIFY(Sorted(f));
    QCOMPARE(Shown(f).size(), 10);
    // Back to chain order: the messages found, and the search's line.
    f.page->sortBy({});
    QCOMPARE(f.messages().size(), 10);
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("Searched every message on this computer: 10 found."));
    // Sorted while a search runs, which then ends.
    f.page->sortBy({SortKey::SIZE, true});
    QVERIFY(Sorted(f));
    QCOMPARE(Shown(f).size(), 10);
    QTest::keyClick(f.page->searchBar()->edit(), Qt::Key_Escape);
    QVERIFY(!f.page->searching());
    QVERIFY(Sorted(f));
    QCOMPARE(Shown(f).size(), 100);
    QCOMPARE(f.page->sortBar()->text(), QStringLiteral("Largest first: 100 messages."));
    // Nothing found.
    QVERIFY(search(QStringLiteral("not there")));
    QCOMPARE(Shown(f).size(), 0);
    QCOMPARE(f.page->sortBar()->text(), QStringLiteral("Largest first: 0 messages."));
}

//! Back in chain order, the list is where it was before it was sorted; or around the message chosen in the sorted
//! list, which then is the current row.
void FextSortTests::backToChainOrder()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h < 6000; ++h) AddMessage(record, h, 0, "m" + std::to_string(h) + std::string(size_t((h * 37) % 500), 'x'), uint32_t(h + 1));
    record.Show({{0, 5999}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextTableView& view{*f.page->tableView()};
    // At the newest end, which a new message moves on while the sorted list is shown.
    f.page->sortBy({SortKey::SIZE, true});
    QVERIFY(Sorted(f));
    AddMessage(record, 6000, 0, "the newest", 6001);
    record.Show({{0, 6000}});
    record.Notify(Change(RecordChange::ROWS_ADDED, {6000, 6000}));
    QVERIFY(f.settle());
    f.page->sortBar()->chainButton()->click();
    QVERIFY(!f.page->sortedShown());
    QVERIFY(f.settle());
    QCOMPARE(f.messages().constLast(), QStringLiteral("the newest"));
    QVERIFY(view.rowAt(view.viewport()->height() - 1) == view.model()->rowCount() - 1 || view.verticalScrollBar()->value() == view.verticalScrollBar()->maximum());
    // In the middle, with a current row.
    view.verticalScrollBar()->setValue(view.verticalScrollBar()->maximum() / 2);
    QVERIFY(f.settle());
    const FextMessageModel::Anchor anchor{f.model().anchorAt(view.rowAt(0))};
    Choose(*f.page, view.rowAt(0) + 3);
    const FextItemKey current{f.model().itemKeyAt(view.currentIndex().row())};
    f.page->sortBy({SortKey::SIZE, false});
    QVERIFY(Sorted(f));
    QVERIFY(!view.currentIndex().isValid());
    f.page->sortBy({});
    QVERIFY(f.settle());
    QCOMPARE(f.model().anchorAt(view.rowAt(0)).key, anchor.key);
    QCOMPARE(f.model().itemKeyAt(view.currentIndex().row()).key, current.key);
    // Around the message chosen, far from there.
    f.page->sortBy({SortKey::SIZE, false});
    QVERIFY(Sorted(f));
    Choose(*f.page, 5);
    const RowKey chosen{f.page->sortedModel()->itemKeyAt(5).key};
    f.page->sortBy({});
    QVERIFY(f.settle());
    QVERIFY(view.currentIndex().isValid());
    QCOMPARE(f.model().itemKeyAt(view.currentIndex().row()).key, chosen);
    QVERIFY(view.visualRect(view.currentIndex()).intersects(view.viewport()->rect()));
}

//! A sorted list holds the first rows of its order, however many messages there are, and says how many it read; the
//! newest first ends its read there.
void FextSortTests::boundedRows()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h < 3000; ++h) AddMessage(record, h, 0, std::string(size_t((h * 7919) % 3000 + 1), 'x'), uint32_t(h + 1));
    record.Show({{0, 2999}});
    ReadGate gate(record);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    f.page->sortedModel()->setMaxRowsForTest(50);
    f.page->sortBy({SortKey::SIZE, true});
    QVERIFY(Sorted(f));
    const FextSortedModel& model{*f.page->sortedModel()};
    QCOMPARE(model.rowCount(), 50);
    for (int row = 0; row < 50; ++row) QCOMPARE(model.rowDataAt(row)->data_size, uint32_t(3000 - row));
    QCOMPARE(f.page->sortBar()->text(), QStringLiteral("Largest first: the first 50 of %1 messages.").arg(QLocale().toString(3000)));
    // Hidden, one is no longer counted, and the list is one shorter until it is read again.
    Choose(*f.page, 0);
    f.page->findChild<QAction*>(QStringLiteral("hideAction"))->trigger();
    QCOMPARE(f.page->sortBar()->text(), QStringLiteral("Largest first: the first 49 of %1 messages.").arg(QLocale().toString(2999)));
    f.page->sortedModel()->refresh();
    QVERIFY(Sorted(f));
    QCOMPARE(model.rowCount(), 50);
    QCOMPARE(model.rowDataAt(0)->data_size, uint32_t(2999));
    const int before{gate.reads.load()};
    f.page->sortBy({SortKey::NEWEST, false});
    QVERIFY(Sorted(f));
    QCOMPARE(model.rowCount(), 50);
    QCOMPARE(f.page->sortBar()->text(), QStringLiteral("Newest first: the newest 50 messages."));
    // One batch of rows, the 50 cells and the look-ups around them: not the history.
    QVERIFY2(gate.reads.load() - before < 60, qPrintable(QString::number(gate.reads.load() - before)));
    // The export offers what the list holds.
    size_t total{0};
    QCOMPARE(model.messageItems(0, 49, 10, total).size(), size_t(10));
    QCOMPARE(total, size_t(50));
}

//! Stop ends a read: without rows to show the table goes back to chain order, with them it keeps them and their order.
void FextSortTests::stoppedReads()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 99);
    record.Show({{0, 99}});
    ReadGate gate(record);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    const QStringList chain{Shown(f)};
    FextSortBar& bar{*f.page->sortBar()};

    gate.Hold();
    f.page->sortBy({SortKey::SIZE, true});
    QVERIFY(WaitFor([&] { return gate.waiting.load() > 0; }));
    // Until the first rows come, the table shows what it showed.
    QVERIFY(!f.page->sortedShown());
    QCOMPARE(Shown(f), chain);
    QCOMPARE(bar.text(), QStringLiteral("Largest first: sorting, 0 messages read so far."));
    QVERIFY(bar.stopButton()->isVisible() && !bar.refreshButton()->isVisible());
    Shot(*f.page, "sorted-reading");
    bar.stopButton()->click();
    QVERIFY(bar.isHidden());
    QVERIFY(f.page->sortedModel()->order() == SortOrder{});
    QCOMPARE(f.page->tableView()->horizontalHeader()->sortIndicatorSection(), int(FextMessageModel::BLOCK_COLUMN));
    gate.Release();
    QVERIFY(f.settle());
    QCOMPARE(Shown(f), chain);

    f.page->sortBy({SortKey::SIZE, true});
    QVERIFY(Sorted(f));
    const QStringList largest{Shown(f)};
    gate.waiting = 0;
    gate.Hold();
    f.page->sortBy({SortKey::NEWEST, false});
    QVERIFY(WaitFor([&] { return gate.waiting.load() > 0; }));
    QCOMPARE(Shown(f), largest);
    QCOMPARE(f.page->tableView()->horizontalHeader()->sortIndicatorSection(), int(FextMessageModel::BLOCK_COLUMN));
    bar.stopButton()->click();
    QVERIFY(f.page->sortedModel()->order() == (SortOrder{SortKey::SIZE, true}));
    QCOMPARE(f.page->tableView()->horizontalHeader()->sortIndicatorSection(), int(FextMessageModel::SIZE_COLUMN));
    QCOMPARE(bar.text(), QStringLiteral("Largest first: 100 messages."));
    QCOMPARE(Shown(f), largest);
    // A search that is stopped: the rows held are not those it asks for, so the table shows the search in chain order.
    f.page->searchBar()->edit()->setText(QStringLiteral("message 42"));
    QTest::keyClick(f.page->searchBar()->edit(), Qt::Key_Return);
    QVERIFY(f.page->sortedModel()->state().reading);
    bar.stopButton()->click();
    QVERIFY(!f.page->sortedShown());
    gate.Release();
    QCOMPARE(f.messages(), QStringList{QStringLiteral("message 42")});
    // A result that was on its way when it was stopped changes nothing.
    QTest::qWait(50);
    QVERIFY(!f.page->sortedShown());
}

//! A block whose rows cannot be read is left out and said; a record that cannot be read at all is said too, with the
//! list in chain order on the screen, and Refresh tries again.
void FextSortTests::failedReads()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 99);
    record.Show({{0, 99}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    record.FailRow({50, 0});
    f.page->sortBy({SortKey::SIZE, false});
    QVERIFY(Sorted(f));
    QCOMPARE(Shown(f).size(), 99);
    QCOMPARE(f.page->sortBar()->text(), QStringLiteral("Smallest first: 99 messages. 1 block could not be read."));
    record.Repair({50, 0});
    f.page->sortBar()->refreshButton()->click();
    QVERIFY(Sorted(f));
    QCOMPARE(f.page->sortBar()->text(), QStringLiteral("Smallest first: 100 messages."));
    // The rows held stay when a read of the same messages fails.
    record.FailNext(FakeRecord::Read::ROWS, 100000);
    f.page->sortBar()->refreshButton()->click();
    QVERIFY(Sorted(f));
    QCOMPARE(Shown(f).size(), 100);
    QVERIFY(f.page->sortBar()->text().contains(QStringLiteral("could not be read again")));
    f.page->sortBy({});
    QVERIFY(!f.page->sortedShown());
    f.page->sortBy({SortKey::SIZE, false});
    QVERIFY(Sorted(f));
    QVERIFY(!f.page->sortedShown());
    QCOMPARE(f.page->sortBar()->text(), QStringLiteral("Smallest first: the FEXT record could not be read. Try again with Refresh."));
    QCOMPARE(f.page->tableView()->horizontalHeader()->sortIndicatorSection(), int(FextMessageModel::BLOCK_COLUMN));
    Shot(*f.page, "sorted-failed");
    // The failures that are left are used up.
    for (uint64_t errors = 0; errors != record.ReadErrors();) {
        errors = record.ReadErrors();
        record.readRows({});
    }
    f.page->sortBar()->refreshButton()->click();
    QVERIFY(Sorted(f));
    QVERIFY(f.page->sortedShown());
    QCOMPARE(Shown(f).size(), 100);
}

//! Rows that go while the history is read are not shown, nor another message that took their place in the index; and
//! the read ends although rows go again and again.
void FextSortTests::removalsWhileRead()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h < 2000; ++h) AddMessage(record, h, 0, std::string(size_t(h + 1), 'x'), uint32_t(h + 1));
    record.Show({{0, 1999}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    // The newest block is replaced by another with another message after the sorted list has met it.
    std::atomic<int> reads{0};
    QThread* const gui{QCoreApplication::instance()->thread()};
    std::atomic<bool> armed{true};
    record.BeforeRead([&](const VisibilityRef&) {
        if (QThread::currentThread() == gui || !armed || ++reads != 3) return;
        armed = false;
        record.RaiseRemovals();
        record.EraseRows({1999, 1999});
        AddMessage(record, 1999, 0, "the other block's message", 7000);
        // The oldest heights are trimmed as well.
        record.EraseRows({0, 9});
        record.Show({{10, 1999}}, 10);
    });
    f.page->sortBy({SortKey::SIZE, true});
    QVERIFY(Sorted(f));
    QVERIFY(!armed);
    const QStringList shown{Shown(f)};
    QVERIFY(!shown.contains(QString(2000, QLatin1Char('x')).left(shown[0].size())) || shown[0].size() < 2000);
    for (int row = 0; row < f.page->sortedModel()->rowCount(); ++row) {
        const FextRowData& data{*f.page->sortedModel()->rowDataAt(row)};
        QVERIFY(data.txid != Txid(2000));
        QVERIFY(data.height >= 10);
    }
    QVERIFY(f.page->sortBar()->text().contains(QStringLiteral("Part of the history is not on this computer.")));
    // Rows that go before every read: it gives up rather than read for ever, and says so.
    record.BeforeRead([&](const VisibilityRef&) {
        if (QThread::currentThread() != gui) record.RaiseRemovals();
    });
    f.page->sortBar()->refreshButton()->click();
    QVERIFY(Sorted(f));
    QVERIFY(f.page->sortBar()->text().contains(QStringLiteral("could not be read again")));
    record.BeforeRead(nullptr);
    record.Show({{10, 1999}}, 10);
    f.page->sortBar()->refreshButton()->click();
    QVERIFY(Sorted(f));
    QCOMPARE(Shown(f).size(), 1990);
}

//! The line above the list tells of every change of the index that the list does not follow: rows removed, payers
//! found, the index switched off.
void FextSortTests::listsInStepWithTheIndex()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h < 50; ++h) {
        TxBrief tx{Brief(uint32_t(h + 1), 1700000000)};
        if (h == 20) tx = CoinsToCome(tx);
        record.AddRow({h, 0}, Script("message " + std::to_string(h)), tx);
    }
    record.Show({{0, 49}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    const FextSortBar& bar{*f.page->sortBar()};
    f.page->sortBy({SortKey::FEE_RATE, true});
    QVERIFY(Sorted(f));
    QCOMPARE(bar.text(), QStringLiteral("Highest fee rate first: 50 messages."));
    // The payer and fee of a message were found.
    record.AddRow({20, 0}, Script("message 20"), Brief(21, 1700000000));
    record.Show({{0, 49}});
    NotifyCoinsFound(record, {20, 20});
    QVERIFY(WaitFor([&] { return bar.text().contains(QStringLiteral("have changed since")); }));
    bar.refreshButton()->click();
    QVERIFY(Sorted(f));
    QCOMPARE(bar.text(), QStringLiteral("Highest fee rate first: 50 messages."));
    // Older blocks that the index read now.
    record.Show({{0, 49}});
    RecordChange older{Change(RecordChange::ROWS_ADDED, {0, 5})};
    older.new_rows = 0;
    record.Notify(older);
    QVERIFY(WaitFor([&] { return bar.text().contains(QStringLiteral("have changed since")); }));
    bar.refreshButton()->click();
    QVERIFY(Sorted(f));
    // A block replaced.
    record.RaiseRemovals();
    record.EraseRows({49, 49});
    record.Show({{0, 48}});
    record.Notify(Change(RecordChange::ROWS_REMOVED, {0, -1}, {49, 49}));
    QVERIFY(WaitFor([&] { return bar.text().contains(QStringLiteral("have changed since")); }));
    // The message that went is not what chain order is read around.
    QCOMPARE(Shown(f).size(), 50);
    for (int row = 0; row < 50; ++row) {
        if (f.page->sortedModel()->rowDataAt(row)->txid == Txid(50)) Choose(*f.page, row);
    }
    QVERIFY(f.page->tableView()->currentIndex().isValid());
    f.page->sortBy({});
    QVERIFY(f.settle());
    QCOMPARE(f.messages().size(), 49);
    // Off: nothing is left to sort.
    f.page->sortBy({SortKey::SIZE, true});
    QVERIFY(Sorted(f));
    record.SetState(opreturn::State::OFF);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return bar.text().contains(QStringLiteral("have changed since")); }));
    bar.refreshButton()->click();
    QVERIFY(Sorted(f));
    QCOMPARE(Shown(f).size(), 0);
}

//! What the user does with a row acts on the row of the sorted list: its details, its copies, hiding, the payer's
//! messages.
void FextSortTests::actionsOnSortedRows()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h < 40; ++h) AddMessage(record, h, 0, "message " + std::string(size_t(40 - h), 'x'), uint32_t(h + 1));
    record.Show({{0, 39}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "m"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    f.page->sortBy({SortKey::SIZE, false});
    QVERIFY(Sorted(f));
    // Row 0 is the unconfirmed message, row 1 the newest of the chain.
    FextMessageActions& actions{*f.page->messageActions()};
    const auto entry = [&](const QString& text) -> QAction* {
        for (QAction* const action : actions.rowMenu()->actions()) {
            if (action->text() == text) return action;
        }
        return nullptr;
    };
    actions.prepareRowMenu(1);
    entry(QStringLiteral("Copy block height"))->trigger();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("39"));
    entry(QStringLiteral("Copy transaction ID"))->trigger();
    QCOMPARE(QApplication::clipboard()->text(), QString::fromStdString(Txid(40).GetHex()));
    actions.prepareRowMenu(3);
    entry(QStringLiteral("Copy text"))->trigger();
    QVERIFY(WaitFor([&] { return actions.copySettled(); }));
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("message xxx"));
    actions.prepareRowMenu(0);
    QVERIFY(!entry(QStringLiteral("Copy block height"))->isEnabled());
    actions.showDetails(5);
    QCOMPARE(actions.detailsWindows().size(), size_t(1));
    QCOMPARE(actions.detailsWindows()[0]->messageId().txid, Txid(36));
    actions.detailsWindows()[0]->close();
    // Enter on a row.
    Choose(*f.page, 7);
    f.page->tableView()->setFocus();
    QTest::keyClick(f.page->tableView(), Qt::Key_Return);
    QVERIFY(WaitFor([&] { return !actions.detailsWindows().empty() && actions.detailsWindows().back()->messageId().txid == Txid(34); }));
    actions.detailsWindows().back()->close();
    // The whole selection.
    FextTableView& view{*f.page->tableView()};
    view.selectionModel()->select(QItemSelection(view.model()->index(2, 0), view.model()->index(4, FextMessageModel::COLUMN_COUNT - 1)), QItemSelectionModel::ClearAndSelect);
    const QStringList before{Shown(f)};
    f.page->findChild<QAction*>(QStringLiteral("hideAction"))->trigger();
    QCOMPARE(Shown(f), before.mid(0, 2) + before.mid(5));
    // Only this payer's: found and sorted.
    QVERIFY(f.settle());
    Choose(*f.page, 6);
    const uint256 txid{f.page->sortedModel()->rowDataAt(6)->txid};
    f.page->findChild<QAction*>(QStringLiteral("paidByAction"))->trigger();
    QVERIFY(WaitFor([&] { return f.page->searching(); }));
    QVERIFY(Sorted(f));
    QCOMPARE(Shown(f).size(), 1);
    QCOMPARE(f.page->sortedModel()->rowDataAt(0)->txid, txid);
}

//! The chat cards, a jump and a message sent go to places of the chain: the list is in chain order again.
void FextSortTests::otherViewsAndJumps()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 4999);
    record.Show({{0, 4999}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    f.page->sortBy({SortKey::SIZE, false});
    QVERIFY(Sorted(f));
    Choose(*f.page, 9);
    const RowKey chosen{f.page->sortedModel()->itemKeyAt(9).key};
    f.page->showView(fext::ListView::CARDS);
    QVERIFY(!f.page->sortedShown() && f.page->sortBar()->isHidden());
    QVERIFY(f.settle());
    QCOMPARE(f.model().itemKeyAt(f.page->cardView()->currentIndex().row()).key, chosen);
    // Nothing sorts the cards.
    f.page->sortBy({SortKey::SIZE, false});
    QVERIFY(f.page->sortedModel()->order() == SortOrder{});
    f.page->showView(fext::ListView::TABLE);
    QVERIFY(f.settle());

    f.page->sortBy({SortKey::SIZE, true});
    QVERIFY(Sorted(f));
    f.page->searchBar()->setMode(FextSearchBar::Mode::BLOCK_OR_DATE);
    f.page->searchBar()->edit()->setText(QStringLiteral("2500"));
    QTest::keyClick(f.page->searchBar()->edit(), Qt::Key_Return);
    QVERIFY(!f.page->sortedShown());
    QVERIFY(f.settle());
    QCOMPARE(f.model().itemKeyAt(f.page->tableView()->currentIndex().row()).key, (RowKey{2500, 0}));
    // A second jump from a sorted list whose first read is not over.
    f.page->sortBy({SortKey::SIZE, true});
    f.page->searchBar()->edit()->setText(QStringLiteral("1200"));
    QTest::keyClick(f.page->searchBar()->edit(), Qt::Key_Return);
    QVERIFY(f.settle());
    QVERIFY(f.page->sortedModel()->order() == SortOrder{});
    QCOMPARE(f.model().itemKeyAt(f.page->tableView()->currentIndex().row()).key, (RowKey{1200, 0}));
}

//! The user sorts while a jump is on its way, and the sorted list is there first: the jump's answer then chooses no
//! message of it. A row number of the list in chain order is another message there, which Hide would take away.
void FextSortTests::jumpAnsweredWhileSorted()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 99);
    record.Show({{0, 99}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "waiting"));
    record.PutUnconfirmed(Unconfirmed(501, "waiting too"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());

    // Holds the thread that finds, and lets the one that sorts go on.
    struct Hold {
        std::mutex mutex;
        std::condition_variable changed;
        bool held{true};
        std::thread::id finder;
    };
    const auto hold = std::make_shared<Hold>();
    const auto finder = [&] {
        std::lock_guard<std::mutex> lock(hold->mutex);
        return hold->finder;
    };
    record.BeforeRead([hold](const opreturn::VisibilityRef&) {
        std::unique_lock<std::mutex> lock(hold->mutex);
        if (hold->finder == std::thread::id{}) hold->finder = std::this_thread::get_id();
        if (hold->finder == std::this_thread::get_id()) hold->changed.wait(lock, [&] { return !hold->held; });
    });
    const auto jump = [&](FextSearchBar::Mode mode, const QString& to) {
        f.page->searchBar()->setMode(mode);
        f.page->searchBar()->edit()->setText(to);
        QTest::keyClick(f.page->searchBar()->edit(), Qt::Key_Return);
    };
    // The rows at this block are read, and the next jump waits for that.
    jump(FextSearchBar::Mode::BLOCK_OR_DATE, QStringLiteral("50"));
    const bool reading{WaitFor([&] { return finder() != std::thread::id{}; })};
    jump(FextSearchBar::Mode::TRANSACTION, QString::fromStdString(Txid(501).GetHex()));
    f.page->sortBy({SortKey::SIZE, true});
    const bool sorted_first{WaitFor([&] { return f.page->sortedShown(); })};
    {
        std::lock_guard<std::mutex> lock(hold->mutex);
        hold->held = false;
    }
    hold->changed.notify_all();
    QVERIFY(reading && sorted_first);
    QVERIFY(finder() != std::this_thread::get_id());
    QTest::qWait(100);
    QVERIFY(f.settle());
    QVERIFY(f.page->sortedShown());
    QVERIFY(!f.page->tableView()->selectionModel()->hasSelection());
    QVERIFY(!f.page->tableView()->currentIndex().isValid());
}

//! A program that starts with the chat cards has the header's arrow as soon as it shows the table.
void FextSortTests::arrowAfterTheCards()
{
    QSettings().setValue(QStringLiteral("fext/view"), QStringLiteral("cards"));
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 9);
    record.Show({{0, 9}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    QVERIFY(f.page->view() == fext::ListView::CARDS);
    f.page->showView(fext::ListView::TABLE);
    QVERIFY(f.settle());
    const QHeaderView& header{*f.page->tableView()->horizontalHeader()};
    QVERIFY(header.isSortIndicatorShown());
    QCOMPARE(header.sortIndicatorSection(), int(FextMessageModel::BLOCK_COLUMN));
    f.page->sortBy({SortKey::SIZE, true});
    QVERIFY(Sorted(f));
    QVERIFY(header.isSortIndicatorShown());
    QCOMPARE(header.sortIndicatorSection(), int(FextMessageModel::SIZE_COLUMN));
}

//! The table keeps the user's columns through every change of its model, and what it stores says nothing of the order.
void FextSortTests::columnsKept()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 99);
    record.Show({{0, 99}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextTableView& view{*f.page->tableView()};
    QHeaderView& header{*view.horizontalHeader()};
    view.setColumnWidth(FextMessageModel::PAID_BY_COLUMN, 211);
    view.setColumnWidth(FextMessageModel::BLOCK_COLUMN, 131);
    header.moveSection(header.visualIndex(FextMessageModel::SIZE_COLUMN), 1);
    const auto columns = [&] {
        QStringList all;
        for (int i = 0; i < FextMessageModel::COLUMN_COUNT; ++i) {
            all << QStringLiteral("%1:%2:%3").arg(header.visualIndex(i)).arg(header.sectionSize(i)).arg(header.isSectionHidden(i));
        }
        return all;
    };
    // Too narrow for Size and Fee; Burned is hidden until the user shows it.
    QVERIFY(header.isSectionHidden(FextMessageModel::SIZE_COLUMN) && header.isSectionHidden(FextMessageModel::BURNED_COLUMN));
    const QStringList before{columns()};
    f.page->sortBy({SortKey::NEWEST, false});
    QVERIFY(Sorted(f));
    QCOMPARE(columns(), before);
    // The column that the table is sorted by shows, with its values, as long as it is.
    for (const auto& sorted : std::vector<std::pair<SortKey, int>>{{SortKey::SIZE, FextMessageModel::SIZE_COLUMN}, {SortKey::BURNED, FextMessageModel::BURNED_COLUMN}, {SortKey::FEE_RATE, FextMessageModel::FEE_RATE_COLUMN}}) {
        f.page->sortBy({sorted.first, true});
        QVERIFY(Sorted(f));
        for (const int column : {FextMessageModel::SIZE_COLUMN, FextMessageModel::BURNED_COLUMN, FextMessageModel::FEE_RATE_COLUMN}) {
            QCOMPARE(header.isSectionHidden(column), column != sorted.second);
        }
        QVERIFY(header.sectionSize(sorted.second) >= header.sectionSizeHint(sorted.second));
        QCOMPARE(header.sectionSize(FextMessageModel::PAID_BY_COLUMN), 211);
        QCOMPARE(view.horizontalScrollBar()->maximum(), 0);
        QVERIFY(header.sectionSize(FextMessageModel::MESSAGE_COLUMN) > 200);
    }
    f.page->sortBy({});
    QCOMPARE(columns(), before);
    f.page->sortBy({SortKey::BURNED, true});
    QVERIFY(Sorted(f));
    // Closed while sorted: the next page has the columns, in chain order.
    f.mirror.reset();
    f.page.reset();
    FextPage again;
    again.resize(1000, 680);
    again.show();
    again.attachRecord(f.record);
    QVERIFY(WaitFor([&] { return again.messageModel()->rowCount() == 100 && again.messageModel()->settled(); }));
    QHeaderView& next{*again.tableView()->horizontalHeader()};
    QCOMPARE(next.sortIndicatorSection(), int(FextMessageModel::BLOCK_COLUMN));
    QCOMPARE(next.sortIndicatorOrder(), Qt::AscendingOrder);
    QVERIFY(!again.sortedShown());
    QVERIFY(next.isSectionHidden(FextMessageModel::BURNED_COLUMN));
    QCOMPARE(next.sectionSize(FextMessageModel::BLOCK_COLUMN), 131);
    QCOMPARE(next.visualIndex(FextMessageModel::SIZE_COLUMN), 1);
}

//! The history is read on a thread of the list's own: the GUI thread, the list in chain order and the windows of a
//! message go on meanwhile.
void FextSortTests::readsOffTheGuiThread()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 9999);
    record.Show({{0, 9999}});
    ReadGate gate(record);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    f.page->sortBy({SortKey::PAID_BY, false});
    QVERIFY(Sorted(f));
    QCOMPARE(f.page->sortedModel()->rowCount(), 10000);
    f.page->tableView()->verticalScrollBar()->setValue(f.page->tableView()->verticalScrollBar()->maximum());
    Grab(*f.page);
    QCOMPARE(gate.on_gui.load(), 0);
}

//! The page goes, and the program quits, while the list is read: nothing waits for the read and nothing comes after.
void FextSortTests::pageGoesWhileItReads()
{
    for (const bool shut_down_first : {false, true}) {
        PageFixture f(false);
        FakeRecord& record{*f.record};
        AddMessageRun(record, 0, 99);
        record.Show({{0, 99}});
        ReadGate gate(record);
        f.page->attachRecord(f.record);
        QVERIFY(f.settle());
        gate.Hold();
        f.page->sortBy({SortKey::SIZE, true});
        QVERIFY(WaitFor([&] { return gate.waiting.load() > 0; }));
        if (shut_down_first) {
            f.page->shutdown();
            QVERIFY(!f.page->sortedShown());
            f.page->sortBy({SortKey::SIZE, true});
            QVERIFY(!f.page->sortedModel()->state().reading);
        }
        f.mirror.reset();
        f.page.reset();
        gate.Release();
        QTest::qWait(20);
        QVERIFY(WaitFor([&] { return f.record.use_count() == 1; }));
    }
}

//! A history of 200,000 messages is sorted in steps that can be stopped, and its rows take the memory of the bound
//! only. With FEXT_MEASURE set, prints how long it took.
void FextSortTests::largeHistorySorted()
{
    auto record = std::make_shared<SyntheticRecord>(200000);
    QSettings().remove(QStringLiteral("fext"));
    QSettings().setValue(QStringLiteral("fext/introShown"), true);
    FextPage page;
    page.resize(1000, 680);
    page.show();
    page.attachRecord(record);
    QElapsedTimer timer;
    timer.start();
    page.sortBy({SortKey::SIZE, true});
    QVERIFY(WaitFor([&] { return !page.sortedModel()->state().reading; }, 60000));
    QVERIFY(page.sortedShown());
    QCOMPARE(page.sortedModel()->rowCount(), int(fext::SORTED_ROWS));
    if (qEnvironmentVariableIsSet("FEXT_MEASURE")) fprintf(stderr, "sorted 200,000 messages in %lld ms\n", static_cast<long long>(timer.elapsed()));
    page.shutdown();
}
