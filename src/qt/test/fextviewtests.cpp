// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/test/fextviewtests.h>

#include <crypto/common.h>
#include <fext/log.h>
#include <interfaces/handler.h>
#include <opreturn/script.h>
#include <qt/fext/displaytext.h>
#include <qt/fext/fextbanner.h>
#include <qt/fext/fextloader.h>
#include <qt/fext/fextmessageactions.h>
#include <qt/fext/fextmessagedetails.h>
#include <qt/fext/fextmessagedialog.h>
#include <qt/fext/fextmessageexport.h>
#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fextpage.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/fexttableview.h>
#include <qt/fext/fexttextview.h>
#include <qt/fext/fexttransactiondialog.h>
#include <qt/fext/fextworker.h>
#include <qt/fext/safeconnect.h>
#include <qt/guiutil.h>
#include <qt/test/fexttestutil.h>
#include <script/standard.h>
#include <test/util/opreturn.h>
#include <test/util/setup_common.h>
#include <tinyformat.h>
#include <util/strencodings.h>

#include <algorithm>
#include <cstdlib>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <QAbstractButton>
#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFont>
#include <QHeaderView>
#include <QImage>
#include <QItemSelection>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QPalette>
#include <QPointer>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollBar>
#include <QSettings>
#include <QSignalSpy>
#include <QTabWidget>
#include <QTableView>
#include <QTemporaryDir>
#include <QThread>
#include <QTest>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTimer>

using namespace fexttest;
using opreturn::FailReason;
using opreturn::GapReason;
using opreturn::MempoolRemovalReason;
using opreturn::RecordChange;
using opreturn::State;
using Column = FextMessageModel::Column;

namespace {

QString Num(int64_t n)
{
    return QLocale().toString(qlonglong(n));
}

//! "message <h>" for heights from..to, each the only row of its block, with transaction h + 1.
void AddMessages(FakeRecord& record, int32_t from, int32_t to)
{
    for (int32_t h = from; h <= to; ++h) AddMessage(record, h, 0, strprintf("message %d", h), uint32_t(h + 1));
}

QStringList MessageTexts(int32_t from, int32_t to)
{
    QStringList texts;
    for (int32_t h = from; h <= to; ++h) texts << QString("message %1").arg(h);
    return texts;
}

QString Cell(const FextMessageModel& model, int row, int column, int role = Qt::DisplayRole)
{
    return model.index(row, column).data(role).toString();
}

//! The banner of the page with this accessible name.
FextBanner* Banner(FextPage& page, const QString& name)
{
    for (FextBanner* banner : page.findChildren<FextBanner*>()) {
        if (banner->accessibleName() == name) return banner;
    }
    return nullptr;
}

bool Shown(FextPage& page, const QString& name)
{
    FextBanner* const banner{Banner(page, name)};
    return banner && banner->isVisibleTo(&page);
}

const QString OPENING{"Opening the FEXT record"};
const QString FAILED{"The FEXT record has stopped"};
const QString CATCHING_UP{"The node is still catching up"};

//! While it lives, clicks the button with this text (or Cancel, for an empty text) of every message box that shows,
//! and keeps the boxes' texts.
class BoxClicker
{
public:
    //! With `shot`, a picture of the box is taken by that name (Shot) before it is answered.
    explicit BoxClicker(const QString& button, const QString& shot = {})
    {
        QObject::connect(&m_timer, &QTimer::timeout, [this, button, shot] {
            for (QWidget* widget : QApplication::topLevelWidgets()) {
                QMessageBox* const box{qobject_cast<QMessageBox*>(widget)};
                if (!box || !box->isVisible()) continue;
                if (!shot.isEmpty()) Shot(*box, shot);
                texts << box->text();
                formats << box->textFormat();
                for (QAbstractButton* candidate : box->buttons()) {
                    if (button.isEmpty() ? box->buttonRole(candidate) == QMessageBox::RejectRole : candidate->text() == button) {
                        candidate->click();
                        return;
                    }
                }
            }
        });
        m_timer.start(10);
    }
    QStringList texts;
    QList<Qt::TextFormat> formats;

private:
    QTimer m_timer;
};

//! The guard place that the test hook makes throw once; -1: none.
std::atomic<int> g_throw_at{-1};

void ThrowOnce(fext::GuardPlace place)
{
    int expected{int(place)};
    if (g_throw_at.compare_exchange_strong(expected, -1)) throw std::runtime_error("a test makes this place throw");
}

//! The rows on the screen, first and last.
std::pair<int, int> Screen(const FextTableView& view)
{
    const int first{view.rowAt(0)};
    int last{view.rowAt(view.viewport()->height() - 1)};
    if (first >= 0 && last < 0) last = view.model()->rowCount() - 1;
    return {first, last};
}

//! Whether every message row on the screen shows its text, not a placeholder.
bool ScreenRead(const FextTableView& view)
{
    const std::pair<int, int> screen{Screen(view)};
    if (screen.first < 0) return false;
    for (int row = screen.first; row <= screen.second; ++row) {
        const QModelIndex cell{view.model()->index(row, Column::MESSAGE_COLUMN)};
        if (cell.data().toString() == QString(QChar(0x2026))) return false;
    }
    return true;
}

/**
 * How often a message shows: as the confirmed row with this key, or as an unconfirmed row of this transaction.
 * Rows are told apart by their key and transaction, not by their cells, which may not be read yet.
 */
int TimesShown(const FextMessageModel& model, int32_t height, uint32_t n, const uint256& txid)
{
    const opreturn::RowKey key{height, n};
    const QString hex{fext::TxidText(txid)};
    int shown{0};
    for (int row = 0; row < model.rowCount(); ++row) {
        const QModelIndex cell{model.index(row, 0)};
        const FextItemKey item{cell.data(FextMessageModel::KeyRole).value<FextItemKey>()};
        if (item.kind == FextMessageModel::RowKind::MESSAGE && item.key == key) ++shown;
        if (item.kind == FextMessageModel::RowKind::UNCONFIRMED && item.txid == txid) ++shown;
    }
    return shown;
}

//! Records the least and the most times a message shows after each change of the window, from now on.
class ShownWatch
{
public:
    ShownWatch(FextMessageModel& model, int32_t height, uint32_t n, const uint256& txid)
    {
        m_connection = QObject::connect(&model, &FextMessageModel::windowChanged, [this, &model, height, n, txid] {
            const int shown{TimesShown(model, height, n, txid)};
            least = std::min(least, shown);
            most = std::max(most, shown);
        });
    }
    ~ShownWatch() { QObject::disconnect(m_connection); }
    int least{1000};
    int most{0};

private:
    QMetaObject::Connection m_connection;
};

} // namespace

void FextViewTests::init()
{
    // Each case starts with no Qt message recorded and every place of the log free to write its lines.
    m_recorder = std::make_unique<fexttest::QtMessageRecorder>();
    fext::ResetLogCountsForTest();
}

void FextViewTests::cleanup()
{
    const QStringList messages{m_recorder->unexpected()};
    m_recorder.reset();
    QVERIFY2(messages.isEmpty(), qPrintable("Qt complained: " + messages.join(" | ")));
}

void FextViewTests::initTestCase()
{
    // A pixel test that draws no text would pass without testing anything.
    QVERIFY2(FontsDrawText(), "no font draws text: the platform needs fonts (minimal:enable_fonts or offscreen)");
    // Numbers are written as in English, so that the expected texts are fixed.
    QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
}

void FextViewTests::cleanupTestCase()
{
    QLocale::setDefault(QLocale::system());
    fext::GuardTestHookRef() = nullptr;
}

//! The list shows the messages in chain order, the newest at the bottom of the screen, with a gap row of the
//! history's own text wherever the index has no data: for each reason of a gap, and for the heights removed below
//! the floor. Each gap row spans every column.
void FextViewTests::newestLastWithGapRows()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessage(record, 10, 0, "ten", 10);
    AddMessage(record, 11, 0, "eleven a", 11);
    AddMessage(record, 11, 1, "eleven b", 12);
    AddMessage(record, 20, 0, "twenty", 20);
    AddMessage(record, 30, 0, "thirty", 30);
    record.SetGapReason({12, 19}, GapReason::PRUNED);
    record.SetGapReason({21, 25}, GapReason::UNREADABLE);
    record.SetGapReason({26, 29}, GapReason::SKIPPED);
    record.Show({{10, 11}, {20, 20}, {30, 30}});
    f.page->attachRecord(f.record);
    const QString unreadable{"History missing: blocks 21 to 25 (could not be read; tried again at the next start)"};
    const QString skipped{"History not read in this session: blocks 26 to 29 (tried again at the next start)"};
    QCOMPARE(f.messages(), (QStringList{"History not read yet: blocks 0 to 9", "ten", "eleven a", "eleven b",
                                        "History missing: blocks 12 to 19 (pruned before FEXT read them)", "twenty", unreadable, skipped, "thirty"}));
    QCOMPARE(f.kinds(), QString{"GMMMGMGGM"});
    FextTableView& view{*f.page->tableView()};
    for (int row = 0; row < f.model().rowCount(); ++row) {
        const bool gap{f.kinds()[row] == 'G'};
        QCOMPARE(view.columnSpan(row, 0), gap ? int(Column::COLUMN_COUNT) : 1);
        QCOMPARE(f.model().index(row, gap ? 0 : int(Column::MESSAGE_COLUMN)).data(FextMessageModel::ProgramTextRole).toBool(), gap);
    }
    QVERIFY(WaitFor([&] { return view.verticalScrollBar()->value() == view.verticalScrollBar()->maximum(); }));
    // The other cells of a message.
    const FextMessageModel& model{f.model()};
    QCOMPARE(Cell(model, 1, Column::TIME_COLUMN), GUIUtil::dateTimeStr(1700000010));
    QCOMPARE(Cell(model, 1, Column::BLOCK_COLUMN), QString{"10"});
    QCOMPARE(Cell(model, 1, Column::SIZE_COLUMN), QString{"3 B"});
    QCOMPARE(Cell(model, 1, Column::FEE_RATE_COLUMN), QString{"5.0"});
    QCOMPARE(Cell(model, 1, Column::OUTPUT_COLUMN), QString{"0"});
    QCOMPARE(Cell(model, 1, Column::STATE_COLUMN, Qt::AccessibleTextRole), QString{"confirmed"});
    const QString payer{Cell(model, 1, Column::PAID_BY_COLUMN, FextMessageModel::PaidByRole)};
    QVERIFY2(payer.size() > 25, qPrintable(payer));
    // As long or as short as the page's width and font leave room for (columnsMakeRoomForTheMessage pins which).
    const int head{model.shortPayers() ? FextMessageModel::SHORT_PAYER_HEAD : FextMessageModel::PAYER_HEAD};
    const int tail{model.shortPayers() ? FextMessageModel::SHORT_PAYER_TAIL : FextMessageModel::PAYER_TAIL};
    QCOMPARE(Cell(model, 1, Column::PAID_BY_COLUMN), payer.left(head) + QChar(0x2026) + payer.right(tail));
    QCOMPARE(Cell(model, 1, Column::TRANSACTION_COLUMN), Cell(model, 1, 0, FextMessageModel::TxidRole).left(16) + QChar(0x2026));
    Shot(*f.page, "gap-rows-of-each-reason");

    // The size limit removes the oldest heights: below the floor the history is gone.
    record.RaiseRemovals();
    record.EraseRows({0, 19});
    record.Show({{20, 20}, {30, 30}}, 20);
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::STATUS, {0, -1}, {10, 19}));
    QCOMPARE(f.messages(), (QStringList{"History missing: blocks 0 to 19 (removed to stay under the size limit)", "twenty", unreadable, skipped, "thirty"}));
    Shot(*f.page, "trimmed-history");
}

//! The window of the list grows at both ends: older rows come in at the top while the screen nears it, without
//! moving the rows on the screen; new blocks append at the bottom while the screen follows it; and past its cap
//! the window drops the end far from the screen, which is read again when the screen comes back to it.
void FextViewTests::windowGrowsBothEnds()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    const int32_t n{6000};
    AddMessages(record, 0, n - 1);
    record.Show({{0, n - 1}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextTableView& view{*f.page->tableView()};
    QScrollBar& bar{*view.verticalScrollBar()};
    // Only the newest end is read at first.
    QCOMPARE(f.model().rowCount(), int(fext::GROW_KEYS));
    QCOMPARE(bar.value(), bar.maximum());

    // The screen at the top of the window: older rows are read in above it, and the rows on the screen stay put.
    bar.setValue(0);
    const auto key_at = [&](int row) { return f.model().index(row, 0).data(FextMessageModel::KeyRole).value<FextItemKey>().key; };
    const int top_row{view.rowAt(0)};
    const opreturn::RowKey top_key{key_at(top_row)};
    const int top_y{view.rowViewportPosition(top_row)};
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), 2 * int(fext::GROW_KEYS));
    QVERIFY(key_at(view.rowAt(0)) == top_key);
    QCOMPARE(view.rowViewportPosition(view.rowAt(0)), top_y);

    // At the bottom, a new block's message is appended and the screen keeps showing the bottom.
    bar.setValue(bar.maximum());
    QVERIFY(f.settle());
    AddMessage(record, n, 0, "message 6000", n + 1);
    record.Show({{0, n}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {n, n}));
    QVERIFY(f.settle());
    QCOMPARE(Cell(f.model(), f.model().rowCount() - 1, Column::MESSAGE_COLUMN), QString{"message 6000"});
    QVERIFY(WaitFor([&] { return bar.value() == bar.maximum(); }));

    // A window of at most 5,000 entries: reading the oldest rows drops 2,000 of the newest, far from the screen.
    f.model().setWindowCapForTest(5000, 2000);
    bar.setValue(0);
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), 4001);
    QVERIFY(!f.model().reachesNewestEnd());
    QCOMPARE(f.messages().first(), QString{"message 0"});
    QCOMPARE(f.messages().last(), QString{"message 4000"});
    // Back at the bottom, the newest rows are read again and the oldest go.
    bar.setValue(bar.maximum());
    QVERIFY(WaitFor([&] {
        bar.setValue(bar.maximum());
        return f.model().reachesNewestEnd() && f.model().settled();
    }));
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), 4001);
    QCOMPARE(f.messages().first(), QString{"message 2000"});
    QCOMPARE(f.messages().last(), QString{"message 6000"});
}

//! Rows removed from the index go from the list, exactly those of the heights removed, and the heights are read
//! again: at the newest end after a reorganisation, and in the middle when a height is written again, with more rows
//! or with fewer. Rows also go when a snapshot no longer shows them, before the index's notification arrives.
void FextViewTests::removalsByRange()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 20);
    record.Show({{0, 20}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), MessageTexts(0, 20));

    // Three blocks leave the chain; two others take their place.
    record.RaiseRemovals();
    record.EraseRows({18, 20});
    AddMessage(record, 18, 0, "other 18", 118);
    AddMessage(record, 19, 0, "other 19", 119);
    record.Show({{0, 19}});
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {18, 19}, {18, 20}));
    QCOMPARE(f.messages(), (MessageTexts(0, 17) + QStringList{"other 18", "other 19"}));

    // A height in the middle is written again, now with two rows.
    record.RaiseRemovals();
    record.EraseRows({5, 5});
    AddMessage(record, 5, 0, "five again", 105);
    AddMessage(record, 5, 1, "five, second", 106);
    record.Show({{0, 19}});
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED, {5, 5}, {5, 5}));
    QCOMPARE(f.messages(), (MessageTexts(0, 4) + QStringList{"five again", "five, second"} + MessageTexts(6, 17) + QStringList{"other 18", "other 19"}));

    // In a window of more rows than a refresh reads again at its newest end, each of the two ways rows leave does
    // its part alone.
    PageFixture g(false);
    FakeRecord& large{*g.record};
    AddMessages(large, 0, 399);
    AddMessage(large, 5, 1, "five, second", 1005);
    large.Show({{0, 399}});
    large.SetMempool(true);
    g.page->attachRecord(g.record);
    QCOMPARE(g.messages(), (MessageTexts(0, 5) + QStringList{"five, second"} + MessageTexts(6, 399)));
    // A height far below the newest rows is written again with one row fewer: by the removed range, the row that is
    // gone goes, though its height is still shown.
    large.RaiseRemovals();
    large.EraseRows({5, 5});
    AddMessage(large, 5, 0, "five once", 1006);
    large.Show({{0, 399}});
    large.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED, {5, 5}, {5, 5}));
    QCOMPARE(g.messages(), (MessageTexts(0, 4) + QStringList{"five once"} + MessageTexts(6, 399)));
    // The size limit removes the oldest heights, and the unconfirmed list is heard before the index's notification:
    // by the snapshot, whose removal counter moved, the rows it no longer shows go at once.
    large.RaiseRemovals();
    large.EraseRows({0, 9});
    large.Show({{10, 399}}, 10);
    large.PublishMempool();
    const QStringList trimmed{QStringList{"History missing: blocks 0 to 9 (removed to stay under the size limit)"} + MessageTexts(10, 399)};
    QCOMPARE(g.messages(), trimmed);
    large.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::STATUS, {0, -1}, {0, 9}));
    QCOMPARE(g.messages(), trimmed);
}

//! When the index reads heights a gap row stood for, their messages take the gap row's place: in the middle of the
//! list, and at its top, where the oldest messages appear under what is still missing.
void FextViewTests::gapRowsFilledInPlace()
{
    {
        PageFixture f(false);
        FakeRecord& record{*f.record};
        AddMessages(record, 0, 19);
        record.Show({{0, 4}, {15, 19}});
        f.page->attachRecord(f.record);
        QCOMPARE(f.messages(), (MessageTexts(0, 4) + QStringList{"History not read yet: blocks 5 to 14"} + MessageTexts(15, 19)));
        record.Show({{0, 19}});
        record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 14}));
        QCOMPARE(f.messages(), MessageTexts(0, 19));
        QCOMPARE(f.kinds(), QString(20, 'M'));
    }
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 19);
    record.Show({{10, 19}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), (QStringList{"History not read yet: blocks 0 to 9"} + MessageTexts(10, 19)));
    Shot(*f.page, "history-not-read-yet");
    record.Show({{5, 19}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 9}));
    QCOMPARE(f.messages(), (QStringList{"History not read yet: blocks 0 to 4"} + MessageTexts(5, 19)));
    record.Show({{0, 19}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {0, 4}));
    QCOMPARE(f.messages(), MessageTexts(0, 19));
}

//! A row whose cells are not read yet shows a placeholder; when its page of rows arrives, one dataChanged covers it.
void FextViewTests::placeholdersThenData()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 999);
    record.Show({{0, 999}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextTableView& view{*f.page->tableView()};
    std::atomic<bool> hold{true};
    record.BeforeRead([&hold](const opreturn::VisibilityRef&) {
        while (hold) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    });
    // The top of the list, whose cells were never read (a refresh reads those of the newest rows only); the reads
    // are held.
    view.scrollToTop();
    QVERIFY(WaitFor([&] { return Cell(f.model(), Screen(view).second, Column::MESSAGE_COLUMN) == QString(QChar(0x2026)); }));
    QVERIFY(f.model().index(Screen(view).second, Column::MESSAGE_COLUMN).data(FextMessageModel::ProgramTextRole).toBool());
    Shot(*f.page, "placeholders");
    const std::pair<int, int> screen{Screen(view)};
    QSignalSpy changed(&f.model(), &QAbstractItemModel::dataChanged);
    hold = false;
    QVERIFY(f.settle());
    bool covered{false};
    for (const QList<QVariant>& signal : changed) {
        const QModelIndex first{signal.at(0).value<QModelIndex>()};
        const QModelIndex last{signal.at(1).value<QModelIndex>()};
        if (first.row() <= screen.first && last.row() >= screen.second) covered = true;
    }
    QVERIFY(covered);
    QCOMPARE(changed.size(), 1);
    QVERIFY(ScreenRead(view));
}

//! The unconfirmed messages of the list follow the newest confirmed one, in the order the list saw them, with
//! "unconfirmed" for a block and the time this node first saw them; a fee found later shows; one that leaves the
//! list goes; with the list off, none is shown.
void FextViewTests::unconfirmedAfterConfirmed()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 2);
    record.Show({{0, 2}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "first unconfirmed"));
    record.PutUnconfirmed(Unconfirmed(501, "second unconfirmed"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), (MessageTexts(0, 2) + QStringList{"first unconfirmed", "second unconfirmed"}));
    QCOMPARE(f.kinds(), QString{"MMMUU"});
    const FextMessageModel& model{f.model()};
    QCOMPARE(Cell(model, 3, Column::BLOCK_COLUMN), QString{"unconfirmed"});
    QCOMPARE(Cell(model, 3, Column::TIME_COLUMN), GUIUtil::dateTimeStr(1800000000));
    QCOMPARE(Cell(model, 3, Column::PAID_BY_COLUMN), QString{"looking up…"});
    QCOMPARE(Cell(model, 3, Column::FEE_RATE_COLUMN), QString(QChar(0x2013)));
    QCOMPARE(Cell(model, 3, Column::STATE_COLUMN, Qt::AccessibleTextRole), QString{"unconfirmed"});
    Shot(*f.page, "unconfirmed-rows");

    opreturn::MempoolEntry known{Unconfirmed(500, "first unconfirmed")};
    known.tx.fee = 1000;
    known.tx.paid_by_kind = opreturn::PaidByKind::SCRIPT;
    known.tx.paid_by = Brief(500, 0).paid_by;
    record.PutUnconfirmed(known);
    record.PublishMempool();
    QVERIFY(WaitFor([&] { return Cell(model, 3, Column::FEE_RATE_COLUMN) == "5.0"; }));
    QVERIFY(Cell(model, 3, Column::PAID_BY_COLUMN).contains(QChar(0x2026)));

    record.RemoveUnconfirmed(Txid(501), MempoolRemovalReason::REPLACED);
    record.PublishMempool();
    QVERIFY(WaitFor([&] { return f.kinds() == "MMMU"; }));
    record.SetMempool(false);
    QVERIFY(WaitFor([&] { return f.kinds() == "MMM"; }));
}

//! A message moves from the unconfirmed rows to the confirmed ones without showing twice or going missing: while
//! its block is being written, when the index shows the block before the list lets it go, and when the list is
//! one step behind. The one case where it may go missing for a while is a block the index has not written when the
//! list gives up waiting for it.
void FextViewTests::handOverShownOnce()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 4);
    record.Show({{0, 4}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(77, "hand over"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    const auto times = [&f](const QString& text) { return int(f.messages().count(text)); };
    QCOMPARE(times("hand over"), 1);
    QCOMPARE(f.kinds(), QString{"MMMMMU"});

    // A block holds it, which the index has not written yet.
    opreturn::MempoolEntry confirming{Unconfirmed(77, "hand over")};
    confirming.confirming = true;
    confirming.confirming_height = 5;
    confirming.confirming_hash = BlockId(5);
    record.PutUnconfirmed(confirming);
    record.PublishMempool();
    QVERIFY(WaitFor([&] { return Cell(f.model(), 5, Column::STATE_COLUMN, Qt::AccessibleTextRole) == "confirming"; }));
    QCOMPARE(times("hand over"), 1);
    Shot(*f.page, "confirming");

    // The index shows the block: the message is a confirmed row, and the list still holds it.
    record.AddRow({5, 0}, Script("hand over"), Brief(77, 1700000005));
    record.SetBlock(5, BlockId(5), 1700000005);
    record.Show({{0, 5}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}));
    QCOMPARE(times("hand over"), 1);
    QCOMPARE(f.kinds(), QString{"MMMMMM"});
    // Then the list lets it go.
    record.RemoveUnconfirmed(Txid(77), MempoolRemovalReason::CONFIRMED, BlockId(5));
    record.PublishMempool();
    QCOMPARE(times("hand over"), 1);
    QCOMPARE(f.kinds(), QString{"MMMMMM"});

    // The list one step behind: the index shows block 6 while the list holds its transaction, not even confirming.
    record.PutUnconfirmed(Unconfirmed(78, "late"));
    record.PublishMempool();
    QCOMPARE(times("late"), 1);
    record.AddRow({6, 0}, Script("late"), Brief(78, 1700000006));
    record.Show({{0, 6}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {6, 6}));
    QCOMPARE(times("late"), 1);
    QCOMPARE(f.kinds(), QString{"MMMMMMM"});

    // Mined, and the index does not write the block in time: the list lets it go as MINED, and the message is in
    // neither list until the index writes it.
    opreturn::MempoolEntry mined{Unconfirmed(79, "mined")};
    mined.confirming = true;
    mined.confirming_height = 7;
    mined.confirming_hash = BlockId(7);
    record.PutUnconfirmed(mined);
    record.PublishMempool();
    QCOMPARE(times("mined"), 1);
    record.RemoveUnconfirmed(Txid(79), MempoolRemovalReason::MINED, BlockId(7));
    record.PublishMempool();
    QCOMPARE(times("mined"), 0);
}

//! The loader looks at the unconfirmed list first and at the index second. When the index writes a block with an
//! unconfirmed message and the list lets the message go between those two looks, the list still shows the message
//! once, at every step: the list's older snapshot still holds it and the index's newer one shows its block. (Looked
//! at the other way round, the message would show nowhere for a moment: the index's older snapshot lacks the block,
//! and the list's newer one the transaction.)
void FextViewTests::handOverBetweenTheTwoLooks()
{
    const auto fake = std::make_shared<FakeRecord>();
    const auto hooked = std::make_shared<HookedRecord>(fake);
    AddMessages(*fake, 0, 4);
    fake->Show({{0, 4}});
    fake->SetMempool(true);
    fake->PutUnconfirmed(Unconfirmed(77, "between"));
    fake->PublishMempool();
    PageFixture f(false);
    f.page->attachRecord(hooked);
    QVERIFY(f.settle());
    QCOMPARE(TimesShown(f.model(), 5, 0, Txid(77)), 1);
    // After each change of the window, the message shows exactly once.
    ShownWatch watch{f.model(), 5, 0, Txid(77)};
    hooked->BetweenTheLooks([&fake] {
        fake->AddRow({5, 0}, Script("between"), Brief(77, 1700000005));
        fake->SetBlock(5, BlockId(5), 1700000005);
        fake->Show({{0, 5}});
        fake->RemoveUnconfirmed(Txid(77), MempoolRemovalReason::CONFIRMED, BlockId(5));
        fake->PublishMempool();
    });
    fake->Notify(Change(RecordChange::STATUS));
    QVERIFY(f.settle());
    QCOMPARE(f.messages().count("between"), 1);
    QCOMPARE(f.kinds(), QString{"MMMMMM"});
    QCOMPARE(watch.least, 1);
    QCOMPARE(watch.most, 1);
}

//! A block that leaves the chain can return its messages to the unconfirmed list. In either order of the index's
//! and the list's steps, the message ends up shown once, as unconfirmed; in between it may show in neither list or,
//! for one snapshot of the list, nowhere twice.
void FextViewTests::reorganisationReturnsMessage()
{
    for (const bool record_first : {true, false}) {
        PageFixture f(false);
        FakeRecord& record{*f.record};
        AddMessages(record, 0, 4);
        record.AddRow({5, 0}, Script("returning"), Brief(90, 1700000005));
        record.Show({{0, 5}});
        record.SetMempool(true);
        f.page->attachRecord(f.record);
        QCOMPARE(f.messages().count("returning"), 1);
        const auto record_step = [&] {
            record.RaiseRemovals();
            record.EraseRows({5, 5});
            record.Show({{0, 4}});
            record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::STATUS, {0, -1}, {5, 5}));
        };
        const auto list_step = [&] {
            record.PutUnconfirmed(Unconfirmed(90, "returning"));
            record.PublishMempool();
        };
        if (record_first) {
            record_step();
            QVERIFY(f.messages().count("returning") <= 1);
            list_step();
        } else {
            list_step();
            QCOMPARE(f.messages().count("returning"), 1);
            record_step();
        }
        QCOMPARE(f.messages().count("returning"), 1);
        QCOMPARE(f.kinds(), QString{"MMMMMU"});
    }
}

//! The tip block is replaced by another at the same height, which returns its message to the unconfirmed list, and
//! the list's notification is handled before the index's. The rows of the newest heights are read again once rows
//! were removed, and painted again: the replaced block's message shows once, as unconfirmed, and never beside a
//! stale cell of its old block, which has the same key as the new block's row; the new block's message shows once.
void FextViewTests::tipReplacedListHeardFirst()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 4);
    record.AddRow({5, 0}, Script("returning"), Brief(90, 1700000005));
    record.Show({{0, 5}});
    record.SetMempool(true);
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages().count("returning"), 1);
    // The index replaces block 5 and publishes its snapshot; its notification is still on its way.
    record.RaiseRemovals();
    record.EraseRows({5, 5});
    record.AddRow({5, 0}, Script("replacing"), Brief(91, 1700000105));
    record.SetBlock(5, BlockId(1005), 1700000105);
    record.Show({{0, 5}});
    // The list takes the old block's transaction back, and is heard first.
    QSignalSpy changed{&f.model(), &QAbstractItemModel::dataChanged};
    record.PutUnconfirmed(Unconfirmed(90, "returning"));
    record.PublishMempool();
    QStringList texts{f.messages()};
    QCOMPARE(texts.count("returning"), 1);
    QCOMPARE(texts.count("replacing"), 1);
    QCOMPARE(f.kinds(), QString{"MMMMMMU"});
    QVERIFY(std::any_of(changed.begin(), changed.end(), [](const QList<QVariant>& signal) {
        return signal.at(0).toModelIndex().row() <= 5 && signal.at(1).toModelIndex().row() >= 5;
    }));
    // Then the index's notification.
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}, {5, 5}));
    texts = f.messages();
    QCOMPARE(texts.count("returning"), 1);
    QCOMPARE(texts.count("replacing"), 1);
    QCOMPARE(f.kinds(), QString{"MMMMMMU"});
}

//! A block the index read late, into a gap below its tip, holds a transaction the unconfirmed list was waiting on;
//! the list lets it go, and its notification is handled before the index's. The refresh that the list's
//! notification asks for reads the heights of the gap row the index now shows, so the message is shown once at
//! every step: unconfirmed, then confirmed.
void FextViewTests::confirmedThroughAHole()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 4);
    AddMessage(record, 6, 0, "message 6", 7);
    record.Show({{0, 4}, {6, 6}});
    record.SetMempool(true);
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), (MessageTexts(0, 4) + QStringList{"History not read yet: blocks 5 to 5", "message 6"}));
    opreturn::MempoolEntry entry{Unconfirmed(55, "through a hole")};
    entry.confirming = true;
    entry.confirming_height = 5;
    entry.confirming_hash = BlockId(5);
    record.PutUnconfirmed(entry);
    record.PublishMempool();
    QVERIFY(f.settle());
    QCOMPARE(TimesShown(f.model(), 5, 0, Txid(55)), 1);
    ShownWatch watch{f.model(), 5, 0, Txid(55)};
    // The index reads block 5; the list lets the transaction go and says so before the index does.
    record.AddRow({5, 0}, Script("through a hole"), Brief(55, 1700000005));
    record.SetBlock(5, BlockId(5), 1700000005);
    record.Show({{0, 6}});
    record.RemoveUnconfirmed(Txid(55), MempoolRemovalReason::CONFIRMED, BlockId(5));
    record.PublishMempool();
    QVERIFY(f.settle());
    QCOMPARE(TimesShown(f.model(), 5, 0, Txid(55)), 1);
    QCOMPARE(f.kinds(), QString{"MMMMMMM"});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}));
    QVERIFY(f.settle());
    QCOMPARE(f.messages(), (MessageTexts(0, 4) + QStringList{"through a hole", "message 6"}));
    QCOMPARE(watch.least, 1);
    QCOMPARE(watch.most, 1);
}

//! The index writes a block before the unconfirmed list hears that a block holds one of its transactions: the
//! list then marks it confirming while the index already shows it, and the message shows once.
void FextViewTests::recordedBeforeTheListHeard()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 4);
    record.Show({{0, 4}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(66, "recorded first"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    record.AddRow({5, 0}, Script("recorded first"), Brief(66, 1700000005));
    record.SetBlock(5, BlockId(5), 1700000005);
    record.Show({{0, 5}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}));
    QVERIFY(f.settle());
    opreturn::MempoolEntry confirming{Unconfirmed(66, "recorded first")};
    confirming.confirming = true;
    confirming.confirming_height = 5;
    confirming.confirming_hash = BlockId(5);
    record.PutUnconfirmed(confirming);
    record.PublishMempool();
    QVERIFY(f.settle());
    QCOMPARE(TimesShown(f.model(), 5, 0, Txid(66)), 1);
    QCOMPARE(f.kinds(), QString{"MMMMMM"});
}

//! Rows removed between two reads of one job make the whole job count for nothing: a reorganisation that returns a
//! confirmed message to the unconfirmed list, taking effect while the job that the list's notification asked for
//! reads, leaves the message shown once, as unconfirmed, and never twice.
void FextViewTests::removalBetweenTwoReads()
{
    for (const int at_read : {1, 2, 3}) {
        PageFixture f(false);
        FakeRecord& record{*f.record};
        AddMessages(record, 0, 4);
        record.AddRow({5, 0}, Script("back again"), Brief(88, 1700000005));
        record.Show({{0, 5}});
        record.SetMempool(true);
        f.page->attachRecord(f.record);
        QVERIFY(f.settle());
        QCOMPARE(TimesShown(f.model(), 5, 0, Txid(88)), 1);
        ShownWatch watch{f.model(), 5, 0, Txid(88)};
        // At the job's n-th read the index takes block 5 out.
        std::atomic<int> reads{0};
        record.BeforeRead([&](const opreturn::VisibilityRef&) {
            if (++reads != at_read) return;
            record.RaiseRemovals();
            record.EraseRows({5, 5});
            record.Show({{0, 4}});
        });
        // The list hears first: the transaction is back.
        record.PutUnconfirmed(Unconfirmed(88, "back again"));
        record.PublishMempool();
        QVERIFY(f.settle());
        record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::STATUS, {0, -1}, {5, 5}));
        QVERIFY(f.settle());
        QCOMPARE(TimesShown(f.model(), 5, 0, Txid(88)), 1);
        QCOMPARE(f.kinds(), QString{"MMMMMU"});
        QVERIFY2(watch.most == 1, qPrintable(QString("read %1: shown %2 times").arg(at_read).arg(watch.most)));
    }
}

//! A result whose reads were consistent when the loader checked them, but which arrives after the index has
//! removed rows, is thrown away where it arrives: the rows of a block that left the chain never show, nor the cells
//! of a block that was replaced.
void FextViewTests::resultAfterItsRemoval()
{
    const auto fake = std::make_shared<FakeRecord>();
    const auto hooked = std::make_shared<HookedRecord>(fake);
    AddMessages(*fake, 0, 4);
    fake->Show({{0, 4}});
    PageFixture f(false);
    f.page->attachRecord(hooked);
    QVERIFY(f.settle());
    // Block 5 with two rows arrives. Right after the loader's check of the job that reads it (one scan, then the
    // check), block 5 is replaced by one with a single row, and the index says so, before the result is posted.
    std::atomic<bool> replaced{false};
    hooked->AfterRemovals(2, [&] {
        fake->RaiseRemovals();
        fake->EraseRows({5, 5});
        fake->AddRow({5, 0}, Script("the other block"), Brief(500, 1700000005));
        fake->Show({{0, 5}});
        fake->Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}, {5, 5}));
        replaced = true;
    });
    bool second_row_seen{false};
    QObject::connect(&f.model(), &FextMessageModel::windowChanged, [&] {
        if (replaced && TimesShown(f.model(), 5, 1, uint256{}) > 0) second_row_seen = true;
    });
    fake->AddRow({5, 0}, Script("left the chain"), Brief(400, 1700000005));
    fake->AddRow({5, 1}, Script("left the chain too"), Brief(401, 1700000005));
    fake->Show({{0, 5}});
    fake->Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}));
    QVERIFY(f.settle());
    QVERIFY(replaced);
    QVERIFY(!second_row_seen);
    QCOMPARE(f.messages(), (MessageTexts(0, 4) + QStringList{"the other block"}));

    // A page of cells likewise. Of a window of 300 rows the first read took the cells of the newest only; at the
    // top, those of the oldest are read in one page, and right after the loader's check of that read block 0 is
    // replaced by one whose row has the same key. The cells are read again, of the new block.
    const auto large = std::make_shared<FakeRecord>();
    const auto large_hooked = std::make_shared<HookedRecord>(large);
    AddMessages(*large, 0, 299);
    large->Show({{0, 299}});
    PageFixture g(false);
    g.page->attachRecord(large_hooked);
    QVERIFY(g.settle());
    std::atomic<bool> zero_replaced{false};
    large_hooked->AfterRemovals(1, [&] {
        large->RaiseRemovals();
        large->EraseRows({0, 0});
        large->AddRow({0, 0}, Script("zero, replaced"), Brief(700, 1700000000));
        large->Show({{0, 299}});
        zero_replaced = true;
    });
    g.page->tableView()->scrollToTop();
    QVERIFY(g.settle());
    QVERIFY(zero_replaced);
    QCOMPARE(Cell(g.model(), 0, Column::MESSAGE_COLUMN), QString{"zero, replaced"});
    large->Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {0, 0}, {0, 0}));
    QCOMPARE(g.messages(), (QStringList{"zero, replaced"} + MessageTexts(1, 299)));
}

//! A reorganisation usually reaches the page as one notification that both removes and adds a height: the rows of
//! the block that left go and those of the block that came show, once.
void FextViewTests::reorganisationInOneNotification()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 5);
    record.Show({{0, 5}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), MessageTexts(0, 5));
    record.RaiseRemovals();
    record.EraseRows({5, 5});
    record.Show({{0, 4}});
    AddMessage(record, 5, 0, "the other five", 105);
    AddMessage(record, 5, 1, "and its second", 106);
    record.SetBlock(5, BlockId(1005), 1700000005);
    record.Show({{0, 5}});
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}, {5, 5}));
    QCOMPARE(f.messages(), (MessageTexts(0, 4) + QStringList{"the other five", "and its second"}));
}

//! Several steps of the index joined into one notification (two new blocks and a batch of older blocks read):
//! its range spans them all, and every row shows once in its place.
void FextViewTests::severalStepsInOneNotification()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 19);
    record.Show({{10, 17}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), (QStringList{"History not read yet: blocks 0 to 9"} + MessageTexts(10, 17)));
    record.Show({{4, 19}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {4, 19}));
    QCOMPARE(f.messages(), (QStringList{"History not read yet: blocks 0 to 3"} + MessageTexts(4, 19)));
}

//! A removal can look like a failed read: the index removes the height while the row is read, and the read fails.
//! The page reads again with the index's new snapshot, and shows no error: what it read after the removal waits for
//! the refresh it asks for, which takes the row away before the index's notification comes.
void FextViewTests::removalLooksLikeFailedRead()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 9);
    record.Show({{0, 9}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), MessageTexts(0, 9));
    const QString failed{"This message could not be read. Try again."};
    // Row 9 cannot be read, and says so.
    record.FailRow({9, 0});
    RecordChange update{Change(RecordChange::ROWS_UPDATED)};
    update.updated = {9, 9};
    record.Notify(update);
    QCOMPARE(f.messages().last(), failed);
    // It is tried again; while that read runs the index removes height 9, so that the read fails once more.
    std::atomic<bool> armed{true};
    record.BeforeRead([&](const opreturn::VisibilityRef&) {
        if (!armed.exchange(false)) return;
        record.RaiseRemovals();
        record.EraseRows({9, 9});
        record.Show({{0, 8}});
    });
    f.model().retryRow(9);
    QVERIFY(f.settle());
    QVERIFY(!armed);
    QCOMPARE(f.messages(), MessageTexts(0, 8));
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::STATUS, {0, -1}, {9, 9}));
    QCOMPARE(f.messages(), MessageTexts(0, 8));
    QVERIFY(!Shown(*f.page, FAILED));
}

//! On a pruned node the last steps of reading the history only find out why a gap stays: a pending gap turns out
//! pruned and only STATUS is sent. Its gap row changes its text.
void FextViewTests::pendingGapTurnsOutPruned()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 10, 19);
    record.Show({{10, 19}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), (QStringList{"History not read yet: blocks 0 to 9"} + MessageTexts(10, 19)));
    record.SetGapReason({0, 9}, GapReason::PRUNED);
    record.Show({{10, 19}});
    record.Notify(Change(RecordChange::STATUS));
    QCOMPARE(f.messages(), (QStringList{"History missing: blocks 0 to 9 (pruned before FEXT read them)"} + MessageTexts(10, 19)));
}

//! A rebuild as the index takes its steps: it shows nothing for a moment, opens, and starts again at the tip with
//! everything below still to be read. The list follows each step and ends with the whole history.
void FextViewTests::rebuildAsTheIndexDoesIt()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 9);
    record.Show({{0, 9}});
    record.EditStatus([](opreturn::RecordStatus& status) { status.node_known = true; });
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), MessageTexts(0, 9));
    record.RaiseRemovals();
    record.Show({});
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), 0);
    record.SetState(State::OPENING);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return Shown(*f.page, OPENING); }));
    record.EraseRows({0, 9});
    record.Show({}, -1, 9);
    record.SetState(State::RUNNING);
    record.Notify(Change(RecordChange::STATUS));
    QCOMPARE(f.messages(), QStringList{"History not read yet: blocks 0 to 9"});
    QVERIFY(!Shown(*f.page, OPENING));
    AddMessages(record, 0, 9);
    record.Show({{0, 9}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {0, 9}));
    QCOMPARE(f.messages(), MessageTexts(0, 9));
}

//! The list shows every unconfirmed row the unconfirmed list holds, in the order the list saw them: the tab cuts
//! nothing (no transaction is split, no entry of the user's own is left out) and relies on the bound the interface
//! states for a snapshot of the list, MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS outputs. At that bound, and one
//! output past it (which the index never publishes), every row shows; a smaller snapshot after it leaves its rows
//! alone.
void FextViewTests::unconfirmedRowsAll()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 0);
    record.Show({{0, 0}});
    record.SetMempool(true);
    const auto entry_of = [](uint32_t number, uint32_t outputs) {
        opreturn::MempoolEntry entry{Unconfirmed(10000 + number, "an output")};
        for (uint32_t vout = 1; vout < outputs; ++vout) {
            opreturn::MempoolOutput output{entry.outputs.front()};
            output.vout = vout;
            entry.outputs.push_back(output);
        }
        return entry;
    };
    // MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW transactions, four outputs each: the bound exactly. (The list may hold up to
    // MEMPOOL_MAX_OWN transactions more of the user's own, but never more outputs.)
    const uint32_t entries{uint32_t(opreturn::MEMPOOL_MAX_TXS + opreturn::MEMPOOL_MAX_NEW)};
    const int bound{int(opreturn::MEMPOOL_MAX_OUTPUTS + opreturn::MEMPOOL_MAX_NEW_OUTPUTS)};
    for (uint32_t i = 0; i < entries; ++i) record.PutUnconfirmed(entry_of(i, 4));
    record.PublishMempool();
    QCOMPARE(int(record.getMempoolSnapshot()->outputs), bound);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), 1 + bound);
    const auto key_at = [&](int row) { return f.model().index(row, 0).data(FextMessageModel::KeyRole).value<FextItemKey>(); };
    for (const int row : {1, 2, f.model().rowCount() - 1}) {
        QCOMPARE(key_at(row).txid, Txid(10000 + uint32_t(row - 1) / 4));
        QCOMPARE(int(key_at(row).vout), (row - 1) % 4);
    }
    // One output past the bound: the first transaction again with five outputs, still first.
    record.PutUnconfirmed(entry_of(0, 5));
    record.PublishMempool();
    QVERIFY(WaitFor([&] { return f.model().rowCount() == 1 + bound + 1; }));
    QVERIFY(f.settle());
    for (int vout = 0; vout < 5; ++vout) {
        QCOMPARE(key_at(1 + vout).txid, Txid(10000));
        QCOMPARE(int(key_at(1 + vout).vout), vout);
    }
    QCOMPARE(key_at(6).txid, Txid(10001));
    QCOMPARE(key_at(f.model().rowCount() - 1).txid, Txid(10000 + entries - 1));
    // A smaller list again: only its rows stay.
    for (uint32_t i = 1; i < entries; ++i) record.RemoveUnconfirmed(Txid(10000 + i), MempoolRemovalReason::EXPIRED);
    record.PublishMempool();
    QVERIFY(WaitFor([&] { return f.model().rowCount() == 1 + 5; }));
    QVERIFY(f.settle());
    QCOMPARE(f.kinds(), QString{"MUUUUU"});
}

//! A read that fails once (the index's own read of it then works) says so in its row and works when tried again; a
//! look-up of an unconfirmed transaction that fails counts as not found, so the message shows beside its confirmed
//! row for a moment rather than not at all, and once at the next look-up.
void FextViewTests::readsFailOnceAndWorkAgain()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 4);
    record.Show({{0, 4}});
    record.SetMempool(true);
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), MessageTexts(0, 4));
    record.FailNext(FakeRecord::Read::ROW);
    RecordChange update{Change(RecordChange::ROWS_UPDATED)};
    update.updated = {4, 4};
    record.Notify(update);
    QVERIFY(WaitFor([&] { return Cell(f.model(), 4, Column::PAID_BY_COLUMN) == "This message could not be read. Try again."; }));
    FextTableView& view{*f.page->tableView()};
    view.setCurrentIndex(f.model().index(4, Column::MESSAGE_COLUMN));
    QTest::keyClick(&view, Qt::Key_Return);
    QVERIFY(WaitFor([&] { return Cell(f.model(), 4, Column::MESSAGE_COLUMN) == "message 4"; }));

    // The list still holds the transaction of block 4's row; its look-up fails once.
    record.FailNext(FakeRecord::Read::FIND_TRANSACTION);
    record.PutUnconfirmed(Unconfirmed(5, "message 4"));
    record.PublishMempool();
    QVERIFY(f.settle());
    QCOMPARE(TimesShown(f.model(), 4, 0, Txid(5)), 2);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(f.settle());
    QVERIFY(WaitFor([&] { return TimesShown(f.model(), 4, 0, Txid(5)) == 1; }));
}

//! The page can go while a notification of the index or of the unconfirmed list is on its way to it (the index's
//! thread has begun the call): the call reaches nothing, nothing crashes, and no listener is left.
void FextViewTests::pageGoesWhileACallIsOnItsWay()
{
    for (const bool mempool : {false, true}) {
        PageFixture f(false);
        FakeRecord& record{*f.record};
        AddMessages(record, 0, 4);
        record.Show({{0, 4}});
        record.SetMempool(true);
        f.page->attachRecord(f.record);
        QVERIFY(f.settle());
        record.BeforeCalls([&f] { f.page.reset(); });
        if (mempool) {
            record.PutUnconfirmed(Unconfirmed(9, "late"));
            record.PublishMempool();
        } else {
            record.Notify(Change(RecordChange::STATUS));
        }
        QVERIFY(!f.page);
        QCoreApplication::processEvents();
        QCOMPARE(int(record.Listeners()), 0);
        QVERIFY(WaitFor([] { return FextLoader::RunningThreads() == 0; }));
    }
}

//! The index fails while it removes rows: it raised its removal counter for a batch that never reached its files,
//! and the snapshot it publishes as it fails carries the counter's value. The list keeps the rows it holds, reads
//! the cells of a screen it scrolls to, comes to rest, and shows an unconfirmed message that arrives after the newest
//! confirmed one.
void FextViewTests::indexFailsWhileItRemovesRows()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 2999);
    record.Show({{0, 2999}});
    record.SetMempool(true);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    const int rows{f.model().rowCount()};
    record.RaiseRemovals();
    record.SetState(State::FAILED, FailReason::WRITE_FAILED);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return Shown(*f.page, FAILED); }));
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), rows);
    FextTableView& view{*f.page->tableView()};
    view.scrollToTop();
    QVERIFY(f.settle());
    QVERIFY(ScreenRead(view));
    const size_t reads{record.ReadSnapshots().size()};
    QTest::qWait(1000);
    QVERIFY(f.settle());
    QCOMPARE(record.ReadSnapshots().size(), reads);
    // At the newest end again, after the newest confirmed message.
    record.PutUnconfirmed(Unconfirmed(50000, "while failed"));
    record.PublishMempool();
    QVERIFY(WaitFor([&] {
        view.scrollToBottom();
        return f.settle() && f.kinds().count('U') == 1;
    }));
    const QStringList messages{f.messages()};
    QCOMPARE(QStringList(messages.mid(messages.size() - 2)), (QStringList{"message 2999", "while failed"}));
}

//! Switching the index off, on, and rebuilding it send no range of removed rows: the list follows the snapshots.
//! Off, it is empty; on again, it shows the history from its newest end (with a long history, its newest rows
//! only); rebuilt, it shows what is read so far and a gap row for the rest.
void FextViewTests::switchedOffAndOnAndRebuilt()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 9);
    record.Show({{0, 9}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), MessageTexts(0, 9));
    // Off.
    record.RaiseRemovals();
    record.Show({});
    record.SetState(State::OFF);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), 0);
    // On again: opening, then running.
    record.SetState(State::OPENING);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return Shown(*f.page, OPENING); }));
    Shot(*f.page, "record-opening");
    record.Show({{0, 9}});
    record.SetState(State::RUNNING);
    record.Notify(Change(RecordChange::STATUS));
    QCOMPARE(f.messages(), MessageTexts(0, 9));
    QVERIFY(!Shown(*f.page, OPENING));
    // Rebuilt: everything goes, then the newest heights are read first.
    record.RaiseRemovals();
    record.EraseRows({0, 9});
    record.Show({}, -1, 9);
    record.Notify(Change(RecordChange::STATUS));
    QCOMPARE(f.messages(), QStringList{"History not read yet: blocks 0 to 9"});
    AddMessages(record, 5, 9);
    record.Show({{5, 9}}, -1, 9);
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 9}));
    QCOMPARE(f.messages(), (QStringList{"History not read yet: blocks 0 to 4"} + MessageTexts(5, 9)));
    AddMessages(record, 0, 4);
    record.Show({{0, 9}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {0, 4}));
    QCOMPARE(f.messages(), MessageTexts(0, 9));

    // With more history than one read takes: off, opening and on again, the window starts at the newest end, as at
    // the start, and not at height 0.
    AddMessages(record, 10, 2999);
    record.Show({{0, 2999}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {10, 2999}));
    QVERIFY(f.settle());
    record.RaiseRemovals();
    record.Show({});
    record.SetState(State::OFF);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), 0);
    record.SetState(State::OPENING);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(f.settle());
    record.Show({{0, 2999}});
    record.SetState(State::RUNNING);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), int(fext::GROW_KEYS));
    QCOMPARE(Cell(f.model(), f.model().rowCount() - 1, Column::MESSAGE_COLUMN), QString{"message 2999"});
}

//! Rows removed while a job reads make it read again with a new snapshot; after three such tries in a row it is tried
//! again by itself a second later, at most RETRIES times, then waits for the index's next notification instead of
//! reading on, and then reads.
void FextViewTests::staleReadsRetried()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 9);
    record.Show({{0, 9}});
    // Before each read the index removes something and publishes a new snapshot, this many times.
    std::atomic<int> removals{2};
    record.BeforeRead([&](const opreturn::VisibilityRef&) {
        if (removals > 0) {
            --removals;
            record.RaiseRemovals();
            record.Show({{0, 9}});
        }
    });
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), MessageTexts(0, 9));
    QCOMPARE(removals.load(), 0);

    // Removals at every read: the job gives up after three tries; it is tried again by itself a second later, at
    // most RETRIES times, and then the loader reads nothing more.
    removals = 1000000;
    const size_t before{record.ReadSnapshots().size()};
    record.Notify(Change(RecordChange::STATUS));
    QTest::qWait(300);
    const size_t first_job{record.ReadSnapshots().size() - before};
    QVERIFY(first_job >= 3);
    QVERIFY(f.settle());
    const size_t retried{record.ReadSnapshots().size() - before};
    QVERIFY2(retried > first_job, qPrintable(QString("%1 %2").arg(first_job).arg(retried)));
    QTest::qWait(1500);
    QCOMPARE(record.ReadSnapshots().size() - before, retried);
    // At the next notification it reads again, and the list is whole.
    removals = 0;
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(f.settle());
    QVERIFY(record.ReadSnapshots().size() - before > retried);
    QCOMPARE(f.messages(), MessageTexts(0, 9));
}

//! A read of cells, or of older rows, that gives up (rows removed under each of its tries) waits for the index's next
//! notification and is asked again then: the cells show and the window grows, and not before.
void FextViewTests::givenUpReadsAskedAgain()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 2999);
    record.Show({{0, 2999}});
    std::atomic<bool> removing{false};
    record.BeforeRead([&](const opreturn::VisibilityRef&) {
        if (removing) {
            record.RaiseRemovals();
            record.Show({{0, 2999}});
        }
    });
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    // The window holds the newest rows (and the cells of the newest of them only).
    const int rows{f.model().rowCount()};
    QVERIFY2(rows < 3000, qPrintable(QString::number(rows)));

    // At the top, the cells of the screen and the older rows are asked for, and every read gives up.
    removing = true;
    f.page->tableView()->scrollToTop();
    QVERIFY(f.settle());
    const size_t reads{record.ReadSnapshots().size()};
    QTest::qWait(300);
    QCOMPARE(record.ReadSnapshots().size(), reads);
    QCOMPARE(f.model().rowCount(), rows);
    QCOMPARE(Cell(f.model(), 0, FextMessageModel::MESSAGE_COLUMN), QString{QChar(0x2026)});

    // At the next notification both are asked again.
    removing = false;
    record.Notify(Change(RecordChange::STATUS));
    QCOMPARE(f.messages(), MessageTexts(0, 2999));
}

//! A row whose read fails says so in its own row; the index has not failed, so no banner shows. Enter on the row
//! reads it again.
void FextViewTests::failedReadShownInRow()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 9);
    record.Show({{0, 9}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), MessageTexts(0, 9));
    record.FailRow({5, 0});
    RecordChange update{Change(RecordChange::ROWS_UPDATED)};
    update.updated = {5, 5};
    record.Notify(update);
    QVERIFY(WaitFor([&] { return Cell(f.model(), 5, Column::PAID_BY_COLUMN) == "This message could not be read. Try again."; }));
    QCOMPARE(Cell(f.model(), 5, Column::BLOCK_COLUMN), QString{"5"});
    QVERIFY(f.model().index(5, Column::PAID_BY_COLUMN).data(FextMessageModel::ProgramTextRole).toBool());
    // The text spans the row's empty cells from Paid by on, and says how to try again.
    QVERIFY(WaitFor([&] { return f.page->tableView()->columnSpan(5, Column::PAID_BY_COLUMN) == Column::COLUMN_COUNT - Column::PAID_BY_COLUMN; }));
    QCOMPARE(Cell(f.model(), 5, Column::PAID_BY_COLUMN, Qt::ToolTipRole), QString{"Press Enter to read it again"});
    QVERIFY(!Shown(*f.page, FAILED));
    QVERIFY(record.getStatus().state == State::RUNNING);
    Shot(*f.page, "row-not-readable");
    const uint64_t errors{record.ReadErrors()};
    FextTableView& view{*f.page->tableView()};
    view.setCurrentIndex(f.model().index(5, Column::MESSAGE_COLUMN));
    QTest::keyClick(&view, Qt::Key_Return);
    QVERIFY(WaitFor([&] { return record.ReadErrors() == errors + 1; }));
    QVERIFY(f.settle());
    QCOMPARE(Cell(f.model(), 5, Column::PAID_BY_COLUMN), QString{"This message could not be read. Try again."});
    // Once the row can be read again, Enter shows it, in its own cells. While it is read, the row is a placeholder
    // and the view knows it (the mirror heard of the change).
    record.Repair({5, 0});
    std::atomic<bool> reading{false};
    std::atomic<bool> release{false};
    record.BeforeRead([&](const opreturn::VisibilityRef&) {
        reading = true;
        while (!release) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    });
    QTest::keyClick(&view, Qt::Key_Return);
    QVERIFY(WaitFor([&] { return reading.load(); }));
    QCoreApplication::processEvents();
    QCOMPARE(Cell(f.model(), 5, Column::MESSAGE_COLUMN), QString(QChar(0x2026)));
    QCOMPARE(f.mirror->difference(), QString{});
    release = true;
    QVERIFY(WaitFor([&] { return Cell(f.model(), 5, Column::MESSAGE_COLUMN) == "message 5"; }));
    record.BeforeRead(nullptr);
    QCOMPARE(view.columnSpan(5, Column::PAID_BY_COLUMN), 1);
}

//! The failed banner shows exactly while the index's state is FAILED, with its rows still listed. Its Rebuild is
//! offered only once the index knows the node, asks first, and does nothing on Cancel.
void FextViewTests::failedRecordShowsBanner()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 9);
    record.Show({{0, 9}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), MessageTexts(0, 9));
    QVERIFY(!Shown(*f.page, FAILED));
    record.SetState(State::FAILED, FailReason::READ_FAILED);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return Shown(*f.page, FAILED); }));
    QCOMPARE(f.messages(), MessageTexts(0, 9));
    QPushButton* const rebuild{Banner(*f.page, FAILED)->findChild<QPushButton*>()};
    QVERIFY(rebuild);
    QCOMPARE(rebuild->text(), QString{"Rebuild…"});
    QVERIFY(!rebuild->isEnabled());
    Shot(*f.page, "record-failed");
    // The index learns the node's state without a notification: the page asks while it has failed.
    record.EditStatus([](opreturn::RecordStatus& status) { status.node_known = true; });
    QVERIFY(WaitFor([&] { return rebuild->isEnabled(); }, 3000));
    {
        BoxClicker cancel{QString{}, "rebuild-question"};
        rebuild->click();
        QCOMPARE(cancel.texts.size(), 1);
        QVERIFY(cancel.texts[0].startsWith("Rebuild the FEXT record? It is deleted and made again from the blocks on this computer, which can take a while."));
        QCOMPARE(cancel.formats[0], Qt::PlainText);
    }
    const auto rebuilds = [&] {
        const std::vector<FakeRecord::Request> requests{record.Requests()};
        return std::count_if(requests.begin(), requests.end(), [](const FakeRecord::Request& r) { return r.kind == FakeRecord::Request::Kind::REBUILD; });
    };
    QCOMPARE(int(rebuilds()), 0);
    {
        BoxClicker accept{"Rebuild"};
        rebuild->click();
        QCOMPARE(accept.texts.size(), 1);
    }
    QCOMPARE(int(rebuilds()), 1);
    // On a pruned node the question says that older messages are lost.
    record.EditStatus([](opreturn::RecordStatus& status) { status.pruned = true; });
    BoxClicker cancel{QString{}, "rebuild-question-pruned-node"};
    rebuild->click();
    QCOMPARE(cancel.texts.size(), 1);
    QVERIFY(cancel.texts[0].contains("This node keeps only the newest blocks, so the messages of older blocks are lost for good."));
    // Running again: the banner goes.
    record.SetState(State::RUNNING);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return !Shown(*f.page, FAILED); }));
}

//! While the index is off or has failed it sends no notification when the node's state changes, so the page asks
//! for it once a second; while it runs, notifications tell, and the page does not ask.
void FextViewTests::statusAskedWhileOffOrFailed()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    record.SetState(State::OFF);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    record.EditStatus([](opreturn::RecordStatus& status) {
        status.node_known = true;
        status.initial_download = true;
        status.node_tip = 5;
        status.header_tip = 10;
    });
    QVERIFY(WaitFor([&] { return Shown(*f.page, CATCHING_UP); }, 3000));
    record.EditStatus([](opreturn::RecordStatus& status) { status.initial_download = false; });
    QVERIFY(WaitFor([&] { return !Shown(*f.page, CATCHING_UP); }, 3000));

    record.SetState(State::RUNNING);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(f.settle());
    record.EditStatus([](opreturn::RecordStatus& status) { status.initial_download = true; });
    QTest::qWait(1500);
    QVERIFY(!Shown(*f.page, CATCHING_UP));
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return Shown(*f.page, CATCHING_UP); }));
}

//! When rows get what their transactions spend (who paid, the fee), their cells are read again.
void FextViewTests::rowsUpdatedReadAgain()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    opreturn::TxBrief pending{Brief(1, 1700000000)};
    pending.fee = -1;
    pending.paid_by_kind = opreturn::PaidByKind::PENDING;
    pending.paid_by.clear();
    record.AddRow({0, 0}, Script("fee to come"), pending);
    record.Show({{0, 0}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), QStringList{"fee to come"});
    QCOMPARE(Cell(f.model(), 0, Column::FEE_RATE_COLUMN), QString(QChar(0x2013)));
    QCOMPARE(Cell(f.model(), 0, Column::PAID_BY_COLUMN), QString{"looking up…"});
    record.AddRow({0, 0}, Script("fee to come"), Brief(1, 1700000000));
    // The loader's next read waits, so that the row can be looked at between the notification and its new cells: it
    // keeps its cells meanwhile, no placeholder in any column.
    const auto armed = std::make_shared<std::atomic<bool>>(true);
    const auto held = std::make_shared<std::atomic<bool>>(false);
    const auto release = std::make_shared<std::atomic<bool>>(false);
    struct Release {
        std::shared_ptr<std::atomic<bool>> release;
        ~Release() { *release = true; }
    } release_at_end{release};
    record.BeforeRead([armed, held, release](const opreturn::VisibilityRef&) {
        if (!armed->exchange(false)) return;
        *held = true;
        while (!*release) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    });
    RecordChange update{Change(RecordChange::ROWS_UPDATED)};
    update.updated = {0, 0};
    record.Notify(update);
    QVERIFY(WaitFor([&] { return held->load(); }));
    for (int column = 0; column < int(Column::COLUMN_COUNT); ++column) QVERIFY2(Cell(f.model(), 0, column) != QString(QChar(0x2026)), qPrintable(QString::number(column)));
    QCOMPARE(Cell(f.model(), 0, Column::MESSAGE_COLUMN), QString{"fee to come"});
    QCOMPARE(Cell(f.model(), 0, Column::PAID_BY_COLUMN), QString{"looking up…"});
    *release = true;
    QVERIFY(WaitFor([&] { return Cell(f.model(), 0, Column::FEE_RATE_COLUMN) == "5.0"; }));
}

//! Messages that are not text are not listed by default; a message with nothing visible says so, with the count of
//! its spaces; a NUL shows as its control picture.
void FextViewTests::binaryBlankAndNul()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessage(record, 0, 0, "text", 1);
    AddMessage(record, 1, 0, std::string{"\xff\xfe\x80", 3}, 2);
    AddMessage(record, 2, 0, "", 3);
    // 50 spaces and 5 ideographic spaces (U+3000).
    AddMessage(record, 3, 0, std::string(50, ' ') + "\xe3\x80\x80\xe3\x80\x80\xe3\x80\x80\xe3\x80\x80\xe3\x80\x80", 4);
    AddMessage(record, 4, 0, std::string{"a\0b", 3}, 5);
    AddMessage(record, 5, 0, " ", 6);
    AddMessage(record, 6, 0, "\xe2\x80\x8f", 7);
    // Longer than the head a row brings: what is read of it is blank, and nothing is claimed of the rest, which here
    // holds text, and there does not.
    AddMessage(record, 7, 0, std::string(6000, ' ') + "text after the head", 8);
    AddMessage(record, 8, 0, std::string(10000, ' '), 9);
    record.Show({{0, 8}});
    f.page->attachRecord(f.record);
    // The head's data: the head without OP_RETURN and the push's three bytes.
    const QString head_blank{QString("(no visible text in the first %1 bytes)").arg(Num(int64_t(opreturn::SCRIPT_HEAD_SIZE) - 4))};
    QCOMPARE(f.messages(), (QStringList{"text", "(no visible text, 55 spaces)", QString::fromUtf8("a␀b"), "(no visible text, 1 space)", "(no visible text)",
                                        head_blank, head_blank}));
    QVERIFY(f.model().index(5, Column::MESSAGE_COLUMN).data(FextMessageModel::ProgramTextRole).toBool());
    QVERIFY(!f.model().index(5, Column::MESSAGE_COLUMN).data(FextMessageModel::CutRole).toBool());
    QVERIFY(f.model().index(1, Column::MESSAGE_COLUMN).data(FextMessageModel::ProgramTextRole).toBool());
    QVERIFY(!f.model().index(2, Column::MESSAGE_COLUMN).data(FextMessageModel::ProgramTextRole).toBool());
}

//! No role but the one-line display text (DisplayRole and AccessibleTextRole of the message cell) holds any part of
//! a message: not the tooltip, the status tip, What's This, the accessible description, the key, the payer or the
//! other cells. The display text itself went through the display rules.
void FextViewTests::rolesHoldNoPayload()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    const std::vector<opreturn::test::HostileSample> corpus{opreturn::test::HostileCorpus()};
    int32_t height{0};
    for (const opreturn::test::HostileSample& sample : corpus) {
        record.AddRow({height, 0}, opreturn::test::OneDataPush(sample.bytes), Brief(uint32_t(height + 1), 1700000000));
        ++height;
    }
    record.Show({{0, height - 1}});
    f.page->attachRecord(f.record);
    f.messages();
    const QString marker{QString::fromStdString(opreturn::test::HOSTILE_MARKER)};
    const FextMessageModel& model{f.model()};
    QVERIFY(model.rowCount() > 0);
    int shown{0};
    for (int row = 0; row < model.rowCount(); ++row) {
        for (int column = 0; column < Column::COLUMN_COUNT; ++column) {
            const QModelIndex cell{model.index(row, column)};
            for (int role : {int(Qt::ToolTipRole), int(Qt::StatusTipRole), int(Qt::WhatsThisRole), int(Qt::AccessibleDescriptionRole),
                             int(FextMessageModel::KeyRole), int(FextMessageModel::TxidRole), int(FextMessageModel::PaidByRole),
                             int(FextMessageModel::FlagsRole), int(FextMessageModel::KindRole), int(Qt::DisplayRole), int(Qt::AccessibleTextRole)}) {
                const QString text{cell.data(role).toString()};
                const bool message_text{column == Column::MESSAGE_COLUMN && (role == Qt::DisplayRole || role == Qt::AccessibleTextRole)};
                if (message_text) {
                    if (text.contains(marker)) ++shown;
                    // The same display-mapped text in both roles.
                    QCOMPARE(cell.data(Qt::AccessibleTextRole).toString(), cell.data(Qt::DisplayRole).toString());
                    continue;
                }
                QVERIFY2(!text.contains(marker), qPrintable(QString("row %1, column %2, role %3").arg(row).arg(column).arg(role)));
            }
        }
    }
    QVERIFY(shown > 0);
    Shot(*f.page, "hostile-messages");
}

namespace {
//! One page's picture of rows holding these messages (all of one transaction, at one height, so that only the
//! message and its size differ from row to row), in a fixed state: no alternating colours, no focus, no current row.
struct RowsPicture {
    QImage image;
    std::vector<QRect> rows;     //!< each row's rectangle, the whole width
    std::vector<QRect> messages; //!< each row's message cell
    std::vector<QRect> sizes;    //!< each row's size cell
};

RowsPicture RenderRows(const std::vector<std::string>& texts)
{
    PageFixture f(false);
    for (size_t i = 0; i < texts.size(); ++i) f.record->AddRow({0, uint32_t(i)}, Script(texts[i]), Brief(1, 1700000000));
    f.record->Show({{0, 0}});
    FextTableView& view{*f.page->tableView()};
    view.setAlternatingRowColors(false);
    view.setFocusPolicy(Qt::NoFocus);
    view.clearFocus();
    f.page->attachRecord(f.record);
    f.messages();
    view.setCurrentIndex({});
    view.clearSelection();
    RowsPicture picture;
    for (int row = 0; row < int(texts.size()); ++row) {
        const QRect state{view.visualRect(f.model().index(row, Column::STATE_COLUMN))};
        picture.rows.push_back(QRect(0, state.top(), view.viewport()->width(), state.height()));
        picture.messages.push_back(view.visualRect(f.model().index(row, Column::MESSAGE_COLUMN)));
        picture.sizes.push_back(view.visualRect(f.model().index(row, Column::SIZE_COLUMN)));
    }
    picture.image = Grab(*view.viewport());
    return picture;
}

//! Whether row `row` of the picture looks as row `reference` does, but in the columns of `except` (x ranges).
bool SameRow(const RowsPicture& picture, int row, int reference, const std::vector<QRect>& except)
{
    const QRect& a{picture.rows[row]};
    const QRect& b{picture.rows[reference]};
    for (int dy = 0; dy < a.height(); ++dy) {
        for (int x = 0; x < a.width(); ++x) {
            if (std::any_of(except.begin(), except.end(), [x](const QRect& r) { return x >= r.left() && x <= r.right(); })) continue;
            if (picture.image.pixel(x, a.top() + dy) != picture.image.pixel(x, b.top() + dy)) return false;
        }
    }
    return true;
}

//! Whether two pictures are the same outside two rectangles.

//! Whether two pictures differ inside a rectangle.
//! The leftmost and rightmost columns of the rectangle that hold a dark pixel (of text); {-1, -1} for none.
std::pair<int, int> InkColumns(const QImage& image, const QRect& rect)
{
    std::pair<int, int> ink{-1, -1};
    for (int x = rect.left(); x <= rect.right(); ++x) {
        for (int y = rect.top(); y <= rect.bottom(); ++y) {
            if (qGray(image.pixel(x, y)) < 128) {
                if (ink.first < 0) ink.first = x;
                ink.second = x;
                break;
            }
        }
    }
    return ink;
}

} // namespace

//! A message in a right-to-left script, or with a direction override, changes no pixel outside its own cell: in one
//! picture, the row's other cells (but its size, which is its own) and the rows around it look as a plain message's
//! do, also when it is longer than the cell. A message keeps to the side of its cell where the direction of its first
//! letter begins: the right for Hebrew or Arabic, the left for Latin, whatever overrides it holds.
void FextViewTests::rtlIsolated()
{
    const std::string shalom{"\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d "};
    std::string long_hebrew;
    for (int i = 0; i < 60; ++i) long_hebrew += shalom;
    enum class Side { LEFT, RIGHT, BOTH };
    const std::vector<std::pair<std::string, Side>> samples{
        {"pay 1 FEC \xe2\x80\xae" "redro\xe2\x80\xac ok", Side::LEFT},
        {shalom + "\xd7\xa2\xd7\x95\xd7\x9c\xd7\x9d", Side::RIGHT},
        {"\xd8\xa7\xd9\x84\xd8\xb3\xd9\x84\xd8\xa7\xd9\x85 123 abc", Side::RIGHT},
        {long_hebrew, Side::BOTH},
    };
    // Plain rows between the samples: rows 0, 2, 4, 6, 8; the samples at 1, 3, 5, 7.
    const std::string plain{"plain words here"};
    std::vector<std::string> texts{plain};
    for (const auto& sample : samples) {
        texts.push_back(sample.first);
        texts.push_back(plain);
    }
    const RowsPicture picture{RenderRows(texts)};
    const QRect& cell{picture.messages[0]};
    const auto where = [&cell](const std::pair<int, int>& ink) {
        return qPrintable(QString("ink from %1 to %2 in a cell from %3 to %4").arg(ink.first).arg(ink.second).arg(cell.left()).arg(cell.right()));
    };
    // Which edge of the cell the ink keeps to: the room it leaves before it, and after it.
    const auto before = [&cell](const std::pair<int, int>& ink) { return ink.first - cell.left(); };
    const auto after = [&cell](const std::pair<int, int>& ink) { return cell.right() - ink.second; };
    const std::pair<int, int> plain_ink{InkColumns(picture.image, picture.messages[0])};
    QVERIFY2(plain_ink.first >= 0 && before(plain_ink) < after(plain_ink), where(plain_ink));
    for (size_t i = 0; i < samples.size(); ++i) {
        const int row{int(2 * i + 1)};
        QVERIFY(SameRow(picture, row, 0, {picture.messages[row], picture.sizes[row]}));
        QVERIFY(SameRow(picture, row - 1, 0, {}));
        QVERIFY(SameRow(picture, row + 1, 0, {}));
        QVERIFY(!SameRow(picture, row, 0, {picture.sizes[row]}));
        const std::pair<int, int> ink{InkColumns(picture.image, picture.messages[row])};
        QVERIFY2(ink.first >= 0, where(ink));
        if (samples[i].second == Side::LEFT) QVERIFY2(before(ink) < after(ink), where(ink));
        if (samples[i].second == Side::RIGHT) QVERIFY2(after(ink) < before(ink), where(ink));
        if (samples[i].second == Side::BOTH) QVERIFY2(before(ink) < 20 && after(ink) < 20, where(ink));
    }
}

//! A message of stacked combining marks, which rise and fall far beyond a line, changes no pixel outside its cell
//! (but its size cell), in one picture with plain rows above and below it.
void FextViewTests::marksClipped()
{
    std::string marks{"Z"};
    for (int i = 0; i < 5; ++i) marks += "\xcc\xb6\xcc\xb7\xcc\xb8\xcc\xb9\xcd\x81\xcd\x82\xcc\x96\xcc\x97\xcc\x98";
    marks += "a";
    const RowsPicture picture{RenderRows({"Z", marks, "Z"})};
    QVERIFY(!SameRow(picture, 1, 0, {picture.sizes[1]}));
    QVERIFY(SameRow(picture, 1, 0, {picture.messages[1], picture.sizes[1]}));
    QVERIFY(SameRow(picture, 2, 0, {}));
}

//! An exception in any guarded place of the tab's code (the model's answers to the view, the painting of a cell,
//! the table's own handling, the page's slots, a loader job, the passing on of a notification) is caught: it
//! writes one line to the log, the place gives its neutral value, and the tab goes on working.
void FextViewTests::throwingOverrides()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 9);
    record.Show({{0, 9}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), MessageTexts(0, 9));
    // A testing setup starts the debug log, so that its lines reach the callback of LogLines (made after it, so
    // that it goes first).
    const BasicTestingSetup setup{CBaseChainParams::REGTEST};
    opreturn::test::LogLines log;
    fext::GuardTestHookRef() = &ThrowOnce;
    int32_t height{10};
    // A new block afterwards: the tab still follows the index.
    const auto block_arrives = [&] {
        AddMessage(record, height, 0, strprintf("message %d", height), uint32_t(height + 1));
        record.Show({{0, height}});
        record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {height, height}));
        ++height;
    };
    const std::vector<std::pair<fext::GuardPlace, std::function<void()>>> cases{
        {fext::GuardPlace::LIST_MODEL, [&] { QVERIFY(!f.model().index(0, Column::MESSAGE_COLUMN).data().isValid()); }},
        {fext::GuardPlace::LIST_PAINT, [&] { f.page->tableView()->viewport()->repaint(); }},
        {fext::GuardPlace::LIST_VIEW, [&] { block_arrives(); }},
        {fext::GuardPlace::PAGE, [&] { record.Notify(Change(RecordChange::STATUS)); }},
        {fext::GuardPlace::LOADER, [&] { record.Notify(Change(RecordChange::STATUS)); }},
        {fext::GuardPlace::NOTIFICATION, [&] { record.Notify(Change(RecordChange::STATUS)); }},
    };
    for (const auto& c : cases) {
        const std::string line{fext::FormatLogLine(fext::LogEvent::GUARD_CAUGHT, int64_t(c.first))};
        g_throw_at = int(c.first);
        c.second();
        QVERIFY2(WaitFor([] { return g_throw_at == -1; }), line.c_str());
        QVERIFY(f.settle());
        QCOMPARE(int(log.Containing(line).size()), 1);
        block_arrives();
        QVERIFY(f.settle());
        QCOMPARE(f.messages().last(), QString("message %1").arg(height - 1));
    }
    fext::GuardTestHookRef() = nullptr;
}

//! Notifications come from the index's own threads; the page takes them as queued calls on the GUI thread. One that
//! comes while a job reads, of a change the job's snapshot does not show, is not lost: the page reads again after.
void FextViewTests::notificationsFromOtherThreads()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 9);
    record.Show({{0, 9}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    std::thread worker([&record] {
        for (int32_t h = 10; h < 60; ++h) {
            AddMessage(record, h, 0, strprintf("message %d", h), uint32_t(h + 1));
            record.Show({{0, h}});
            record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {h, h}));
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
    });
    QVERIFY(WaitFor([&] { return f.model().rowCount() == 60; }));
    worker.join();
    QCOMPARE(f.messages(), MessageTexts(0, 59));

    std::atomic<bool> once{true};
    record.BeforeRead([&](const opreturn::VisibilityRef&) {
        if (!once.exchange(false)) return;
        AddMessage(record, 60, 0, "message 60", 61);
        record.Show({{0, 60}});
        record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {60, 60}));
    });
    record.Notify(Change(RecordChange::STATUS));
    QCOMPARE(f.messages(), MessageTexts(0, 60));
    QVERIFY(!once);
}

//! The page lets go of everything in the right order, whatever goes first: when the program quits while the loader
//! reads (and quits a second time), when the page goes while the loader reads, when the index's owner lets go of it
//! first, and while the index notifies from a thread of its own. The GUI thread never waits for the loader's read:
//! the loader thread holds the index until its read ends, then ends. Afterwards no listener is left with the index,
//! no loader thread runs, and nothing holds the index but its owner.
void FextViewTests::destroyedInEveryOrder()
{
    // A read held until another thread lets it go.
    struct HeldRead {
        std::atomic<bool> reading{false};
        std::atomic<bool> release{false};
        void Hold(FakeRecord& record)
        {
            record.BeforeRead([this](const opreturn::VisibilityRef&) {
                reading = true;
                while (!release) std::this_thread::sleep_for(std::chrono::milliseconds{1});
            });
        }
    };
    // The loader threads of earlier tests have ended.
    QVERIFY(WaitFor([] { return FextLoader::RunningThreads() == 0; }));
    for (const bool quit_first : {true, false}) {
        PageFixture f(false);
        AddMessages(*f.record, 0, 9);
        f.record->Show({{0, 9}});
        HeldRead held;
        held.Hold(*f.record);
        f.page->attachRecord(f.record);
        QVERIFY(WaitFor([&] { return held.reading.load(); }));
        QCOMPARE(int(FextLoader::RunningThreads()), 1);
        if (quit_first) {
            // As GuiMain's first exec() returns, while the node still runs: it returns while the read is held.
            QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit", Qt::DirectConnection));
            QVERIFY(!held.release);
            QVERIFY(!f.page->loaderRunning());
            QCOMPARE(int(f.record->Listeners()), 0);
            // And as its second exec() returns: nothing more happens.
            QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit", Qt::DirectConnection));
            f.page.reset();
        } else {
            f.page.reset();
            QVERIFY(!held.release);
        }
        // The loader thread still holds the index for its read.
        QCOMPARE(int(f.record.use_count()), 2);
        QCOMPARE(int(f.record->Listeners()), 0);
        if (quit_first) {
            held.release = true;
            QVERIFY(WaitFor([&] { return FextLoader::RunningThreads() == 0; }));
            QCOMPARE(int(f.record.use_count()), 1);
        } else {
            // The test lets go of the index too: the loader's reference is the last, and goes when its read ends.
            const std::weak_ptr<FakeRecord> weak{f.record};
            f.record.reset();
            QVERIFY(!weak.expired());
            held.release = true;
            QVERIFY(WaitFor([&] { return FextLoader::RunningThreads() == 0 && weak.expired(); }));
        }
    }
    {
        // The index's owner lets go first: the page keeps the index until it goes, and still reads.
        PageFixture f(false);
        AddMessages(*f.record, 0, 9);
        f.record->Show({{0, 9}});
        f.page->attachRecord(f.record);
        QCOMPARE(f.messages(), MessageTexts(0, 9));
        FakeRecord* const record{f.record.get()};
        const std::weak_ptr<FakeRecord> weak{f.record};
        f.record.reset();
        AddMessage(*record, 10, 0, "message 10", 11);
        record->Show({{0, 10}});
        record->Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {10, 10}));
        QCOMPARE(f.messages(), MessageTexts(0, 10));
        f.page.reset();
        QVERIFY(WaitFor([&] { return FextLoader::RunningThreads() == 0; }));
        QVERIFY(weak.expired());
    }
    {
        // Notifications from the index's thread while the page goes.
        PageFixture f(false);
        AddMessages(*f.record, 0, 9);
        f.record->Show({{0, 9}});
        f.record->SetMempool(true);
        f.page->attachRecord(f.record);
        QVERIFY(f.settle());
        std::atomic<bool> stop{false};
        const std::shared_ptr<FakeRecord> record{f.record};
        std::thread worker([&stop, record] {
            while (!stop) {
                record->Notify(Change(RecordChange::STATUS));
                record->PublishMempool();
            }
        });
        QTest::qWait(100);
        f.page.reset();
        QTest::qWait(50);
        stop = true;
        worker.join();
        QCOMPARE(int(record->Listeners()), 0);
        QVERIFY(WaitFor([&] { return FextLoader::RunningThreads() == 0; }));
    }
}

namespace {
/**
 * Makes a change, then handles the events until the page has settled (as PageFixture::settle: three times in a row
 * with nothing asked and no screen to tell), at most `timeout_ms`; returns the longest time one pass of the event
 * loop took meanwhile, in milliseconds: the longest the GUI thread could not paint.
 */
double LongestStall(FextPage& page, const std::function<void()>& change, int timeout_ms = 600000)
{
    change();
    QElapsedTimer total;
    total.start();
    double longest{0};
    int calm{0};
    while (calm < 3 && total.elapsed() < timeout_ms) {
        QElapsedTimer one;
        one.start();
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        longest = std::max(longest, one.nsecsElapsed() / 1e6);
        calm = page.messageModel()->settled() && !page.viewportPending() ? calm + 1 : 0;
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return longest;
}
} // namespace

//! Measurements with a history of a million messages: the first screen after the page gets the index, the time to
//! paint while scrolling a screen at a time, the memory of a window that holds every row, the time to paint a
//! screen of long messages of many marks, emoji sequences and Arabic, both on first draw and on repaint, and the longest
//! the GUI thread is busy when a window of a million rows is read again, loses half its rows, or is emptied. Run only
//! with FEXT_MEASURE set; it prints what it measured.
void FextViewTests::largeHistory()
{
    if (qEnvironmentVariableIsEmpty("FEXT_MEASURE")) QSKIP("set FEXT_MEASURE to measure");
    const int32_t heights{1000000};
    const auto record = std::make_shared<SyntheticRecord>(heights);
    QSettings().remove("fext/tableState");
    FextPage page;
    page.resize(1000, 680);
    page.show();
    QVERIFY(WaitFor([&] { return page.isVisible(); }));
    FextTableView& view{*page.tableView()};
    QScrollBar& bar{*view.verticalScrollBar()};
    const long memory_before{ResidentKiB()};

    // The first screen: from the index handed over to every row on the screen painted with its message.
    QElapsedTimer timer;
    timer.start();
    page.attachRecord(record);
    QVERIFY(WaitFor([&] {
        page.repaint();
        return bar.value() == bar.maximum() && ScreenRead(view);
    }));
    const qint64 first_screen_ms{timer.elapsed()};

    // Scrolling up a screen at a time through the window: the paint of each frame, and how many frames showed a
    // placeholder.
    std::vector<double> frames;
    int placeholder_frames{0};
    for (int step = 0; step < 300; ++step) {
        bar.setValue(bar.value() - view.viewport()->height());
        QCoreApplication::processEvents();
        timer.restart();
        view.viewport()->repaint();
        frames.push_back(timer.nsecsElapsed() / 1e6);
        if (!ScreenRead(view)) ++placeholder_frames;
    }
    std::sort(frames.begin(), frames.end());

    // A jump to the oldest message: the window grows at the top until it holds every row.
    timer.restart();
    QVERIFY(WaitFor([&] {
        bar.setValue(0);
        return page.messageModel()->rowCount() >= heights && page.messageModel()->settled();
    }, 600000));
    const qint64 whole_ms{timer.elapsed()};
    const long memory_after{ResidentKiB()};
    timer.restart();
    QVERIFY(WaitFor([&] { page.repaint(); return ScreenRead(view); }));
    const qint64 top_screen_ms{timer.elapsed()};

    // Down a screen at a time through the oldest rows, whose messages are long and each its own text: the paint of
    // each screen the first time it is drawn, with its cells read before (the view does not paint while they are
    // read).
    std::vector<double> long_frames, repaints;
    QWidget& viewport{*view.viewport()};
    for (int step = 0; step < 50; ++step) {
        viewport.setUpdatesEnabled(false);
        bar.setValue(bar.value() + viewport.height());
        QVERIFY(WaitFor([&] { return ScreenRead(view); }));
        QVERIFY(Screen(view).second < SyntheticRecord::LONG_ROWS);
        viewport.setUpdatesEnabled(true);
        timer.restart();
        viewport.repaint();
        long_frames.push_back(timer.nsecsElapsed() / 1e6);
        // Paint the same screen again while its lines are still in the delegate's cache.
        timer.restart();
        viewport.repaint();
        repaints.push_back(timer.nsecsElapsed() / 1e6);
    }
    std::sort(long_frames.begin(), long_frames.end());
    std::sort(repaints.begin(), repaints.end());
    // Formatted in the classic locale, whatever the test's locale.
    const std::string line{strprintf("FEXT measurement, %d messages: first screen %d ms; frames %d: median %.2f ms, max %.2f ms, with a placeholder %d; "
                "whole history in the window %d ms (%d reads); top screen after %d ms; memory %d KiB more; "
                "frames of 200 code points (marks, emoji, Arabic) %d: median %.2f ms, max %.2f ms; repaint median %.2f ms, max %.2f ms",
                heights, (long long)first_screen_ms, int(frames.size()), frames[frames.size() / 2], frames.back(), placeholder_frames,
                (long long)whole_ms, (unsigned long long)record->reads.load(), (long long)top_screen_ms, memory_after - memory_before,
                int(long_frames.size()), long_frames[long_frames.size() / 2], long_frames.back(), repaints[repaints.size() / 2], repaints.back())};
    qInfo("%s", line.c_str());
    page.shutdown();

    // Removals in a window of a million rows, with the test double of the index (it keeps its rows in memory, so
    // that blocks can be replaced and rows removed): the longest pass of the GUI thread's event loop while the page
    // takes in the change, when every block whose hash the window remembers was replaced (the whole window is read
    // again), when the older half of the rows goes below a new floor, and when the index is switched off.
    const auto fake = std::make_shared<FakeRecord>();
    AddMessages(*fake, 0, heights - 1);
    fake->Show({{0, heights - 1}});
    FextPage removals;
    removals.resize(1000, 680);
    removals.show();
    removals.attachRecord(fake);
    FextMessageModel& model{*removals.messageModel()};
    QScrollBar& removals_bar{*removals.tableView()->verticalScrollBar()};
    QVERIFY(WaitFor([&] {
        removals_bar.setValue(0);
        return model.rowCount() >= heights && model.settled();
    }, 600000));
    LongestStall(removals, [] {});
    const double reread_ms{LongestStall(removals, [&] {
        fake->RaiseRemovals();
        for (int32_t h = heights - 2 * int32_t(fext::BLOCK_HASHES); h < heights; ++h) fake->SetBlock(h, BlockId(uint32_t(heights + h)), 1700000000);
        fake->Show({{0, heights - 1}});
        fake->Notify(Change(RecordChange::STATUS));
    })};
    QCOMPARE(model.rowCount(), heights);
    const int32_t floor{heights / 2};
    // The double's rows below the new floor are erased only after the measured passes, which then hold the page's
    // work alone: the floor hides them from every read meanwhile, as the index's floor does, and the C library tidies
    // up after a free of so many small blocks at its next large request, which would fall into a measured pass.
    const double removed_ms{LongestStall(removals, [&] {
        fake->RaiseRemovals();
        fake->Show({{floor, heights - 1}}, floor);
        fake->Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::STATUS, {0, -1}, {0, floor - 1}));
    })};
    QCOMPARE(model.rowCount(), heights - floor + 1);
    const double off_ms{LongestStall(removals, [&] {
        fake->SetState(State::OFF);
        fake->Notify(Change(RecordChange::STATUS));
    })};
    QCOMPARE(model.rowCount(), 0);
    fake->EraseRows({0, floor - 1});
    qInfo("%s", strprintf("FEXT measurement, removals in a window of %d rows, the longest pass of the GUI thread's event loop: every remembered block "
                          "replaced (the whole window read again) %.1f ms; the older %d rows removed %.1f ms; the index switched off (%d rows) %.1f ms",
                          heights, reread_ms, floor, removed_ms, heights - floor + 1, off_ms).c_str());
    removals.shutdown();
}

namespace {
int CountText(const QStringList& texts, const QString& text)
{
    return int(texts.count(text));
}

//! The next widget after `widget` that Tab gives the focus to, within `page`.
QWidget* NextTabStop(QWidget* widget, QWidget* page)
{
    for (QWidget* next{widget->nextInFocusChain()}; next && next != widget; next = next->nextInFocusChain()) {
        if ((next->focusPolicy() & Qt::TabFocus) && next->isVisibleTo(page) && next->isEnabled() && page->isAncestorOf(next)) return next;
    }
    return nullptr;
}
} // namespace

//! The cell cache keeps the rows of the screen: a tall page (1,500 pixels, more than 40 rows on the screen) whose
//! rows came one block at a time, each with the cells of its own refresh, comes to rest and reads nothing more, with
//! every cell of the screen shown; and reading every row of them leaves no placeholder.
void FextViewTests::cacheKeepsTheScreen()
{
    PageFixture f(false);
    f.page->resize(1000, 1500);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 9);
    record.Show({{0, 9}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    for (int32_t h = 10; h < 80; ++h) {
        AddMessage(record, h, 0, strprintf("message %d", h), uint32_t(h + 1));
        record.Show({{0, h}});
        record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {h, h}));
        QVERIFY(f.settle());
    }
    const std::pair<int, int> screen{Screen(*f.page->tableView())};
    QVERIFY2(screen.second - screen.first >= 40, qPrintable(QString("%1 %2").arg(screen.first).arg(screen.second)));
    QSignalSpy changed{&f.model(), &QAbstractItemModel::dataChanged};
    const size_t reads{record.ReadSnapshots().size()};
    QTest::qWait(1000);
    QVERIFY(f.model().settled());
    QCOMPARE(record.ReadSnapshots().size(), reads);
    QCOMPARE(changed.count(), 0);
    const QStringList held{f.heldMessages()};
    for (int row = screen.first; row <= screen.second; ++row) QCOMPARE(held[row], QString("message %1").arg(row));
    QCOMPARE(f.messages(), MessageTexts(0, 79));
}

//! At its start the page reads the window's keys, the cells of its newest rows and the hashes of its newest blocks,
//! and nothing at the window's top: on every platform the view has scrolled to the newest end before it paints, so
//! the screen it tells the model, and the cells a paint asks for, are those of the newest end.
void FextViewTests::startReadsTheNewestEndOnly()
{
    PageFixture f(false);
    AddMessages(*f.record, 0, 5999);
    f.record->Show({{0, 5999}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), int(fext::GROW_KEYS));
    const QStringList held{f.heldMessages()};
    QCOMPARE(held.first(), QString(QChar(0x2026)));
    QCOMPARE(held.last(), QString{"message 5999"});
}

//! The tip block is replaced by one with two rows; the second row's transaction leaves the unconfirmed list
//! as mined, and the replaced block's transaction returns to it; the list's notification is handled before the
//! index's. Every message shows once after the list's notification, and after the index's.
void FextViewTests::tipReplacedWithMoreRows()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 4);
    record.AddRow({5, 0}, Script("old five"), Brief(90, 1700000005));
    record.Show({{0, 5}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(92, "new five b"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    QStringList texts{f.messages()};
    QCOMPARE(CountText(texts, "old five"), 1);
    QCOMPARE(CountText(texts, "new five b"), 1);
    record.RaiseRemovals();
    record.EraseRows({5, 5});
    record.AddRow({5, 0}, Script("new five a"), Brief(91, 1700000105));
    record.AddRow({5, 1}, Script("new five b"), Brief(92, 1700000105));
    record.SetBlock(5, BlockId(1005), 1700000105);
    record.Show({{0, 5}});
    record.PutUnconfirmed(Unconfirmed(90, "old five"));
    record.RemoveUnconfirmed(Txid(92), MempoolRemovalReason::CONFIRMED, BlockId(1005));
    record.PublishMempool();
    for (const bool index_heard : {false, true}) {
        if (index_heard) record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}, {5, 5}));
        texts = f.messages();
        QCOMPARE(CountText(texts, "old five"), 1);
        QCOMPARE(CountText(texts, "new five a"), 1);
        QCOMPARE(CountText(texts, "new five b"), 1);
        QCOMPARE(f.kinds(), QString{"MMMMMMMU"});
    }
}

//! The shortcut after a removal without a range: when the tip block is replaced and the list's notification comes
//! first (no range of removed heights is known yet), the block below it still stands, so only the tip's height is
//! read again, not the window.
void FextViewTests::shortcutReadsAboveTheStandingBlock()
{
    const auto fake = std::make_shared<FakeRecord>();
    const auto hooked = std::make_shared<HookedRecord>(fake);
    AddMessages(*fake, 0, 1999);
    fake->Show({{0, 1999}});
    fake->SetMempool(true);
    PageFixture f(false);
    f.page->attachRecord(hooked);
    QVERIFY(f.settle());
    const int rows{f.model().rowCount()};
    QVERIFY(rows >= 200);
    const uint64_t before{hooked->RowsRead()};
    fake->RaiseRemovals();
    fake->EraseRows({1999, 1999});
    AddMessage(*fake, 1999, 0, "new tip", 9999);
    fake->SetBlock(1999, BlockId(9999), 1700009999);
    fake->Show({{0, 1999}});
    fake->PublishMempool();
    QVERIFY(f.settle());
    QCOMPARE(f.messages().last(), QString{"new tip"});
    QCOMPARE(f.model().rowCount(), rows);
    const uint64_t read{hooked->RowsRead() - before};
    QVERIFY2(read < 10, qPrintable(QString::number(read)));
}

//! Three blocks of 150 rows each are replaced at the same heights, and a transaction of the lowest returns to
//! the unconfirmed list, whose notification is handled first; the user had looked at that block, so its old cells
//! are cached. The message shows once, as unconfirmed, and the block's cells are the new block's.
void FextViewTests::deepReorgReplacesStaleCells()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h < 10; ++h) {
        for (uint32_t r = 0; r < 150; ++r) AddMessage(record, h, r, strprintf("m %d.%d", h, r), uint32_t(h * 1000 + r + 1));
    }
    record.Show({{0, 9}});
    record.SetMempool(true);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextTableView& view{*f.page->tableView()};
    view.scrollTo(f.model().index(7 * 150, Column::MESSAGE_COLUMN), QAbstractItemView::PositionAtTop);
    QVERIFY(WaitFor([&] { return Cell(f.model(), 7 * 150, Column::MESSAGE_COLUMN) == "m 7.0"; }));
    QVERIFY(f.settle());
    record.RaiseRemovals();
    record.EraseRows({7, 9});
    for (int32_t h = 7; h < 10; ++h) {
        for (uint32_t r = 0; r < 150; ++r) AddMessage(record, h, r, strprintf("n %d.%d", h, r), uint32_t(100000 + h * 1000 + r + 1));
        record.SetBlock(h, BlockId(uint32_t(2000 + h)), 1700000100 + uint32_t(h));
    }
    record.Show({{0, 9}});
    record.PutUnconfirmed(Unconfirmed(7 * 1000 + 1, "m 7.0"));
    record.PublishMempool();
    for (const bool index_heard : {false, true}) {
        if (index_heard) record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {7, 9}, {7, 9}));
        const QStringList texts{f.messages()};
        QCOMPARE(CountText(texts, "m 7.0"), 1);
        QCOMPARE(f.kinds().count('U'), 1);
        QCOMPARE(texts[7 * 150], QString{"n 7.0"});
        QCOMPARE(CountText(texts, "n 9.149"), 1);
    }
}

//! A removal without a range, and the newest end read from after the block that stands. Blocks without messages lie
//! above the window's newest message; two of them are replaced, and one of the new blocks holds a message that the
//! list lets go as mined; the list's notification is handled first. The window reads its newest end again from after
//! its newest block that stands, so the message shows once.
void FextViewTests::emptyTipBlocksReplaced()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 5);
    record.Show({{0, 8}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(77, "in new block 7"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    QCOMPARE(CountText(f.messages(), "in new block 7"), 1);
    record.RaiseRemovals();
    record.EraseRows({7, 8});
    record.AddRow({7, 0}, Script("in new block 7"), Brief(77, 1700000107));
    record.SetBlock(7, BlockId(1007), 1700000107);
    record.SetBlock(8, BlockId(1008), 1700000108);
    record.Show({{0, 8}});
    record.RemoveUnconfirmed(Txid(77), MempoolRemovalReason::CONFIRMED, BlockId(1007));
    record.PublishMempool();
    for (const bool index_heard : {false, true}) {
        if (index_heard) record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {7, 8}, {7, 8}));
        const QStringList texts{f.messages()};
        QCOMPARE(CountText(texts, "in new block 7"), 1);
        QCOMPARE(f.kinds(), QString{"MMMMMMM"});
    }
}

//! The two newest blocks, of 200 rows each, are replaced by blocks of one row; a transaction of the older one
//! returns to the list, whose notification is handled first. One row at each height, and no message twice, before
//! the index's notification and after it.
void FextViewTests::busyBlocksReplacedByOneRow()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 9);
    for (int32_t h = 10; h < 12; ++h) {
        for (uint32_t r = 0; r < 200; ++r) AddMessage(record, h, r, strprintf("b %d.%d", h, r), uint32_t(h * 1000 + r + 1));
    }
    record.Show({{0, 11}});
    record.SetMempool(true);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), 410);
    record.RaiseRemovals();
    record.EraseRows({10, 11});
    for (int32_t h = 10; h < 12; ++h) {
        AddMessage(record, h, 0, strprintf("one at %d", h), uint32_t(50000 + h));
        record.SetBlock(h, BlockId(uint32_t(3000 + h)), 1700000200 + uint32_t(h));
    }
    record.Show({{0, 11}});
    record.PutUnconfirmed(Unconfirmed(10 * 1000 + 1, "b 10.0"));
    record.PublishMempool();
    for (const bool index_heard : {false, true}) {
        if (index_heard) record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {10, 11}, {10, 11}));
        const QStringList texts{f.messages()};
        const QStringList expected{MessageTexts(0, 9) + QStringList{"one at 10", "one at 11", "b 10.0"}};
        QCOMPARE(texts, expected);
        QCOMPARE(f.kinds(), QString{"MMMMMMMMMMMMU"});
    }
}

//! Results are applied in the order their jobs took their snapshots: a refresh result older than the one
//! applied last is dropped. Handed to the page again: a result of an older snapshot of the index (it would bring
//! back the gap row of a hole since covered), and a result of the same snapshot of the index but an older one of the
//! unconfirmed list (it would take away the newest unconfirmed row).
void FextViewTests::olderResultAfterNewer()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 4);
    AddMessages(record, 6, 6);
    record.Show({{0, 4}, {6, 6}});
    record.SetMempool(true);
    f.model().keepWindowResultForTest(true);
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), (MessageTexts(0, 4) + QStringList{"History not read yet: blocks 5 to 5"} + MessageTexts(6, 6)));
    record.PutUnconfirmed(Unconfirmed(50, "newer"));
    record.PublishMempool();
    QVERIFY(f.settle());
    const FextJobResultPtr older_index{f.model().lastWindowResultForTest()};
    QVERIFY(older_index && older_index->kind == FextJob::Kind::REFRESH && !older_index->from_newest);
    QCOMPARE(older_index->unconfirmed.size(), size_t{1});
    AddMessages(record, 5, 5);
    record.Show({{0, 6}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}));
    QStringList expected{MessageTexts(0, 6) + QStringList{"newer"}};
    QCOMPARE(f.messages(), expected);
    QVERIFY(older_index->visibility->generation < f.model().lastWindowResultForTest()->visibility->generation);
    f.page->onLoaderResult(older_index);
    QCOMPARE(f.messages(), expected);
    QCOMPARE(f.kinds(), QString{"MMMMMMMU"});

    const FextJobResultPtr older_list{f.model().lastWindowResultForTest()};
    record.PutUnconfirmed(Unconfirmed(51, "newest"));
    record.PublishMempool();
    expected << "newest";
    QCOMPARE(f.messages(), expected);
    const FextJobResultPtr newer_list{f.model().lastWindowResultForTest()};
    QCOMPARE(older_list->visibility->generation, newer_list->visibility->generation);
    QCOMPARE(older_list->mempool_epoch, newer_list->mempool_epoch);
    QVERIFY(older_list->mempool_sequence < newer_list->mempool_sequence);
    f.page->onLoaderResult(older_list);
    QCOMPARE(f.messages(), expected);
    QCOMPARE(f.kinds(), QString{"MMMMMMMUU"});
}

/**
 * A window read that fails. Once (the index's own read then works): the list fills by itself, without a
 * notification. For good, at a new row: that height shows a failed row (Enter reads it again) and everything else
 * goes on: later blocks, an unconfirmed message, a replaced block. For good, deep in a long history: the window grows
 * past it as the screen nears its top.
 */
void FextViewTests::windowReadFails()
{
    {
        PageFixture f(false);
        AddMessages(*f.record, 0, 9);
        f.record->Show({{0, 9}});
        f.record->FailNext(FakeRecord::Read::ROWS);
        f.page->attachRecord(f.record);
        QVERIFY(WaitFor([&] { return f.model().rowCount() == 10; }, 2500));
        QCOMPARE(f.messages(), MessageTexts(0, 9));
    }
    // A failed row stands for every message of its block, and names the block.
    const auto failed = [](int32_t height) { return QString("The messages of block %1 could not be read. Try again.").arg(Num(height)); };
    {
        PageFixture f(false);
        FakeRecord& record{*f.record};
        AddMessages(record, 0, 9);
        record.Show({{0, 9}});
        record.SetMempool(true);
        f.page->attachRecord(f.record);
        QCOMPARE(f.messages(), MessageTexts(0, 9));
        AddMessage(record, 10, 0, "message 10", 11);
        record.FailRow({10, 0});
        record.Show({{0, 10}});
        record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {10, 10}));
        QCOMPARE(f.messages(), MessageTexts(0, 9) + QStringList{failed(10)});
        QCOMPARE(f.kinds(), QString{"MMMMMMMMMMF"});
        QCOMPARE(Cell(f.model(), 10, Column::STATE_COLUMN, Qt::AccessibleTextRole), failed(10));
        QCOMPARE(Cell(f.model(), 10, Column::STATE_COLUMN, Qt::ToolTipRole), QString{"Press Enter to read it again"});
        QCOMPARE(f.page->tableView()->columnSpan(10, 0), int(Column::COLUMN_COUNT));
        QVERIFY(!Shown(*f.page, FAILED));
        for (int32_t h = 11; h <= 12; ++h) {
            AddMessage(record, h, 0, strprintf("message %d", h), uint32_t(h + 1));
            record.Show({{0, h}});
            record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {h, h}));
        }
        record.PutUnconfirmed(Unconfirmed(500, "waiting"));
        record.PublishMempool();
        record.RaiseRemovals();
        record.EraseRows({9, 9});
        AddMessage(record, 9, 0, "other nine", 1009);
        record.SetBlock(9, BlockId(1009), 1700000109);
        record.Show({{0, 12}});
        record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {9, 9}, {9, 9}));
        QCOMPARE(f.messages(), (MessageTexts(0, 8) + QStringList{"other nine", failed(10), "message 11", "message 12", "waiting"}));
        // Enter on the failed row reads it again; once the row can be read, it shows.
        record.Repair({10, 0});
        FextTableView& view{*f.page->tableView()};
        view.setCurrentIndex(f.model().index(10, 0));
        QTest::keyClick(&view, Qt::Key_Return);
        QCOMPARE(f.messages(), (MessageTexts(0, 8) + QStringList{"other nine", "message 10", "message 11", "message 12", "waiting"}));
    }
    {
        PageFixture f(false);
        FakeRecord& record{*f.record};
        AddMessages(record, 0, 5999);
        record.FailRow({3000, 0});
        record.Show({{0, 5999}});
        f.page->attachRecord(f.record);
        QVERIFY(f.settle());
        FextTableView& view{*f.page->tableView()};
        QVERIFY(WaitFor([&] {
            view.verticalScrollBar()->setValue(0);
            return f.model().rowCount() == 6000 && f.model().settled();
        }, 20000));
        QCOMPARE(f.model().kindAt(3000), FextMessageModel::RowKind::FAILED);
        QCOMPARE(Cell(f.model(), 3000, Column::STATE_COLUMN), failed(3000));
        QCOMPARE(Cell(f.model(), 0, Column::MESSAGE_COLUMN), QString{"message 0"});
    }
    {
        // Once, where nothing can be stepped past: the refresh after a removal without a range fails in its read
        // of the newest end. What the snapshot no longer shows goes all the same, before the refresh is tried
        // again a second later.
        PageFixture f(false);
        FakeRecord& record{*f.record};
        AddMessages(record, 0, 9);
        record.Show({{0, 9}});
        record.SetMempool(true);
        f.model().keepWindowResultForTest(true);
        f.page->attachRecord(f.record);
        QCOMPARE(f.messages(), MessageTexts(0, 9));
        record.RaiseRemovals();
        record.EraseRows({7, 9});
        record.Show({{0, 6}});
        record.FailNext(FakeRecord::Read::ROWS);
        record.PublishMempool();
        QVERIFY(WaitFor([&] {
            const FextJobResultPtr result{f.model().lastWindowResultForTest()};
            return result && result->failed;
        }));
        QCOMPARE(f.model().rowCount(), 7);
        QVERIFY(f.settle());
        QCOMPARE(f.messages(), MessageTexts(0, 6));
    }
}

//! A refresh reads the heights the index removed rows of only between the window's ends: a removed range that is a
//! hull from the oldest height to the tip, with a window of 2,048 rows in a history of 20,000, reads about the
//! window's rows (a slice of a scan that ends on its time limit reads the rest of its batch again), not the history.
void FextViewTests::removedRangesCutToTheWindow()
{
    const auto fake = std::make_shared<FakeRecord>();
    const auto hooked = std::make_shared<HookedRecord>(fake);
    AddMessages(*fake, 0, 19999);
    fake->Show({{0, 19999}});
    PageFixture f(false);
    f.page->attachRecord(hooked);
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), int(fext::GROW_KEYS));
    const uint64_t before{hooked->RowsRead()};
    fake->RaiseRemovals();
    fake->EraseRows({19999, 19999});
    AddMessage(*fake, 19999, 0, "new tip", 99999);
    fake->SetBlock(19999, BlockId(99999), 1700099999);
    fake->Show({{0, 19999}});
    fake->Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {19999, 19999}, {0, 19999}));
    QVERIFY(f.settle());
    const uint64_t read{hooked->RowsRead() - before};
    QVERIFY2(read < 8000, qPrintable(QString::number(read)));
    QCOMPARE(f.messages().last(), QString{"new tip"});
    QCOMPARE(f.model().rowCount(), int(fext::GROW_KEYS));
}

//! A result's rows and gap rows that lie together go in with one insert: here a history of 10,000 covered heights
//! with a gap between each two (the most ranges a snapshot holds), whose first window and whose growth at the top
//! each insert one run. (Qt updates every span at every insert, so an insert per gap row would cost seconds.)
void FextViewTests::gapRowsInOneInsert()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    std::vector<opreturn::HeightRange> coverage;
    for (int32_t i = 0; i < 10000; ++i) {
        AddMessage(record, 2 * i, 0, strprintf("message %d", 2 * i), uint32_t(2 * i + 1));
        coverage.push_back({2 * i, 2 * i});
    }
    record.Show(coverage);
    QSignalSpy inserted{&f.model(), &QAbstractItemModel::rowsInserted};
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    QCOMPARE(inserted.count(), 1);
    const int rows{f.model().rowCount()};
    QCOMPARE(rows, 2 * int(fext::GROW_KEYS) - 1);
    // Grown at the top by one slice: one more insert.
    inserted.clear();
    f.page->tableView()->scrollToTop();
    QVERIFY(WaitFor([&] { return f.model().rowCount() > rows && f.model().settled(); }));
    QCOMPARE(inserted.count(), 1);
    QCOMPARE(f.model().rowCount(), 4 * int(fext::GROW_KEYS) - 1);
}

//! The unconfirmed rows that come with one refresh go in with one insert for each run of them.
void FextViewTests::unconfirmedInsertsInRuns()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 0);
    record.Show({{0, 0}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(10, "first"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), 2);
    QSignalSpy inserted{&f.model(), &QAbstractItemModel::rowsInserted};
    for (uint32_t i = 0; i < 250; ++i) record.PutUnconfirmed(Unconfirmed(1000 + i, "more"));
    record.PublishMempool();
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), 252);
    QCOMPARE(inserted.count(), 1);
}

//! When the unconfirmed list is switched off and on again, what the loader remembered of its entries is forgotten:
//! an entry with the same transaction and sequence number in the new epoch shows as it is now.
void FextViewTests::listSwitchedOffAndOnForgetsEntries()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 4);
    record.Show({{0, 4}});
    record.SetMempool(true);
    opreturn::MempoolEntry first{Unconfirmed(600, "epoch one")};
    first.first_seen = 1800000000;
    record.PutUnconfirmed(first);
    record.PublishMempool();
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages().last(), QString{"epoch one"});
    // Off and on again with no job in between: the loader is held in a read while both happen.
    std::atomic<bool> hold{true};
    std::atomic<bool> held{false};
    record.BeforeRead([&](const opreturn::VisibilityRef&) {
        held = true;
        while (hold) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    });
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return held.load(); }));
    record.SetMempool(false);
    record.SetMempool(true);
    opreturn::MempoolEntry second{Unconfirmed(600, "epoch two")};
    second.first_seen = 1900000000;
    record.PutUnconfirmed(second);
    record.PublishMempool();
    record.BeforeRead(nullptr);
    hold = false;
    QCOMPARE(f.messages().last(), QString{"epoch two"});
    QCOMPARE(Cell(f.model(), f.model().rowCount() - 1, Column::TIME_COLUMN), GUIUtil::dateTimeStr(1900000000));
}

//! attachRecord leaves the page as it was when anything in it throws (here the loader thread cannot be started): no
//! listener with the index, no loader, no thread counted, the opening banner; a later attachRecord works.
void FextViewTests::attachThrowsLeavesNothing()
{
    PageFixture f(false);
    AddMessages(*f.record, 0, 9);
    f.record->Show({{0, 9}});
    QVERIFY(WaitFor([] { return FextLoader::RunningThreads() == 0; }));
    fext::TestFaultRef() = fext::TestFault::LOADER_STARTED;
    bool thrown{false};
    try {
        f.page->attachRecord(f.record);
    } catch (const std::exception&) {
        thrown = true;
    }
    fext::TestFaultRef() = fext::TestFault::NONE;
    QVERIFY(thrown);
    QCOMPARE(int(f.record->Listeners()), 0);
    QVERIFY(!f.page->loaderRunning());
    QCOMPARE(int(FextLoader::RunningThreads()), 0);
    QCOMPARE(int(f.record.use_count()), 1);
    QVERIFY(Shown(*f.page, OPENING));
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), MessageTexts(0, 9));
    QVERIFY(!Shown(*f.page, OPENING));
}

//! A loader that was stopped makes nothing of a read that returns afterwards: the row of a read held while the page
//! goes is never made (making it would use the node's chain parameters, which may be gone at the end of the
//! program). And the program's wait for loader threads after the GUI has ended gives up after its limit.
void FextViewTests::stoppedLoaderMakesNoRow()
{
    const auto fake = std::make_shared<FakeRecord>();
    const auto hooked = std::make_shared<HookedRecord>(fake);
    AddMessages(*fake, 0, 9);
    fake->Show({{0, 9}});
    PageFixture f(false);
    f.page->attachRecord(hooked);
    QCOMPARE(f.messages(), MessageTexts(0, 9));
    std::atomic<bool> reading{false};
    std::atomic<bool> release{false};
    hooked->BeforeReadRow([&] {
        reading = true;
        while (!release) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    });
    // A cell read again: its ROWS job is held inside readRow.
    RecordChange update{Change(RecordChange::ROWS_UPDATED)};
    update.updated = {9, 9};
    fake->Notify(update);
    // The cell is asked for as a paint would ask (not every platform paints).
    QVERIFY(WaitFor([&] {
        Cell(f.model(), 9, Column::MESSAGE_COLUMN);
        return reading.load();
    }));
    f.page->shutdown();
    const uint64_t made{FextLoader::RowsMade()};
    QVERIFY(!FextLoader::WaitForThreads(std::chrono::milliseconds{100}));
    release = true;
    QVERIFY(FextLoader::WaitForThreads(std::chrono::seconds{5}));
    QCOMPARE(FextLoader::RowsMade(), made);
}

/**
 * The columns keep MESSAGE_SHARE of the table for the message: Size and Fee are hidden while the others would leave
 * it less, then Paid by is shortened; below 700 pixels Paid by is short whatever. At a small font on a wide page
 * nothing is hidden; at a large font on a narrow page both happen. The columns the user hid stay hidden.
 */
void FextViewTests::columnsMakeRoomForTheMessage()
{
    // Below 700 pixels Paid by is short whatever room the other columns leave: here the user narrowed Time and
    // Block, so that the message has its share with Paid by long on a page just below 700 pixels as on one just
    // above.
    for (const int width : {690, 710}) {
        PageFixture f(false);
        f.page->resize(800, 680);
        AddMessages(*f.record, 0, 9);
        f.record->Show({{0, 9}});
        f.page->attachRecord(f.record);
        QCOMPARE(f.messages(), MessageTexts(0, 9));
        f.page->tableView()->horizontalHeader()->resizeSection(Column::TIME_COLUMN, 40);
        f.page->tableView()->horizontalHeader()->resizeSection(Column::BLOCK_COLUMN, 40);
        f.page->resize(width, 680);
        QVERIFY(f.settle());
        QCOMPARE(f.model().shortPayers(), width < 700);
        QVERIFY(f.page->tableView()->horizontalHeader()->sectionSize(Column::MESSAGE_COLUMN) * 100 >= f.page->tableView()->viewport()->width() * 40);
    }
    for (const int points : {9, 24}) {
        for (const int width : {1600, 650}) {
            PageFixture f(false);
            QFont font{f.page->font()};
            font.setPointSize(points);
            f.page->setFont(font);
            f.page->resize(width, 680);
            AddMessages(*f.record, 0, 9);
            f.record->Show({{0, 9}});
            f.page->attachRecord(f.record);
            QCOMPARE(f.messages(), MessageTexts(0, 9));
            const FextTableView& view{*f.page->tableView()};
            const QHeaderView& header{*view.horizontalHeader()};
            const bool size_fee_hidden{header.isSectionHidden(Column::SIZE_COLUMN) && header.isSectionHidden(Column::FEE_RATE_COLUMN)};
            const QString where{QString("%1 points, %2 pixels").arg(points).arg(width)};
            // The message keeps its share of the page whatever the font and width.
            QVERIFY2(header.sectionSize(Column::MESSAGE_COLUMN) * 100 >= view.viewport()->width() * 40 - 100, qPrintable(where));
            QVERIFY2(view.horizontalScrollBar()->maximum() == 0, qPrintable(where));
            QVERIFY2(!f.model().shortPayers() || size_fee_hidden || width < 700, qPrintable(where));
            if (width < 700) QVERIFY2(f.model().shortPayers(), qPrintable(where));
            if (points == 9 && width == 1600) QVERIFY2(!size_fee_hidden && !f.model().shortPayers(), qPrintable(where));
            if (points == 24 && width == 650) QVERIFY2(size_fee_hidden, qPrintable(where));
            // The columns follow the font: on a wide page each shows its text whole.
            if (width == 1600) {
                const QFontMetrics metrics{view.font()};
                QVERIFY2(header.sectionSize(Column::TIME_COLUMN) > GUIUtil::TextWidth(metrics, Cell(f.model(), 0, Column::TIME_COLUMN)), qPrintable(where));
                QVERIFY2(header.sectionSize(Column::BLOCK_COLUMN) > GUIUtil::TextWidth(metrics, f.model().headerData(Column::BLOCK_COLUMN, Qt::Horizontal).toString()), qPrintable(where));
            }
            // The state column is as wide as a row is high (an icon), whatever the style's minimum of a column.
            QVERIFY2(header.sectionSize(Column::STATE_COLUMN) <= std::max(24, fext::RowHeight(view.font())), qPrintable(where));
            for (const int column : {Column::TRANSACTION_COLUMN, Column::OUTPUT_COLUMN, Column::BURNED_COLUMN}) QVERIFY(header.isSectionHidden(column));
            if (points == 24 && width == 650) Shot(*f.page, "page-650-pixels-24-points");
        }
    }
}

namespace {
//! A dark palette, as a desktop's dark theme sets it.
QPalette DarkPalette(QPalette palette)
{
    const QColor text{230, 230, 230};
    const QColor dim{130, 130, 130};
    palette.setColor(QPalette::Window, QColor(40, 40, 40));
    palette.setColor(QPalette::WindowText, text);
    palette.setColor(QPalette::Base, QColor(30, 30, 30));
    palette.setColor(QPalette::AlternateBase, QColor(45, 45, 45));
    palette.setColor(QPalette::Text, text);
    palette.setColor(QPalette::Button, QColor(50, 50, 50));
    palette.setColor(QPalette::ButtonText, text);
    palette.setColor(QPalette::Highlight, QColor(42, 92, 150));
    palette.setColor(QPalette::HighlightedText, Qt::white);
    palette.setColor(QPalette::Light, QColor(70, 70, 70));
    palette.setColor(QPalette::Midlight, QColor(60, 60, 60));
    palette.setColor(QPalette::Mid, QColor(35, 35, 35));
    palette.setColor(QPalette::Dark, QColor(20, 20, 20));
    palette.setColor(QPalette::Shadow, Qt::black);
    for (const QPalette::ColorRole role : {QPalette::WindowText, QPalette::Text, QPalette::ButtonText}) palette.setColor(QPalette::Disabled, role, dim);
    return palette;
}

//! A page of every kind of row the list shows: a gap row, messages in Arabic and in Hebrew with Latin, a blank one,
//! hostile ones, one whose payer is one address of several, a long one, stacked marks, emoji, one that could not be
//! read, and two unconfirmed ones.
void FillShowcase(PageFixture& f)
{
    FakeRecord& record{*f.record};
    record.SetGapReason({0, 4}, GapReason::SKIPPED);
    AddMessage(record, 5, 0, "\xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7 \xd8\xa8\xd8\xa7\xd9\x84\xd8\xb9\xd8\xa7\xd9\x84\xd9\x85: 42", 5);
    AddMessage(record, 6, 0, "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d world 123 \xd7\xa2\xd7\x95\xd7\x9c\xd7\x9d", 6);
    AddMessage(record, 7, 0, std::string(40, ' '), 7);
    AddMessage(record, 8, 0, "<b>bold</b> <a href=\"https://example.com\">link</a> \xe2\x80\xaereversed\xe2\x80\xac", 8);
    opreturn::TxBrief several{Brief(9, 1700000009)};
    several.n_in = 4;
    record.AddRow({9, 0}, Script("paid from four inputs"), several);
    AddMessage(record, 10, 0, std::string("A long message: ") + std::string(300, 'w'), 10);
    std::string marks;
    for (const char letter : std::string{"Zalgo text"}) marks += letter + std::string{"\xcc\x81\xcc\x88\xcc\xa3\xcc\xb0"};
    AddMessage(record, 11, 0, marks, 11);
    AddMessage(record, 12, 0, "\xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x91\xa7 \xf0\x9f\x87\xa9\xf0\x9f\x87\xaa \xf0\x9f\x91\x8d\xf0\x9f\x8f\xbd", 12);
    AddMessage(record, 13, 0, "read again later", 13);
    AddMessage(record, 14, 0, "the newest confirmed message", 14);
    record.Show({{5, 14}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "an unconfirmed message"));
    record.PutUnconfirmed(Unconfirmed(501, "another one"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    f.messages();
    record.FailRow({13, 0});
    RecordChange update{Change(RecordChange::ROWS_UPDATED)};
    update.updated = {13, 13};
    record.Notify(update);
}
} // namespace

//! Each kind of row on one page in the sets the pictures show: the normal size, 16 points, a dark palette, and
//! pages of 800 and 600 pixels. In each the message column keeps its share of the page, and its header is not cut.
void FextViewTests::pictureSets()
{
    struct Set {
        const char* name;
        int points;
        bool dark;
        int width;
    };
    for (const Set& set : {Set{"set-normal", 0, false, 1000}, Set{"set-16-points", 16, false, 1000}, Set{"set-dark-palette", 0, true, 1000},
                           Set{"set-16-points-dark-palette", 16, true, 1000}, Set{"set-800-pixels", 0, false, 800}, Set{"set-600-pixels", 0, false, 600}}) {
        PageFixture f(false);
        if (set.points) {
            QFont font{f.page->font()};
            font.setPointSize(set.points);
            f.page->setFont(font);
        }
        if (set.dark) f.page->setPalette(DarkPalette(f.page->palette()));
        f.page->resize(set.width, 680);
        FillShowcase(f);
        QVERIFY(WaitFor([&] { return Cell(f.model(), f.model().rowCount() - 4, Column::PAID_BY_COLUMN) == "This message could not be read. Try again."; }));
        QVERIFY(f.settle());
        QCOMPARE(f.kinds(), QString{"GMMMMMMMMMMUU"});
        const FextTableView& view{*f.page->tableView()};
        const QHeaderView& header{*view.horizontalHeader()};
        QVERIFY2(header.sectionSize(Column::MESSAGE_COLUMN) * 100 >= view.viewport()->width() * 40 - 100, set.name);
        const QString title{f.model().headerData(Column::MESSAGE_COLUMN, Qt::Horizontal).toString()};
        QVERIFY2(header.sectionSize(Column::MESSAGE_COLUMN) > GUIUtil::TextWidth(header.fontMetrics(), title), set.name);
        Shot(*f.page, set.name);
    }
}

//! A row read by a job asked before an update of its height was handled may lack what the update brought (here who
//! paid and the fee), so it is not kept but read again.
void FextViewTests::rowReadBeforeAnUpdateIsReadAgain()
{
    const auto fake = std::make_shared<FakeRecord>();
    const auto hooked = std::make_shared<HookedRecord>(fake);
    opreturn::TxBrief pending{Brief(1, 1700000000)};
    pending.fee = -1;
    pending.paid_by_kind = opreturn::PaidByKind::PENDING;
    pending.paid_by.clear();
    fake->AddRow({0, 0}, Script("fee to come"), pending);
    fake->Show({{0, 0}});
    PageFixture f(false);
    f.page->attachRecord(hooked);
    QCOMPARE(f.messages(), QStringList{"fee to come"});
    // The cell is read again (an update that brings nothing), and that read is held after it has read the old row
    // until the row's coin is known and the index has said so.
    std::atomic<bool> read{false};
    std::atomic<bool> release{false};
    hooked->AfterReadRow([&] {
        read = true;
        while (!release) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    });
    RecordChange update{Change(RecordChange::ROWS_UPDATED)};
    update.updated = {0, 0};
    fake->Notify(update);
    QVERIFY(WaitFor([&] {
        Cell(f.model(), 0, Column::MESSAGE_COLUMN);
        return read.load();
    }));
    fake->AddRow({0, 0}, Script("fee to come"), Brief(1, 1700000000));
    fake->Notify(update);
    QTest::qWait(200);
    release = true;
    QVERIFY(WaitFor([&] { return Cell(f.model(), 0, Column::FEE_RATE_COLUMN) == "5.0"; }));
    QVERIFY(f.settle());
    QCOMPARE(Cell(f.model(), 0, Column::FEE_RATE_COLUMN), QString{"5.0"});
}

//! A message longer than the preview is cut at the last boundary of a grapheme cluster within PREVIEW_CODE_POINTS
//! code points (a letter and its marks stay together), and its cell is marked as cut (CutRole).
void FextViewTests::longMessageCutAtACluster()
{
    PageFixture f(false);
    // 199 letters, then a letter with three marks across the 200th code point, then more.
    std::string text(199, 'a');
    text += "e\xcc\x81\xcc\x82\xcc\x83";
    text += std::string(100, 'z');
    AddMessage(*f.record, 0, 0, text, 1);
    AddMessage(*f.record, 1, 0, "short", 2);
    f.record->Show({{0, 1}});
    f.page->attachRecord(f.record);
    const QStringList texts{f.messages()};
    QCOMPARE(texts[0], QString(199, QLatin1Char('a')));
    QVERIFY(f.model().index(0, Column::MESSAGE_COLUMN).data(FextMessageModel::CutRole).toBool());
    QVERIFY(!f.model().index(1, Column::MESSAGE_COLUMN).data(FextMessageModel::CutRole).toBool());
}

//! Typing on the list does not search it (a search would read the text of row after row, of millions): the current
//! row stays where it is.
void FextViewTests::typingDoesNotSearch()
{
    PageFixture f(false);
    AddMessages(*f.record, 0, 9);
    f.record->Show({{0, 9}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), MessageTexts(0, 9));
    FextTableView& view{*f.page->tableView()};
    view.setCurrentIndex(f.model().index(0, Column::MESSAGE_COLUMN));
    QTest::keyClicks(&view, "message 7");
    QCOMPARE(view.currentIndex().row(), 0);
}

/**
 * The column menu of the header lists the columns with ticks; a choice shows or hides a column and is saved, and a
 * page made later shows the columns so, at the widths the user gave them; a saved value of another type is ignored
 * (the defaults show).
 */
void FextViewTests::columnMenuAndSavedColumns()
{
    int time_width{0};
    {
        PageFixture f(false);
        AddMessages(*f.record, 0, 4);
        f.record->Show({{0, 4}});
        f.page->attachRecord(f.record);
        QCOMPARE(f.messages(), MessageTexts(0, 4));
        QHeaderView& header{*f.page->tableView()->horizontalHeader()};
        QVERIFY(header.isSectionHidden(Column::BURNED_COLUMN));
        // The menu opens on the header's request; its "Burned" item is chosen while it shows.
        QStringList items;
        QTimer::singleShot(100, [&] {
            QMenu* const menu{qobject_cast<QMenu*>(QApplication::activePopupWidget())};
            if (!menu) return;
            Shot(*menu, "column-menu");
            QAction* burned{nullptr};
            for (QAction* const action : menu->actions()) {
                items << action->text() + (action->isChecked() ? "+" : "-");
                if (action->text() == "Burned") burned = action;
            }
            if (!burned) {
                menu->close();
                return;
            }
            menu->setActiveAction(burned);
            QTest::keyClick(menu, Qt::Key_Return);
        });
        Q_EMIT header.customContextMenuRequested(QPoint(10, 5));
        const QStringList expected{"Time+", "Block+", "Paid by+", "Message+", "Size+", "Fee (atom/vB)+", "Transaction-", "Output-", "Burned-"};
        QCOMPARE(items, expected);
        QVERIFY(!header.isSectionHidden(Column::BURNED_COLUMN));
        // The user widens the Time column.
        time_width = header.sectionSize(Column::TIME_COLUMN) + 77;
        header.resizeSection(Column::TIME_COLUMN, time_width);
        f.page.reset();
    }
    {
        // A page made later (the next start) shows Burned and the Time column as wide as the user left it (not made
        // with the fixture, which forgets the saved columns).
        FextPage page;
        page.resize(1000, 680);
        QVERIFY(!page.tableView()->horizontalHeader()->isSectionHidden(Column::BURNED_COLUMN));
        QVERIFY(page.tableView()->horizontalHeader()->isSectionHidden(Column::OUTPUT_COLUMN));
        QCOMPARE(page.tableView()->horizontalHeader()->sectionSize(Column::TIME_COLUMN), time_width);
    }
    {
        QSettings().setValue("fext/tableState", QString("not a header's state"));
        FextPage page;
        page.resize(1000, 680);
        QVERIFY(page.tableView()->horizontalHeader()->isSectionHidden(Column::BURNED_COLUMN));
        QVERIFY(!page.tableView()->horizontalHeader()->isSectionHidden(Column::TIME_COLUMN));
        QSettings().remove("fext/tableState");
    }
}

//! What "Paid by", "Size" and "Burned" show: the kinds of payer that are not addresses, an address with the count of
//! the transaction's further inputs, sizes in B, kB and MB, and the burned value in the display unit (which reaches
//! every row when it changes).
void FextViewTests::payersSizesAndBurned()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    const auto brief = [](uint32_t n, opreturn::PaidByKind kind) {
        opreturn::TxBrief tx{Brief(n, 1700000000)};
        tx.paid_by_kind = kind;
        if (kind != opreturn::PaidByKind::SCRIPT) tx.paid_by.clear();
        return tx;
    };
    record.AddRow({0, 0}, Script("coinbase"), brief(1, opreturn::PaidByKind::COINBASE));
    record.AddRow({1, 0}, Script("peg-out"), brief(2, opreturn::PaidByKind::HOGEX));
    opreturn::TxBrief bare{brief(3, opreturn::PaidByKind::SCRIPT)};
    bare.paid_by = CScript() << OP_TRUE;
    record.AddRow({2, 0}, Script("bare"), bare);
    record.AddRow({3, 0}, Script("unknown"), brief(4, opreturn::PaidByKind::UNAVAILABLE));
    opreturn::TxBrief inputs{Brief(5, 1700000000)};
    inputs.n_in = 3;
    record.AddRow({4, 0}, Script(std::string(1500, 'k')), inputs);
    const std::vector<unsigned char> big{Script(std::string(1500000, 'm'))};
    const opreturn::ParsedScript parsed{opreturn::ParseOpReturn(big, opreturn::PARSE_FACTS)};
    opreturn::RowView burning;
    burning.key = {5, 0};
    burning.tx = Brief(6, 1700000000);
    burning.value = 123456;
    burning.flags = parsed.flags;
    burning.script_size = uint32_t(big.size());
    burning.data_size = uint32_t(parsed.data_size);
    record.AddView(burning, big);
    record.Show({{0, 5}});
    f.page->attachRecord(f.record);
    f.messages();
    QCOMPARE(Cell(f.model(), 0, Column::PAID_BY_COLUMN), QString{"new coins (coinbase)"});
    QCOMPARE(Cell(f.model(), 1, Column::PAID_BY_COLUMN), QString{"MWEB peg-out"});
    QCOMPARE(Cell(f.model(), 2, Column::PAID_BY_COLUMN), QString{"script"});
    QCOMPARE(Cell(f.model(), 3, Column::PAID_BY_COLUMN), QString{"not known"});
    const QString payer{Cell(f.model(), 4, Column::PAID_BY_COLUMN, FextMessageModel::PaidByRole)};
    QVERIFY(Cell(f.model(), 4, Column::PAID_BY_COLUMN).endsWith(" +2"));
    QVERIFY(Cell(f.model(), 4, Column::PAID_BY_COLUMN).startsWith(payer.left(FextMessageModel::SHORT_PAYER_HEAD)));
    QCOMPARE(Cell(f.model(), 0, Column::SIZE_COLUMN), QString{"8 B"});
    QCOMPARE(Cell(f.model(), 4, Column::SIZE_COLUMN), QString{"1.5 kB"});
    QCOMPARE(Cell(f.model(), 5, Column::SIZE_COLUMN), QString{"1.5 MB"});
    QCOMPARE(Cell(f.model(), 5, Column::BURNED_COLUMN), QString{});
    f.page->setAmountFormatter([](CAmount value) { return QString("%1 units").arg(value); });
    QVERIFY(f.settle());
    QCOMPARE(Cell(f.model(), 5, Column::BURNED_COLUMN), QString{"123456 units"});
    QCOMPARE(Cell(f.model(), 4, Column::BURNED_COLUMN), QString{});
}

//! Addresses and transaction ids are shown in the fixed-pitch font, where a look-alike character shows; the message
//! is not.
void FextViewTests::fixedPitchForAddressesAndIds()
{
    PageFixture f(false);
    AddMessages(*f.record, 0, 0);
    f.record->Show({{0, 0}});
    f.page->attachRecord(f.record);
    f.messages();
    for (const int column : {Column::PAID_BY_COLUMN, Column::TRANSACTION_COLUMN}) {
        // Set by the model (where the platform has no fixed-pitch font, the font it gives may equal the view's).
        const QVariant font{f.model().index(0, column).data(Qt::FontRole)};
        QVERIFY(font.isValid());
        QCOMPARE(font.value<QFont>(), fext::FixedPitchFont());
    }
    QVERIFY(!f.model().index(0, Column::MESSAGE_COLUMN).data(Qt::FontRole).isValid());
}

//! The loader reads the cells of the screen before it brings the window up to the index or grows it: a page of
//! cells asked after a refresh, while the loader is busy, is read before that refresh.
void FextViewTests::screenCellsReadFirst()
{
    const auto fake = std::make_shared<FakeRecord>();
    const auto hooked = std::make_shared<HookedRecord>(fake);
    AddMessages(*fake, 0, 5999);
    fake->Show({{0, 5999}});
    PageFixture f(false);
    f.page->attachRecord(hooked);
    QVERIFY(f.settle());
    // The loader is held in a read of cells near the window's top.
    std::atomic<bool> reading{false};
    std::atomic<bool> release{false};
    hooked->BeforeReadRow([&] {
        reading = true;
        while (!release) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    });
    QVERIFY(WaitFor([&] {
        Cell(f.model(), 10, Column::MESSAGE_COLUMN);
        return reading.load();
    }));
    // A refresh is asked, then the cells of rows further down.
    fake->Notify(Change(RecordChange::STATUS));
    QTest::qWait(100);
    Cell(f.model(), 1000, Column::MESSAGE_COLUMN);
    QTest::qWait(100);
    hooked->Log(true);
    release = true;
    QVERIFY(f.settle());
    const std::vector<std::string> calls{hooked->Calls()};
    const auto refresh = std::find(calls.begin(), calls.end(), "M");
    const auto cells = std::find_if(calls.begin(), calls.end(), [](const std::string& call) { return call != "M" && call != "B" && std::stoi(call) >= 4500; });
    QVERIFY(refresh != calls.end());
    QVERIFY(cells != calls.end());
    QVERIFY(cells < refresh);
}

//! Tab goes from the banners' buttons, above the table, through the buttons that switch the view and the More menu
//! to the table.
void FextViewTests::tabOrderFollowsThePage()
{
    PageFixture f(false);
    f.record->SetState(State::FAILED, FailReason::READ_FAILED);
    f.record->EditStatus([](opreturn::RecordStatus& status) { status.node_known = true; });
    f.page->attachRecord(f.record);
    QVERIFY(WaitFor([&] { return Shown(*f.page, FAILED); }));
    QPushButton* const rebuild{Banner(*f.page, FAILED)->findChild<QPushButton*>()};
    QVERIFY(rebuild && rebuild->isEnabled());
    const QWidget* details{nullptr};
    for (const QPushButton* button : Banner(*f.page, FAILED)->findChildren<QPushButton*>()) {
        if (button->accessibleName() == "Details of the FEXT record") details = button;
    }
    QVERIFY(details);
    // Entering the page, Tab reaches the banner's buttons, then the search (its mode and its box), the buttons that
    // switch the view and the More menu, then the table, then its header (for the column menu), as they lie from top
    // to bottom, and then leaves the page.
    FextTableView* const view{f.page->tableView()};
    const QWidget* const table_button{f.page->findChild<QWidget*>(QStringLiteral("viewTableButton"))};
    const QWidget* const chat_button{f.page->findChild<QWidget*>(QStringLiteral("viewCardsButton"))};
    const QWidget* const more_button{f.page->findChild<QWidget*>(QStringLiteral("pageMenuButton"))};
    QVERIFY(table_button && chat_button && more_button);
    const auto name = [&](const QWidget* widget) {
        if (widget == f.page->searchBar()->modeBox()) return QString{"Search by"};
        if (widget == f.page->searchBar()->edit()) return QString{"Search box"};
        if (widget == table_button) return QString{"Table"};
        if (widget == chat_button) return QString{"Chat"};
        if (widget == more_button) return QString{"More"};
        if (widget == details) return QString{"Details"};
        return widget == rebuild ? QString{"Rebuild"} : widget == view ? QString{"table"} : widget == view->horizontalHeader() ? QString{"header"} : QString{widget->metaObject()->className()};
    };
    QStringList stops;
    QList<QWidget*> seen;
    for (QWidget* stop{NextTabStop(f.page.get(), f.page.get())}; stop && !seen.contains(stop); stop = NextTabStop(stop, f.page.get())) {
        seen << stop;
        stops << name(stop);
    }
    // The buttons are an exclusive group: once one of them had the focus, Qt lets Tab reach only the checked one
    // (Table), and whether one had it depends on the platform's window activation.
    QStringList expected{"Rebuild", "Details", "Search by", "Search box", "Table", "More", "table", "header"};
    if (chat_button->focusPolicy() & Qt::TabFocus) expected.insert(5, "Chat");
    QCOMPARE(stops, expected);
}

//! Copy (Ctrl+C) puts the current cell's text on the clipboard as plain text, the message as the list shows it, and
//! from Paid by the whole address, never its shortened form.
void FextViewTests::copyFromTheList()
{
    PageFixture f(false);
    AddMessages(*f.record, 0, 2);
    f.record->Show({{0, 2}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), MessageTexts(0, 2));
    FextTableView& view{*f.page->tableView()};
    view.setCurrentIndex(f.model().index(1, Column::MESSAGE_COLUMN));
    QTest::keyClick(&view, Qt::Key_C, Qt::ControlModifier);
    QCOMPARE(QApplication::clipboard()->text(), QString{"message 1"});
    QVERIFY(!QApplication::clipboard()->mimeData()->hasHtml());
    view.setCurrentIndex(f.model().index(1, Column::PAID_BY_COLUMN));
    QTest::keyClick(&view, Qt::Key_C, Qt::ControlModifier);
    const QString address{Cell(f.model(), 1, Column::PAID_BY_COLUMN, FextMessageModel::PaidByRole)};
    QVERIFY(address.size() > 25);
    QCOMPARE(QApplication::clipboard()->text(), address);
}

// ---- the details window, the transaction view, the row menu and copying ----

namespace {

//! The texts of the labels of a window, in the order of its children.
QStringList LabelTexts(QWidget& window)
{
    QStringList texts;
    for (const QLabel* label : window.findChildren<QLabel*>()) texts << label->text();
    return texts;
}

//! The details window of the list's row `row`, opened by the page's actions as Enter, a double click or the row
//! menu opens it (or the one already open, raised), once its worker has read the message.
FextMessageDialog* OpenDetails(PageFixture& f, int row)
{
    FextMessageActions& actions{*f.page->messageActions()};
    const FextRowData* const data{f.model().rowDataAt(row)};
    if (!data) return nullptr;
    const uint256 txid{data->txid};
    const uint32_t vout{data->vout};
    actions.showDetails(row);
    for (FextMessageDialog* const window : actions.detailsWindows()) {
        if (window->messageId().txid != txid || window->messageId().vout != vout) continue;
        return WaitFor([&] { return !window->reading(); }) ? window : nullptr;
    }
    return nullptr;
}

//! The transaction view of the list's row `row`, once read; `answer` answers the requests of the unconfirmed list
//! while it waits (an unconfirmed transaction comes from the mempool).
FextTransactionDialog* OpenTransaction(PageFixture& f, int row, bool answer = false)
{
    FextMessageActions& actions{*f.page->messageActions()};
    const FextRowData* const data{f.model().rowDataAt(row)};
    if (!data) return nullptr;
    const uint256 txid{data->txid};
    actions.showTransaction(row);
    for (FextTransactionDialog* const window : actions.transactionWindows()) {
        if (window->messageId().txid != txid) continue;
        const bool read{WaitFor([&] {
            if (answer) f.record->AnswerRequests();
            return !window->reading();
        })};
        return read ? window : nullptr;
    }
    return nullptr;
}

//! Shows the Hex tab of a details window, which gives the hex view its lines (in parts, one event each), and waits
//! until it shows them all.
bool ShowHexTab(FextMessageDialog& window)
{
    QTabWidget* const tabs{window.findChild<QTabWidget*>()};
    tabs->setCurrentWidget(window.hexView()->parentWidget());
    return WaitFor([&] { return window.hexShown(); });
}

//! A key of a P2PKH script and its address.
CScript KeyScript(uint32_t n)
{
    uint160 key;
    WriteLE32(key.begin(), n + 1000);
    return GetScriptForDestination(PKHash(key));
}

QString AddressOf(const CScript& script)
{
    CTxDestination destination;
    ExtractDestination(script, destination);
    return fext::AddressText(destination);
}

//! The transaction of a message row (height, txpos 0) as the index keeps it: `scripts` its OP_RETURN outputs (rows
//! 0, 1, ... of the height), then the payments `payments`, paid by the coins `coins`.
opreturn::TxView MakeTxView(int32_t height, uint32_t txid_n, const std::vector<std::vector<unsigned char>>& scripts,
                            const std::vector<std::pair<CAmount, CScript>>& payments, const std::vector<opreturn::TxInView>& coins)
{
    opreturn::TxView view;
    view.key = {height, 0};
    view.txid = Txid(txid_n);
    view.version = 2;
    view.size = 300;
    view.vsize = 250;
    view.weight = 1000;
    view.fee = 1000;
    view.vin = coins;
    for (size_t i = 0; i < scripts.size(); ++i) {
        opreturn::TxOutView out;
        out.is_row = true;
        out.row_n = uint32_t(i);
        out.script = CScript(scripts[i].begin(), scripts[i].end());
        out.script_size = uint32_t(scripts[i].size());
        view.vout.push_back(out);
    }
    for (const auto& payment : payments) {
        opreturn::TxOutView out;
        out.value = payment.first;
        out.script = payment.second;
        out.script_size = uint32_t(payment.second.size());
        view.vout.push_back(out);
    }
    if (scripts.size() > 1) view.tx_flags |= opreturn::TX_MULTI_OPRETURN;
    return view;
}

//! An input that spends a known coin of `script`.
opreturn::TxInView KnownCoin(uint32_t prev_n, CAmount value, const CScript& script, uint32_t height, bool coinbase = false)
{
    opreturn::TxInView in;
    in.prevout = COutPoint(Txid(prev_n), 1);
    in.spent_state = opreturn::SpentState::KNOWN;
    in.spent = Coin(CTxOut(value, script), int(height), coinbase, false);
    in.spent_script_size = uint32_t(script.size());
    return in;
}

//! Adds the row `key` of output `vout` of the transaction `tx`.
void AddOutputRow(FakeRecord& record, const opreturn::RowKey& key, uint32_t vout, const std::vector<unsigned char>& script, const opreturn::TxBrief& tx)
{
    opreturn::RowView row;
    row.key = key;
    row.vout = vout;
    const opreturn::ParsedScript parsed{opreturn::ParseOpReturn(script, opreturn::PARSE_FACTS)};
    row.flags = parsed.flags;
    row.data_size = uint32_t(parsed.data_size);
    row.tx = tx;
    record.AddView(row, script);
}

//! Adds a message whose transaction has a record, as the index keeps one for every transaction with rows.
void AddMessageWithTransaction(FakeRecord& record, int32_t height, const std::string& text, uint32_t txid_n)
{
    AddMessage(record, height, 0, text, txid_n);
    record.AddTransaction(MakeTxView(height, txid_n, {Script(text)}, {{5000, KeyScript(txid_n)}}, {KnownCoin(txid_n + 100, 6000, Brief(txid_n, 0).paid_by, 1)}));
    record.SetBlock(height, BlockId(uint32_t(height)), 1700000000 + uint32_t(height));
}

//! The entry of the row menu with this text, its submenu's included; null when there is none.
QAction* RowMenuEntry(FextMessageActions& actions, const QString& text)
{
    for (QAction* const action : actions.rowMenu()->actions()) {
        if (action->text() == text) return action;
        if (!action->menu()) continue;
        for (QAction* const sub : action->menu()->actions()) {
            if (sub->text() == text) return sub;
        }
    }
    return nullptr;
}

} // namespace

//! Enter or a double click on a message opens its details window at once, with what the list read, and the worker
//! then gives the whole message as text and as hex; a message has one window, and at most eight are open.
void FextViewTests::detailsOpenFromTheList()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h <= 9; ++h) AddMessageWithTransaction(record, h, strprintf("message %d", h), uint32_t(h + 1));
    AddMessageWithTransaction(record, 10, "two\nlines", 11);
    record.Show({{0, 10}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "unconfirmed message"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    f.messages();
    QCOMPARE(f.kinds(), QString{"MMMMMMMMMMMU"});
    FextTableView& view{*f.page->tableView()};
    FextMessageActions& actions{*f.page->messageActions()};
    QVERIFY(actions.detailsWindows().empty());

    view.setCurrentIndex(f.model().index(10, Column::MESSAGE_COLUMN));
    QTest::keyClick(&view, Qt::Key_Return);
    QCOMPARE(int(actions.detailsWindows().size()), 1);
    FextMessageDialog* const window{actions.detailsWindows().front()};
    QVERIFY(window->isVisible());
    QVERIFY(!window->isModal());
    QVERIFY(window->testAttribute(Qt::WA_DeleteOnClose));
    QCOMPARE(window->windowTitle(), QString{"Message details"});
    // At once: what the list knows.
    QVERIFY(LabelTexts(*window).contains(fext::TxidText(Txid(11))));
    QVERIFY(WaitFor([&] { return !window->reading(); }));
    QVERIFY(window->details() && window->details()->read);
    const QStringList labels{LabelTexts(*window)};
    QVERIFY2(labels.contains("Confirmed in block 10 (1 confirmation)"), qPrintable(labels.join(" | ")));
    QVERIFY(labels.contains("Output 0"));
    QVERIFY(labels.contains(fext::TxidText(BlockId(10))));
    QVERIFY(labels.contains(AddressOf(Brief(11, 0).paid_by)));
    QVERIFY(labels.contains("1,000 atoms · 5.0 atom/vB"));
    QVERIFY(labels.contains("9 bytes of message in a script of 11 bytes"));
    QVERIFY(labels.contains("Text (UTF-8)"));
    // The text on its two lines, and the bytes; nothing was replaced, so no notes.
    QCOMPARE(window->textView()->copiedText(), QString{"two\nlines"});
    QCOMPARE(window->textView()->document()->blockCount(), 2);
    // The hex view gets its lines when its tab is shown: offset, two groups of eight bytes (the empty places of a
    // short line kept), the bytes as ASCII.
    QVERIFY(window->hexView()->toPlainText().isEmpty());
    QVERIFY(ShowHexTab(*window));
    QCOMPARE(window->hexView()->toPlainText(), QString{"00000000  74 77 6f 0a 6c 69 6e 65  73"} + QString(23, ' ') + QString{"two.lines"});
    QVERIFY(labels.filter("Shown with replacements").isEmpty());
    Shot(*window, "details-window");

    // The same message again raises its window; a double click on another opens a second one.
    QTest::keyClick(&view, Qt::Key_Return);
    QCOMPARE(int(actions.detailsWindows().size()), 1);
    const QPoint row_9{view.visualRect(f.model().index(9, Column::MESSAGE_COLUMN)).center()};
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::NoModifier, row_9);
    QTest::mouseDClick(view.viewport(), Qt::LeftButton, Qt::NoModifier, row_9);
    QCOMPARE(int(actions.detailsWindows().size()), 2);

    // An unconfirmed message: its time is when this node first saw it, and it has no block yet.
    FextMessageDialog* const unconfirmed{OpenDetails(f, 11)};
    QVERIFY(unconfirmed);
    const QStringList unconfirmed_labels{LabelTexts(*unconfirmed)};
    QVERIFY(unconfirmed_labels.contains("Unconfirmed, first seen " + GUIUtil::dateTimeStr(1800000000)));
    QVERIFY(unconfirmed_labels.contains("none yet"));
    QCOMPARE(unconfirmed->textView()->copiedText(), QString{"unconfirmed message"});

    // At most eight windows: opening more closes the oldest (the window of block 10 first).
    const QPointer<FextMessageDialog> first{window};
    for (int row = 0; row <= 8; ++row) actions.showDetails(row);
    QCOMPARE(int(actions.detailsWindows().size()), 8);
    QCOMPARE(actions.detailsWindows().back()->messageId().txid, Txid(9));
    // Closed, and deleted once the event loop gets to it.
    QVERIFY(first && !first->isVisible());
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QVERIFY(!first);
    // The windows go with the page.
    const QPointer<FextMessageDialog> last{actions.detailsWindows().back()};
    f.mirror.reset();
    f.page.reset();
    QVERIFY(!last);
}

//! The details window says that the block time is set by the miner.
void FextViewTests::blockTimeLabelled()
{
    PageFixture f(false);
    AddMessageWithTransaction(*f.record, 0, "hello", 1);
    f.record->Show({{0, 0}});
    f.page->attachRecord(f.record);
    f.messages();
    FextMessageDialog* const window{OpenDetails(f, 0)};
    QVERIFY(window);
    QVERIFY(LabelTexts(*window).contains(GUIUtil::dateTimeStr(1700000000) + " (time set by the miner)"));
    QVERIFY(LabelTexts(*window).contains("Block time:"));
}

//! A message of 998,000 bytes, and each overlong grapheme cluster of the text rules' samples, opens in the details
//! window: its text cut at 262,144 characters into display blocks of 2,048 characters and its bytes cut at 256 KiB,
//! each with a plain line that says so; Copy as hex copies the whole message. With FEXT_MEASURE set it also checks
//! that each opens within 200 ms, from the request to the painted window, and that no frame of the GUI thread
//! (making the window, applying the worker's read, painting) takes 50 ms, and prints the times.
void FextViewTests::hugeMessageOpens()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    struct Sample {
        const char* name;
        std::string bytes;
    };
    const std::vector<Sample> samples{
        {"998,000 bytes on one line", std::string(998000, 'x')},
        {"131,072 Hangul jamo", Utf8Repeated({0x1100}, 131072)},
        {"a letter and 131,072 spacing marks", "a" + Utf8Repeated({0x0903}, 131072)},
        {"40,000 emoji joined by ZWJ", Utf8Repeated({0x1F469, 0x200D}, 80000) + Utf8Repeated({0x1F469}, 1)},
        {"a thumbs up and 40,000 skin tones", Utf8Repeated({0x1F44D}, 1) + Utf8Repeated({0x1F3FD}, 40000)},
    };
    for (size_t i = 0; i < samples.size(); ++i) {
        const int32_t height{int32_t(i)};
        record.AddRow({height, 0}, opreturn::test::OneDataPush(std::vector<unsigned char>(samples[i].bytes.begin(), samples[i].bytes.end())),
                      Brief(uint32_t(i + 1), 1700000000));
    }
    record.Show({{0, int32_t(samples.size()) - 1}});
    f.page->attachRecord(f.record);
    f.messages();
    const bool measure{!qEnvironmentVariableIsEmpty("FEXT_MEASURE")};
    QStringList times;
    for (size_t i = 0; i < samples.size(); ++i) {
        FextMessageActions& actions{*f.page->messageActions()};
        QElapsedTimer open;
        open.start();
        actions.showDetails(int(i));
        FextMessageDialog* const window{actions.detailsWindows().back()};
        const qint64 create_ms{open.elapsed()};
        QVERIFY(WaitFor([&] { return !window->reading(); }, 30000));
        window->repaint();
        const qint64 open_ms{open.elapsed()};
        QVERIFY(window->details() && window->details()->read);
        const FextMessageDetails& details{*window->details()};
        // The parts of the GUI thread, each a frame of its own: making the window, applying what the worker read,
        // painting. They are measured on a second window whose worker is stopped, given the same result.
        QElapsedTimer part;
        part.start();
        const auto stopped = std::make_shared<FextWorker>(f.record);
        stopped->stop();
        FextMessageId id;
        id.txid = details.txid;
        FextMessageDialog second{stopped, id, nullptr, nullptr};
        second.setAttribute(Qt::WA_DeleteOnClose, false);
        second.show();
        QCoreApplication::processEvents();
        const qint64 second_create_ms{part.elapsed()};
        part.restart();
        second.onDetails(window->details());
        const qint64 apply_ms{part.elapsed()};
        part.restart();
        second.repaint();
        const qint64 paint_ms{part.elapsed()};
        // The hex view's lines when its tab is shown: the first part at once, then a part per event.
        part.restart();
        second.findChild<QTabWidget*>()->setCurrentWidget(second.hexView()->parentWidget());
        second.repaint();
        qint64 hex_ms{part.elapsed()};
        while (!second.hexShown()) {
            part.restart();
            QCoreApplication::processEvents();
            hex_ms = std::max(hex_ms, part.elapsed());
        }
        // What the worker does, off the GUI thread.
        part.restart();
        const std::atomic<bool> no_stop{false};
        const FextMessageDetails again{fext::ReadMessageDetails(*f.record, window->messageId(), no_stop)};
        const qint64 read_ms{part.elapsed()};
        QCOMPARE(again.text_code_points, details.text_code_points);
        const qint64 longest_frame{std::max({create_ms, second_create_ms, apply_ms, paint_ms, hex_ms})};
        times << QString("%1: open %2 ms; GUI thread: window %3 ms, applying the read %4 ms, painting %5 ms, the hex tab's longest part %6 ms; worker read %7 ms")
                     .arg(samples[i].name).arg(open_ms).arg(std::max(create_ms, second_create_ms)).arg(apply_ms).arg(paint_ms).arg(hex_ms).arg(read_ms);
        if (measure) {
            QVERIFY2(open_ms < 200, qPrintable(times.back()));
            QVERIFY2(longest_frame < 50, qPrintable(times.back()));
        }
        // No display block is longer than 2,048 code points (2 x 2,048 UTF-16 units for those outside the BMP).
        for (const fext::DisplayBlock& block : details.text) QVERIFY(block.text.text().size() <= 2 * int(fext::DISPLAY_BLOCK_CODE_POINTS));
        if (i == 0) {
            QVERIFY(details.text_cut && details.hex_cut);
            QCOMPARE(details.text_code_points, fext::DETAILS_TEXT_CODE_POINTS);
            QCOMPARE(window->textView()->document()->blockCount(), int(fext::DETAILS_TEXT_CODE_POINTS / fext::DISPLAY_BLOCK_CODE_POINTS));
            QCOMPARE(window->textView()->document()->lastBlock().userState(), FextTextView::CONTINUATION);
            QVERIFY(ShowHexTab(*window));
            QCOMPARE(window->hexView()->document()->blockCount(), int(fext::DETAILS_HEX_BYTES / fext::HEX_LINE_BYTES));
            QCOMPARE(window->hexView()->document()->lastBlock().text(), QString{"0003fff0  78 78 78 78 78 78 78 78  78 78 78 78 78 78 78 78  xxxxxxxxxxxxxxxx"});
            const QStringList labels{LabelTexts(*window)};
            QVERIFY(labels.contains("Showing the first 262,144 characters of 998,000 bytes. Copy as hex copies the whole message."));
            QVERIFY(labels.contains("Showing the first 262,144 of 998,000 bytes. Copy as hex copies the whole message."));
            // Copy as hex copies every byte, Copy text the characters shown.
            for (QPushButton* const button : window->findChildren<QPushButton*>()) {
                if (button->text() == "Copy as hex") button->click();
            }
            QCOMPARE(QApplication::clipboard()->text().size(), 2 * 998000);
            for (QPushButton* const button : window->findChildren<QPushButton*>()) {
                if (button->text() == "Copy text") button->click();
            }
            QCOMPARE(QApplication::clipboard()->text(), QString(262144, 'x'));
            Shot(*window, "details-huge-message");
        } else {
            // A cluster keeps its first 32 code points, and one replacement character stands for the rest.
            QVERIFY(!details.text_cut);
            QVERIFY(details.text_code_points <= fext::MAX_CLUSTER_CODE_POINTS + 1);
            QVERIFY(details.counts.Total() > 0);
            QVERIFY(LabelTexts(*window).filter("Shown with replacements: ").size() == 1);
        }
    }
    if (measure) qInfo("FEXT measurement, details window: %s", qPrintable(times.join("; ")));
}

//! Copying from a text view across the cut of a long line into display blocks gives the message's own text: the
//! blocks of one line are joined with nothing between them, and lines keep their line breaks.
void FextViewTests::copyJoinsBlocks()
{
    PageFixture f(false);
    const std::string line(5000, 'x');
    AddMessageWithTransaction(*f.record, 0, line + "\nend", 1);
    f.record->Show({{0, 0}});
    f.page->attachRecord(f.record);
    f.messages();
    FextMessageDialog* const window{OpenDetails(f, 0)};
    QVERIFY(window);
    FextTextView& view{*window->textView()};
    // 5,000 characters in blocks of at most 2,048, then the second line.
    QCOMPARE(view.document()->blockCount(), 4);
    QCOMPARE(view.document()->findBlockByNumber(1).userState(), FextTextView::CONTINUATION);
    QCOMPARE(view.document()->findBlockByNumber(2).userState(), FextTextView::CONTINUATION);
    QVERIFY(view.document()->findBlockByNumber(3).userState() != FextTextView::CONTINUATION);
    // All of it.
    view.selectAll();
    view.copy();
    QCOMPARE(QApplication::clipboard()->text(), QString::fromStdString(line + "\nend"));
    QCOMPARE(QApplication::clipboard()->mimeData()->formats(), QStringList{"text/plain"});
    // A selection across the first cut: forty characters, no line break.
    QTextCursor cursor{view.document()};
    cursor.setPosition(2028);
    cursor.setPosition(2069, QTextCursor::KeepAnchor);
    view.setTextCursor(cursor);
    view.copy();
    QCOMPARE(QApplication::clipboard()->text(), QString(40, 'x'));
    // From the end of the line into the next: the line break is the message's own. The line's third block holds
    // its last 904 characters from position 4,098 (each block before it holds 2,048 and its separator).
    cursor.setPosition(4098 + 904 - 3);
    cursor.setPosition(view.document()->characterCount() - 1, QTextCursor::KeepAnchor);
    view.setTextCursor(cursor);
    view.copy();
    QCOMPARE(QApplication::clipboard()->text(), QString{"xxx\nend"});
}

//! A NUL shows as its control picture in the details window, and its byte is in the hex view.
void FextViewTests::nulShownAndExported()
{
    PageFixture f(false);
    AddMessageWithTransaction(*f.record, 0, std::string("a\0b", 3), 1);
    f.record->Show({{0, 0}});
    f.page->attachRecord(f.record);
    f.messages();
    FextMessageDialog* const window{OpenDetails(f, 0)};
    QVERIFY(window);
    QCOMPARE(window->textView()->copiedText(), QString{"a"} + QChar(0x2400) + QString{"b"});
    QVERIFY(ShowHexTab(*window));
    QVERIFY(window->hexView()->toPlainText().startsWith("00000000  61 00 62"));
    QVERIFY(LabelTexts(*window).contains("Shown with replacements: 1 control character. The exact bytes are on the Hex tab."));
}

//! The hex view shows a byte as its ASCII character only from 0x20 to 0x7E; every other byte as '.': the controls,
//! DEL and every byte from 0x80 up (which Latin-1 would show as letters, controls or a soft hyphen).
void FextViewTests::hexShowsPrintableAsciiOnly()
{
    std::vector<unsigned char> all(256);
    for (size_t i = 0; i < all.size(); ++i) all[i] = static_cast<unsigned char>(i);
    const std::vector<fext::DisplayBlock> lines{fext::MakeHexLines(all, all.size())};
    QCOMPARE(int(lines.size()), 16);
    for (size_t line = 0; line < lines.size(); ++line) {
        QString ascii;
        for (size_t i = 16 * line; i < 16 * line + 16; ++i) ascii += (i >= 0x20 && i < 0x7f) ? QChar(char(i)) : QChar('.');
        QVERIFY2(lines[line].text.text().endsWith("  " + ascii), qPrintable(lines[line].text.text()));
    }
    // In the details window: a text whose bytes hold DEL and bytes from 0x80 up (no-break space, soft hyphen, y with
    // diaeresis).
    PageFixture f(false);
    AddMessageWithTransaction(*f.record, 0, "A\x7f\xc2\xa0\xc2\xad\xc3\xbf" "B", 1);
    f.record->Show({{0, 0}});
    f.page->attachRecord(f.record);
    f.messages();
    FextMessageDialog* const window{OpenDetails(f, 0)};
    QVERIFY(window);
    QVERIFY(ShowHexTab(*window));
    QCOMPARE(window->hexView()->toPlainText(), QString{"00000000  41 7f c2 a0 c2 ad c3 bf  42"} + QString(23, ' ') + QString{"A.......B"});
}

//! Copy text in the row menu copies what the details window shows: of a longer text, its first 262,144 characters;
//! Copy as hex copies the whole message.
void FextViewTests::copyTextIsCut()
{
    PageFixture f(false);
    const std::string text(fext::DETAILS_TEXT_CODE_POINTS + 1000, 'x');
    AddMessageWithTransaction(*f.record, 0, text, 1);
    f.record->Show({{0, 0}});
    f.page->attachRecord(f.record);
    f.messages();
    FextMessageActions& actions{*f.page->messageActions()};
    actions.prepareRowMenu(0);
    QApplication::clipboard()->clear();
    RowMenuEntry(actions, "Copy text")->trigger();
    QVERIFY(WaitFor([&] { return actions.copySettled(); }));
    QCOMPARE(QApplication::clipboard()->text(), QString(int(fext::DETAILS_TEXT_CODE_POINTS), 'x'));
    RowMenuEntry(actions, "Message bytes")->trigger();
    QVERIFY(WaitFor([&] { return actions.copySettled(); }));
    QCOMPARE(QApplication::clipboard()->text().size(), int(2 * text.size()));
}

//! The windows follow their message to another row of its block (the block written again, its rows in another order):
//! each takes the message's new key, so that its next look reads that row at once and looks nothing up.
void FextViewTests::windowsTakeTheNewKey()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageWithTransaction(record, 0, "moved", 1);
    record.Show({{0, 0}});
    f.page->attachRecord(f.record);
    f.messages();
    FextMessageDialog* const details{OpenDetails(f, 0)};
    FextTransactionDialog* const transaction{OpenTransaction(f, 0)};
    QVERIFY(details && transaction);
    QCOMPARE(int(details->messageId().key.n), 0);
    // Block 0 written again: another transaction's message first, this one second.
    record.RaiseRemovals();
    record.EraseRows({0, 0});
    AddMessage(record, 0, 0, "first now", 9);
    const std::vector<unsigned char> script{Script("moved")};
    const opreturn::ParsedScript parsed{opreturn::ParseOpReturn(script, opreturn::PARSE_FACTS)};
    opreturn::RowView moved;
    moved.key = {0, 1};
    moved.txpos = 1;
    moved.flags = parsed.flags;
    moved.data_size = uint32_t(parsed.data_size);
    moved.tx = Brief(1, 1700000000);
    record.AddView(moved, script);
    opreturn::TxView view{MakeTxView(0, 1, {script}, {{5000, KeyScript(1)}}, {KnownCoin(101, 6000, Brief(1, 0).paid_by, 1)})};
    view.key = {0, 1};
    view.vout[0].row_n = 1;
    record.AddTransaction(view);
    record.Show({{0, 0}});
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED, {0, 0}, {0, 0}));
    QVERIFY(f.settle());
    QVERIFY(WaitFor([&] { return !details->reading() && !transaction->reading() && details->messageId().key.n == 1 && transaction->messageId().key.n == 1; }));
    QVERIFY(LabelTexts(*details).contains("Confirmed in block 0 (1 confirmation)"));
    QVERIFY(LabelTexts(*transaction).contains("Confirmed in block 0 (1 confirmation), position 2 of 2 in the block"));
    // The next look: the row at the new key and the block, nothing looked up.
    for (const bool details_window : {true, false}) {
        const size_t before{record.ReadSnapshots().size()};
        if (details_window) {
            details->recheck();
        } else {
            transaction->recheck();
        }
        QVERIFY(WaitFor([&] { return !details->reading() && !transaction->reading(); }));
        QCOMPARE(record.ReadSnapshots().size() - before, size_t{2});
    }
}

//! A read of a window or a copy that throws (which no read should) is one that failed: the details window and the
//! transaction view say that the message could not be read now and read it at the next notification; a copy copies
//! nothing and says so.
void FextViewTests::throwingReadIsAFailedRead()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageWithTransaction(record, 0, "after a throw", 1);
    record.Show({{0, 0}});
    f.page->attachRecord(f.record);
    f.messages();
    // The list has settled: the next read is the worker's, and it throws.
    std::atomic<bool> armed{false};
    record.BeforeRead([&](const opreturn::VisibilityRef&) {
        if (armed.exchange(false)) throw std::runtime_error("a read that throws");
    });
    FextMessageActions& actions{*f.page->messageActions()};
    armed = true;
    actions.showDetails(0);
    QCOMPARE(int(actions.detailsWindows().size()), 1);
    FextMessageDialog* const window{actions.detailsWindows().front()};
    QVERIFY(WaitFor([&] { return !window->reading(); }));
    QVERIFY(!armed && window->details() && !window->details()->read);
    QVERIFY(LabelTexts(*window).contains("This message could not be read now. The window reads it again with the next block."));
    armed = true;
    actions.showTransaction(0);
    QCOMPARE(int(actions.transactionWindows().size()), 1);
    FextTransactionDialog* const transaction{actions.transactionWindows().front()};
    QVERIFY(WaitFor([&] { return !transaction->reading(); }));
    QVERIFY(!armed && transaction->details() && !transaction->details()->read);
    QVERIFY(LabelTexts(*transaction).contains("This transaction could not be read now. The window reads it again with the next block."));
    MessageBoxAnswerer answerer{QString{}};
    QApplication::clipboard()->setText("before");
    armed = true;
    actions.prepareRowMenu(0);
    RowMenuEntry(actions, "Copy text")->trigger();
    QVERIFY(WaitFor([&] { return actions.copySettled() && !answerer.texts.isEmpty(); }));
    QCOMPARE(answerer.texts.front(), QString{"The message could not be read, so nothing was copied. It may have left the chain or the mempool."});
    QCOMPARE(QApplication::clipboard()->text(), QString{"before"});
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return window->details()->read && transaction->details()->read; }));
    QCOMPARE(window->textView()->copiedText(), QString{"after a throw"});
}

//! The details window and the transaction view follow their message: confirmations grow with new blocks; when its
//! block leaves the chain they say so and keep what they showed; when the message comes back unconfirmed and is
//! then confirmed in another block, they say that; when old blocks are removed for the size limit, they say that.
void FextViewTests::detailsFollowTheMessage()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h <= 4; ++h) AddMessageWithTransaction(record, h, strprintf("message %d", h), uint32_t(h + 1));
    record.Show({{0, 4}});
    record.SetMempool(true);
    f.page->attachRecord(f.record);
    f.messages();
    FextMessageDialog* const window{OpenDetails(f, 4)};
    QVERIFY(window);
    const auto status_shown = [&](const QString& status) { return WaitFor([&] { return LabelTexts(*window).contains(status); }); };
    QVERIFY(status_shown("Confirmed in block 4 (1 confirmation)"));
    // The transaction view follows the transaction the same way.
    FextTransactionDialog* const transaction{OpenTransaction(f, 4)};
    QVERIFY(transaction);
    const auto transaction_shown = [&](const QString& status) { return WaitFor([&] { return LabelTexts(*transaction).contains(status); }); };
    QVERIFY(transaction_shown("Confirmed in block 4 (1 confirmation), position 1 of 1 in the block"));

    AddMessageWithTransaction(record, 5, "message 5", 6);
    record.Show({{0, 5}});
    record.Notify(Change(RecordChange::ROWS_ADDED, {5, 5}));
    QVERIFY(status_shown("Confirmed in block 4 (2 confirmations)"));

    // Blocks 4 and 5 leave the chain; another block 4 holds another message.
    record.RaiseRemovals();
    record.EraseRows({4, 5});
    AddMessageWithTransaction(record, 4, "another message", 90);
    record.Show({{0, 4}});
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED, {4, 4}, {4, 5}));
    QVERIFY(status_shown("This message is no longer in the main chain (reorganisation)"));
    QVERIFY(transaction_shown("This transaction is no longer in the main chain (reorganisation)"));
    QCOMPARE(transaction->outputsModel()->index(0, FextTransactionTableModel::OUT_ADDRESS).data().toString(), QString{"message 4"});
    QCOMPARE(window->textView()->copiedText(), QString{"message 4"});
    QVERIFY(LabelTexts(*window).contains(fext::TxidText(Txid(5))));
    QVERIFY(LabelTexts(*window).contains(fext::TxidText(BlockId(4))));

    // Back in the mempool, then in a new block 5.
    record.PutUnconfirmed(Unconfirmed(5, "message 4"));
    record.PublishMempool();
    QVERIFY(status_shown("Unconfirmed, first seen " + GUIUtil::dateTimeStr(1800000000)));
    QVERIFY(transaction_shown("Unconfirmed, first seen " + GUIUtil::dateTimeStr(1800000000)));
    record.AddRow({5, 0}, Script("message 4"), Brief(5, 1700000005));
    record.AddTransaction(MakeTxView(5, 5, {Script("message 4")}, {}, {}));
    record.SetBlock(5, BlockId(55), 1700000005);
    record.Show({{0, 5}});
    record.RemoveUnconfirmed(Txid(5), MempoolRemovalReason::CONFIRMED, BlockId(55));
    record.PublishMempool();
    record.Notify(Change(RecordChange::ROWS_ADDED, {5, 5}));
    QVERIFY(status_shown("Confirmed in block 5 (1 confirmation)"));
    QVERIFY(transaction_shown("Confirmed in block 5 (1 confirmation), position 1 of 1 in the block"));
    QVERIFY(LabelTexts(*window).contains(fext::TxidText(BlockId(55))));

    // Old blocks removed for the size limit, block 5 with them.
    AddMessageWithTransaction(record, 6, "message 6", 7);
    record.RaiseRemovals();
    record.EraseRows({0, 5});
    record.Show({{6, 6}}, 6);
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED, {6, 6}, {0, 5}));
    QVERIFY(status_shown("This message was removed from the FEXT record to keep the record under its size limit"));
    QVERIFY(transaction_shown("This transaction was removed from the FEXT record to keep the record under its size limit"));
    QCOMPARE(window->textView()->copiedText(), QString{"message 4"});

    // An unconfirmed message whose transaction leaves the mempool.
    record.PutUnconfirmed(Unconfirmed(700, "soon gone"));
    record.PublishMempool();
    QVERIFY(WaitFor([&] { return f.kinds().endsWith("MU"); }));
    FextMessageDialog* const unconfirmed{OpenDetails(f, f.model().rowCount() - 1)};
    QVERIFY(unconfirmed);
    record.RemoveUnconfirmed(Txid(700), MempoolRemovalReason::REPLACED);
    record.PublishMempool();
    QVERIFY(WaitFor([&] { return LabelTexts(*unconfirmed).contains("This message is no longer in this node's mempool"); }));
    QCOMPARE(unconfirmed->textView()->copiedText(), QString{"soon gone"});
}

//! When the index removes rows under every try of a read, nothing of it counts (the interface's rule): the details
//! window and the transaction view say that the message could not be read now and show nothing of it, a copy copies
//! nothing and says so; at the index's next notification the windows read the message again.
void FextViewTests::staleReadsCountForNothing()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageWithTransaction(record, 0, "stale message", 1);
    record.Show({{0, 0}});
    f.page->attachRecord(f.record);
    f.messages();
    // From now on the removal counter moves before every read, so that no try is confirmed. The list has settled:
    // only the worker of the windows and the copies reads.
    enum class Removing { NO, RAISE, RAISE_AND_ERASE };
    std::atomic<Removing> removing{Removing::RAISE};
    std::atomic<int> reads{0};
    record.BeforeRead([&](const opreturn::VisibilityRef&) {
        if (removing.load() == Removing::NO) return;
        ++reads;
        record.RaiseRemovals();
        if (removing.load() == Removing::RAISE_AND_ERASE) record.EraseRows({0, 0});
    });
    FextMessageActions& actions{*f.page->messageActions()};
    actions.showDetails(0);
    QCOMPARE(int(actions.detailsWindows().size()), 1);
    FextMessageDialog* const window{actions.detailsWindows().front()};
    QVERIFY(WaitFor([&] { return !window->reading(); }));
    QVERIFY(window->details() && !window->details()->read);
    QCOMPARE(int(window->details()->status.where), int(FextMessageStatus::Where::READ_FAILED));
    QVERIFY(LabelTexts(*window).contains("This message could not be read now. The window reads it again with the next block."));
    QVERIFY(window->textView()->toPlainText().isEmpty());
    // Each of the tries read, and none counted.
    QVERIFY(reads.load() >= fext::STALE_TRIES);
    FextTransactionDialog* const transaction{OpenTransaction(f, 0)};
    QVERIFY(transaction && transaction->details() && !transaction->details()->read);
    QVERIFY(LabelTexts(*transaction).contains("This transaction could not be read now. The window reads it again with the next block."));
    QCOMPARE(transaction->outputsModel()->rowCount(), 0);

    MessageBoxAnswerer answerer{QString{}};
    QApplication::clipboard()->setText("before");
    actions.prepareRowMenu(0);
    RowMenuEntry(actions, "Copy text")->trigger();
    QVERIFY(WaitFor([&] { return actions.copySettled(); }));
    QVERIFY(WaitFor([&] { return !answerer.texts.isEmpty(); }));
    QCOMPARE(answerer.texts.front(), QString{"The message could not be read, so nothing was copied. It may have left the chain or the mempool."});
    QCOMPARE(QApplication::clipboard()->text(), QString{"before"});

    // The removals end and the index publishes a snapshot that carries the counter; at its notification both
    // windows read again.
    removing = Removing::NO;
    record.Show({{0, 0}});
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return window->details() && window->details()->read && transaction->details() && transaction->details()->read; }));
    QCOMPARE(window->textView()->copiedText(), QString{"stale message"});
    QVERIFY(LabelTexts(*window).contains("Confirmed in block 0 (1 confirmation)"));
    QCOMPARE(transaction->outputsModel()->index(0, FextTransactionTableModel::OUT_ADDRESS).data().toString(), QString{"stale message"});

    // Where the message is, read under removals, changes nothing either: the row goes under the reads, which would
    // say that it left the chain, and the windows keep what they show.
    removing = Removing::RAISE_AND_ERASE;
    window->recheck();
    transaction->recheck();
    QVERIFY(WaitFor([&] { return !window->reading() && !transaction->reading(); }));
    removing = Removing::NO;
    QVERIFY(LabelTexts(*window).contains("Confirmed in block 0 (1 confirmation)"));
    QVERIFY(LabelTexts(*transaction).contains("Confirmed in block 0 (1 confirmation), position 1 of 1 in the block"));
}

//! A copy that a worker reads lands on the clipboard only as the answer to its action: when the clipboard changes
//! while the read runs (the user copied something elsewhere) it is withdrawn, and past its deadline nothing is copied
//! and a box says so; what the read returns later changes nothing. A read of an unconfirmed message waits for the
//! mempool's answer once, not once per try: with no answer the window says that the message could not be read now,
//! and reads it at the next notification.
void FextViewTests::lateCopyWithdrawn()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageWithTransaction(record, 0, "the message", 1);
    record.Show({{0, 0}});
    record.SetMempool(true);
    // An unconfirmed message whose script is longer than the head the list keeps: its read asks the mempool.
    const std::string long_text(opreturn::SCRIPT_HEAD_SIZE + 100, 'u');
    opreturn::MempoolEntry entry{Unconfirmed(600, long_text)};
    entry.outputs[0].script_prefix.resize(opreturn::SCRIPT_HEAD_SIZE);
    record.PutUnconfirmed(entry);
    record.PublishMempool();
    f.page->attachRecord(f.record);
    f.messages();
    QCOMPARE(f.kinds(), QString{"MU"});
    FextMessageActions& actions{*f.page->messageActions()};
    // The worker's reads wait while `hold` is set.
    std::atomic<bool> hold{true};
    std::atomic<int> held{0};
    record.BeforeRead([&](const opreturn::VisibilityRef&) {
        ++held;
        while (hold) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    });
    // A read of the worker that ends after every read asked for before it, and whose end the case can see.
    const auto worker_done = [&] {
        FextTransactionDialog* const view{OpenTransaction(f, 0)};
        if (view) view->close();
        return view != nullptr;
    };

    QApplication::clipboard()->setText("before");
    actions.prepareRowMenu(0);
    RowMenuEntry(actions, "Copy text")->trigger();
    QVERIFY(WaitFor([&] { return held.load() > 0; }));
    QVERIFY(!actions.copySettled());
    QApplication::clipboard()->setText("copied elsewhere");
    QVERIFY(actions.copySettled());
    hold = false;
    QVERIFY(worker_done());
    QCOMPARE(QApplication::clipboard()->text(), QString{"copied elsewhere"});

    // Past its deadline: nothing is copied, and the box says so.
    actions.setCopyDeadlineForTest(std::chrono::milliseconds{50});
    MessageBoxAnswerer answerer{QString{}};
    held = 0;
    hold = true;
    RowMenuEntry(actions, "Message bytes")->trigger();
    QVERIFY(WaitFor([&] { return held.load() > 0; }));
    QVERIFY(WaitFor([&] { return actions.copySettled(); }));
    QVERIFY(WaitFor([&] { return !answerer.texts.isEmpty(); }));
    QCOMPARE(answerer.texts.front(), QString{"The message could not be read in time, so nothing was copied. Try again."});
    QCOMPARE(answerer.formats.front(), Qt::PlainText);
    hold = false;
    QVERIFY(worker_done());
    QCOMPARE(QApplication::clipboard()->text(), QString{"copied elsewhere"});
    QCOMPARE(answerer.texts.size(), 1);
    // A copy that returns in time is made.
    actions.setCopyDeadlineForTest(FextMessageActions::COPY_DEADLINE);
    RowMenuEntry(actions, "Message bytes")->trigger();
    QVERIFY(WaitFor([&] { return actions.copySettled(); }));
    QCOMPARE(QApplication::clipboard()->text(), QString::fromStdString(HexStr(MakeUCharSpan(std::string{"the message"}))));

    // The mempool never answers: one request, and the window says that the message could not be read now.
    const size_t requests{record.SpentScriptLimits().size()};
    FextMessageDialog* const window{OpenDetails(f, 1)};
    QVERIFY(window && window->details() && !window->details()->read);
    QCOMPARE(record.SpentScriptLimits().size(), requests + 1);
    QVERIFY(LabelTexts(*window).contains("This message could not be read now. The window reads it again with the next block."));
    // At the next notification it asks again, and this time the answer comes.
    opreturn::TxView view{MakeTxView(-1, 600, {Script(long_text)}, {}, {})};
    view.key = {-1, 0};
    record.SetMempoolTransaction(Txid(600), view);
    record.PublishMempool();
    QVERIFY(WaitFor([&] {
        record.AnswerRequests();
        return window->details() && window->details()->read;
    }));
    QCOMPARE(window->textView()->copiedText(), QString::fromStdString(long_text));
}

namespace {

/**
 * A record that forwards every call to a FakeRecord and counts the reads of the index's files made on the GUI thread,
 * which must never make one: the windows, the copy actions and the export read only on worker threads.
 */
class GuiThreadChecked final : public interfaces::OpReturnRecord
{
public:
    explicit GuiThreadChecked(std::shared_ptr<FakeRecord> fake) : m_fake(std::move(fake)) {}
    std::atomic<int> gui_reads{0};
    std::atomic<int> other_reads{0};

    opreturn::RecordStatus getStatus() override { return m_fake->getStatus(); }
    opreturn::VisibilityRef getVisibility() override { return m_fake->getVisibility(); }
    uint64_t getRemovals() override { return m_fake->getRemovals(); }
    opreturn::RowBatch readRows(const opreturn::RowRequest& request) override { return count(), m_fake->readRows(request); }
    opreturn::ReadResult readRow(const opreturn::RowKey& key, opreturn::RowView& out, const opreturn::VisibilityRef& v) override { return count(), m_fake->readRow(key, out, v); }
    opreturn::ReadResult readScript(const opreturn::RowKey& key, size_t offset, size_t max_bytes, std::vector<unsigned char>& out, const opreturn::VisibilityRef& v) override { return count(), m_fake->readScript(key, offset, max_bytes, out, v); }
    opreturn::ReadResult readTransaction(const opreturn::TxKey& key, size_t a, size_t b, opreturn::TxView& out, const opreturn::VisibilityRef& v) override { return count(), m_fake->readTransaction(key, a, b, out, v); }
    opreturn::ReadResult readBlock(int32_t height, opreturn::BlockView& out, const opreturn::VisibilityRef& v) override { return count(), m_fake->readBlock(height, out, v); }
    opreturn::ReadResult findTransaction(const uint256& txid, opreturn::TxKey& out, const opreturn::VisibilityRef& v) override { return count(), m_fake->findTransaction(txid, out, v); }
    opreturn::ReadResult findHeightForTime(int64_t time, int32_t& out, const opreturn::VisibilityRef& v) override { return count(), m_fake->findHeightForTime(time, out, v); }
    bool waitForTip(int timeout_ms) override { return count(), m_fake->waitForTip(timeout_ms); }
    opreturn::MempoolSnapshotRef getMempoolSnapshot() override { return m_fake->getMempoolSnapshot(); }
    std::unique_ptr<interfaces::Handler> requestMempoolTransaction(const uint256& txid, size_t a, size_t b, std::function<void(bool, opreturn::TxView)> done) override { return m_fake->requestMempoolTransaction(txid, a, b, std::move(done)); }
    void markOwn(const uint256& txid) override { m_fake->markOwn(txid); }
    void setStartOptions(const opreturn::Options& options) override { m_fake->setStartOptions(options); }
    void setRecordEnabled(bool enabled) override { m_fake->setRecordEnabled(enabled); }
    void setMempoolEnabled(bool enabled) override { m_fake->setMempoolEnabled(enabled); }
    bool setMaxSize(uint64_t bytes) override { return m_fake->setMaxSize(bytes); }
    void requestRebuild() override { m_fake->requestRebuild(); }
    std::unique_ptr<interfaces::Handler> handleChanged(std::function<void(const opreturn::RecordChange&)> fn) override { return m_fake->handleChanged(std::move(fn)); }
    std::unique_ptr<interfaces::Handler> handleMempoolChanged(std::function<void()> fn) override { return m_fake->handleMempoolChanged(std::move(fn)); }

private:
    void count()
    {
        if (QThread::currentThread() == QCoreApplication::instance()->thread()) {
            ++gui_reads;
        } else {
            ++other_reads;
        }
    }
    const std::shared_ptr<FakeRecord> m_fake;
};

} // namespace

//! The windows, the copy actions and the export never read the index on the GUI thread, also while the windows
//! follow their messages through the index's notifications.
void FextViewTests::windowsReadOffTheGuiThread()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h <= 3; ++h) AddMessageWithTransaction(record, h, strprintf("message %d", h), uint32_t(h + 1));
    record.Show({{0, 3}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "unconfirmed"));
    record.PublishMempool();
    const auto checked = std::make_shared<GuiThreadChecked>(f.record);
    f.page->attachRecord(checked);
    f.messages();
    FextMessageActions& actions{*f.page->messageActions()};
    for (int row = 0; row < f.model().rowCount(); ++row) {
        QVERIFY(OpenDetails(f, row));
        actions.showTransaction(row);
    }
    for (FextTransactionDialog* const window : actions.transactionWindows()) {
        QVERIFY(WaitFor([&] {
            record.AnswerRequests();
            return !window->reading();
        }));
    }
    actions.prepareRowMenu(0);
    for (QAction* const action : actions.rowMenu()->findChildren<QAction*>()) {
        if (action->text().startsWith("Copy") && action->isEnabled() && !action->menu()) action->trigger();
        QVERIFY(WaitFor([&] { return actions.copySettled(); }));
    }
    QTemporaryDir directory;
    actions.setExportFileForTest(directory.filePath("all.csv"));
    actions.exportMessages(f.page->tableView());
    QVERIFY(actions.exportDialog());
    MessageBoxAnswerer answerer{QString{}};
    actions.exportDialog()->exportButton()->click();
    QVERIFY(WaitFor([&] { return !actions.exportDialog() && !answerer.texts.isEmpty(); }));
    // A block comes: every window looks again where its message is.
    const int before{checked->other_reads.load()};
    AddMessageWithTransaction(record, 4, "message 4", 5);
    record.Show({{0, 4}});
    record.Notify(Change(RecordChange::ROWS_ADDED, {4, 4}));
    QVERIFY(WaitFor([&] { return LabelTexts(*actions.detailsWindows().front()).contains("Confirmed in block 0 (5 confirmations)"); }));
    QVERIFY(checked->other_reads.load() > before);
    QCOMPARE(checked->gui_reads.load(), 0);
}

//! A transaction of more than 10,000 inputs lists the first 10,000 and says how many more there are; showing it takes
//! the GUI thread no longer than a short one (with FEXT_MEASURE set it checks that applying the read takes less than
//! 50 ms, and prints the times).
void FextViewTests::transactionOfManyInputs()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    const size_t inputs{fext::TX_TABLE_ROWS + 1};
    opreturn::TxBrief brief{Brief(1, 1700000000)};
    brief.n_in = uint32_t(inputs);
    record.AddRow({0, 0}, Script("many inputs"), brief);
    std::vector<opreturn::TxInView> coins;
    for (size_t i = 0; i < inputs; ++i) coins.push_back(KnownCoin(uint32_t(i + 10), 1000, KeyScript(uint32_t(i % 7)), 5));
    record.AddTransaction(MakeTxView(0, 1, {Script("many inputs")}, {{500, KeyScript(1)}}, coins));
    record.Show({{0, 0}});
    f.page->attachRecord(f.record);
    f.messages();
    QElapsedTimer open;
    open.start();
    FextTransactionDialog* const window{OpenTransaction(f, 0)};
    QVERIFY(window);
    window->repaint();
    const qint64 open_ms{open.elapsed()};
    QCOMPARE(window->inputsModel()->rowCount(), int(fext::TX_TABLE_ROWS));
    QVERIFY(LabelTexts(*window).contains("and 1 more input, not shown"));
    QVERIFY(LabelTexts(*window).contains("10,001 inputs, 10,001,000 atoms · 2 outputs, 500 atoms"));
    // The GUI thread's part: a view whose worker is stopped, given the same read.
    const auto stopped = std::make_shared<FextWorker>(f.record);
    stopped->stop();
    FextTransactionDialog second{stopped, window->messageId(), nullptr};
    second.setAttribute(Qt::WA_DeleteOnClose, false);
    second.show();
    QCoreApplication::processEvents();
    QElapsedTimer apply;
    apply.start();
    second.onTransaction(window->details());
    second.repaint();
    const qint64 apply_ms{apply.elapsed()};
    QCOMPARE(second.inputsModel()->rowCount(), int(fext::TX_TABLE_ROWS));
    if (!qEnvironmentVariableIsEmpty("FEXT_MEASURE")) {
        QVERIFY2(apply_ms < 50, qPrintable(QString::number(apply_ms)));
        qInfo("FEXT measurement, transaction of %d inputs: open %lld ms; applying the read and painting %lld ms", int(inputs), (long long)open_ms, (long long)apply_ms);
    }
}

//! The transaction view lists every input with the coin it spends (who paid, the same address again, a coin this
//! node no longer has) and every output (this message, another OP_RETURN output, change back to the payer, a
//! payment), with the fee, the sizes and the note on two OP_RETURN outputs; a double click on the other message
//! opens its details, and the tables copy what they show.
void FextViewTests::transactionShowsInputsAndOutputs()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    opreturn::TxBrief brief{Brief(4, 1700000003)};
    brief.n_in = 3;
    brief.n_out = 4;
    brief.n_rows = 2;
    brief.tx_flags = opreturn::TX_MULTI_OPRETURN;
    brief.paid_by = KeyScript(1);
    AddOutputRow(record, {3, 0}, 0, Script("hello"), brief);
    AddOutputRow(record, {3, 1}, 1, Script("second"), brief);
    opreturn::TxInView unavailable;
    unavailable.prevout = COutPoint(Txid(102), 2);
    unavailable.spent_state = opreturn::SpentState::UNAVAILABLE;
    record.AddTransaction(MakeTxView(3, 4, {Script("hello"), Script("second")}, {{20000, KeyScript(1)}, {59000, KeyScript(2)}},
                                     {KnownCoin(100, 50000, KeyScript(1), 90), KnownCoin(101, 30000, KeyScript(1), 91, true), unavailable}));
    record.SetBlock(3, BlockId(3), 1700000003);
    record.Show({{0, 3}});
    f.page->attachRecord(f.record);
    f.messages();
    FextTransactionDialog* const window{OpenTransaction(f, 0)};
    QVERIFY(window);
    QVERIFY(window->details() && window->details()->read);
    QCOMPARE(window->windowTitle(), QString{"Transaction"});
    const QStringList labels{LabelTexts(*window)};
    QVERIFY2(labels.contains("Confirmed in block 3 (1 confirmation), position 1 of 1 in the block"), qPrintable(labels.join(" | ")));
    QVERIFY(labels.contains("Ordinary transaction"));
    QVERIFY(labels.contains("300 bytes · 250 vbytes · weight 1,000"));
    QVERIFY(labels.contains("1,000 atoms · 4.0 atom/vB"));
    QVERIFY(labels.contains("2 OP_RETURN outputs. Standard transactions carry at most one; this one does not keep to the standard rules."));
    // One coin is not known: no total of the inputs.
    QVERIFY(labels.contains("3 inputs · 4 outputs, 79,000 atoms"));
    const QString address_1{AddressOf(KeyScript(1))};
    const FextTransactionTableModel& inputs{*window->inputsModel()};
    QCOMPARE(inputs.rowCount(), 3);
    const auto in = [&](int row, int column) { return inputs.index(row, column).data().toString(); };
    QCOMPARE(in(0, FextTransactionTableModel::IN_ADDRESS), address_1);
    QCOMPARE(in(0, FextTransactionTableModel::IN_NOTES), QString{"paid by"});
    QCOMPARE(in(0, FextTransactionTableModel::IN_AMOUNT), QString{"50,000 atoms"});
    QCOMPARE(in(0, FextTransactionTableModel::IN_COIN), QString{"block 90"});
    QCOMPARE(in(1, FextTransactionTableModel::IN_NOTES), QString{"same address as input 0"});
    QCOMPARE(in(1, FextTransactionTableModel::IN_COIN), QString{"coinbase, block 91"});
    QCOMPARE(in(2, FextTransactionTableModel::IN_AMOUNT), QString{"not known"});
    QVERIFY(in(2, FextTransactionTableModel::IN_ADDRESS).startsWith("not known"));
    QCOMPARE(inputs.previousOutputAt(0), fext::TxidText(Txid(100)) + ":1");
    const CScript payer{KeyScript(1)};
    QCOMPARE(inputs.scriptHexAt(0), QString::fromStdString(HexStr(payer)));
    const FextTransactionTableModel& outputs{*window->outputsModel()};
    QCOMPARE(outputs.rowCount(), 4);
    const auto out = [&](int row, int column) { return outputs.index(row, column).data().toString(); };
    QCOMPARE(out(0, FextTransactionTableModel::OUT_KIND), QString{"this message"});
    QVERIFY(outputs.index(0, FextTransactionTableModel::OUT_KIND).data(Qt::FontRole).value<QFont>().bold());
    QCOMPARE(out(0, FextTransactionTableModel::OUT_ADDRESS), QString{"hello"});
    QCOMPARE(out(1, FextTransactionTableModel::OUT_KIND), QString{"message"});
    QCOMPARE(out(1, FextTransactionTableModel::OUT_NOTES), QString{"another OP_RETURN output (not standard)"});
    QCOMPARE(out(2, FextTransactionTableModel::OUT_KIND), QString{"payment or change"});
    QCOMPARE(out(2, FextTransactionTableModel::OUT_NOTES), QString{"back to the address of input 0"});
    QCOMPARE(out(3, FextTransactionTableModel::OUT_ADDRESS), AddressOf(KeyScript(2)));
    QCOMPARE(outputs.addressAt(3), AddressOf(KeyScript(2)));
    // No role but the text holds anything of the chain, and no cell has a tooltip.
    for (int row = 0; row < outputs.rowCount(); ++row) {
        for (int column = 0; column < outputs.columnCount(); ++column) QVERIFY(!outputs.index(row, column).data(Qt::ToolTipRole).isValid());
    }
    Shot(*window, "transaction-view");
    // The other message's details, from its row in the outputs.
    QVERIFY(QTest::qWaitForWindowExposed(window));
    QTableView& view{*window->outputsView()};
    const QModelIndex other{outputs.index(1, FextTransactionTableModel::OUT_KIND)};
    view.scrollTo(other);
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::NoModifier, view.visualRect(other).center());
    QTest::mouseDClick(view.viewport(), Qt::LeftButton, Qt::NoModifier, view.visualRect(other).center());
    FextMessageActions& actions{*f.page->messageActions()};
    QCOMPARE(int(actions.detailsWindows().size()), 1);
    FextMessageDialog* const details{actions.detailsWindows().front()};
    QCOMPARE(details->messageId().vout, uint32_t{1});
    QVERIFY(WaitFor([&] { return !details->reading(); }));
    QCOMPARE(details->textView()->copiedText(), QString{"second"});
    // The transaction once more: the same view, raised.
    actions.showTransaction(0);
    QCOMPARE(int(actions.transactionWindows().size()), 1);
}

//! The transaction view of each kind of transaction: a coinbase (no payer, its data as bytes, the witness
//! commitment, no fee), the MWEB integrating transaction (no input paid; its first output holds the coins inside
//! MWEB), a peg-in, a payer whose script has no address, and a coin still looked up, which the view reads again until
//! it is known.
void FextViewTests::transactionOfEachKind()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    const auto add = [&](int32_t height, uint32_t vout, const std::string& text, const opreturn::TxBrief& brief, opreturn::TxView view) {
        AddOutputRow(record, {height, 0}, vout, Script(text), brief);
        view.key = {height, 0};
        view.txid = brief.txid;
        view.tx_flags = brief.tx_flags;
        view.version = 2;
        view.size = 300;
        view.vsize = 250;
        view.weight = 1000;
        record.AddTransaction(view);
        record.SetBlock(height, BlockId(uint32_t(height)), 1700000000 + uint32_t(height));
    };
    const auto output = [](CAmount value, const CScript& script, bool row = false) {
        opreturn::TxOutView out;
        out.value = value;
        out.script = script;
        out.script_size = uint32_t(script.size());
        out.is_row = row;
        return out;
    };
    const auto coin = [](uint32_t prev_n, CAmount value, const CScript& script, uint32_t height, bool pegout = false) {
        opreturn::TxInView in;
        in.prevout = COutPoint(Txid(prev_n), 0);
        in.spent_state = opreturn::SpentState::KNOWN;
        in.spent = Coin(CTxOut(value, script), int(height), false, pegout);
        in.spent_script_size = uint32_t(script.size());
        return in;
    };
    const std::vector<unsigned char> coinbase_data{0x02, 0x39, 0x30, 0x0b, '/', 'p', 'o', 'o', 'l', '/', 0x00, 0xff, '<', 'b', '>'};
    const CScript hog_in{CScript() << OP_8 << std::vector<unsigned char>(32, 0x11)};
    const CScript hog_out{CScript() << OP_8 << std::vector<unsigned char>(32, 0x33)};
    const CScript pegin{CScript() << OP_9 << std::vector<unsigned char>(32, 0x22)};
    const CScript commitment{CScript() << OP_RETURN << std::vector<unsigned char>{0xaa, 0x21, 0xa9, 0xed, 1, 2, 3, 4}};
    const CScript no_address{CScript() << OP_TRUE};
    const auto script_of = [](const std::string& text) {
        const std::vector<unsigned char> bytes{Script(text)};
        return CScript(bytes.begin(), bytes.end());
    };

    // A coinbase: its one input spends no coin, its data are the miner's.
    opreturn::TxBrief coinbase{Brief(20, 1700000010)};
    coinbase.paid_by_kind = opreturn::PaidByKind::COINBASE;
    coinbase.paid_by.clear();
    coinbase.fee = -1;
    coinbase.tx_flags = opreturn::TX_COINBASE;
    opreturn::TxView coinbase_view;
    opreturn::TxInView coinbase_in;
    coinbase_in.spent_state = opreturn::SpentState::NONE;
    coinbase_in.script_sig = CScript(coinbase_data.begin(), coinbase_data.end());
    coinbase_view.vin = {coinbase_in};
    coinbase_view.vout = {output(0, script_of("from the miner"), true), output(5000000000, KeyScript(20)), output(0, commitment)};
    add(0, 0, "from the miner", coinbase, coinbase_view);
    // The MWEB integrating transaction: its input 0 spends the coins inside MWEB, its input 1 a peg-in; its first output
    // holds the coins inside MWEB again, the others peg out.
    opreturn::TxBrief hogex{Brief(21, 1700000011)};
    hogex.paid_by_kind = opreturn::PaidByKind::HOGEX;
    hogex.paid_by.clear();
    hogex.fee = -1;
    hogex.tx_flags = opreturn::TX_HOGEX;
    opreturn::TxView hogex_view;
    hogex_view.vin = {coin(120, 1000000, hog_in, 10), coin(121, 20000, pegin, 10)};
    hogex_view.vout = {output(1015000, hog_out), output(0, script_of("from a peg-out"), true), output(5000, KeyScript(21))};
    add(1, 1, "from a peg-out", hogex, hogex_view);
    // A peg-in: one output moves coins into MWEB.
    opreturn::TxBrief pegin_brief{Brief(22, 1700000012)};
    pegin_brief.tx_flags = opreturn::TX_HAS_PEGIN | opreturn::TX_HAS_MWEB;
    pegin_brief.fee = -1;
    opreturn::TxView pegin_view;
    pegin_view.vin = {coin(122, 50000, KeyScript(22), 9)};
    pegin_view.vout = {output(0, script_of("into MWEB"), true), output(30000, pegin), output(19000, KeyScript(22))};
    pegin_view.n_pegin = 1;
    pegin_view.n_kernel = 1;
    add(2, 0, "into MWEB", pegin_brief, pegin_view);
    // Its coin is still looked up.
    opreturn::TxBrief pending{Brief(23, 1700000013)};
    pending.paid_by_kind = opreturn::PaidByKind::PENDING;
    pending.paid_by.clear();
    pending.fee = -1;
    pending.tx_flags = opreturn::TX_SPENT_PENDING;
    opreturn::TxView pending_view;
    opreturn::TxInView looked_up;
    looked_up.prevout = COutPoint(Txid(123), 0);
    looked_up.spent_state = opreturn::SpentState::PENDING;
    pending_view.vin = {looked_up};
    pending_view.vout = {output(0, script_of("soon known"), true), output(9000, KeyScript(23))};
    add(3, 0, "soon known", pending, pending_view);
    // Paid by a coin whose script has no address, with another coin of that script and change back to it; it also
    // has an MWEB part.
    opreturn::TxBrief scripted{Brief(24, 1700000014)};
    scripted.paid_by = no_address;
    scripted.tx_flags = opreturn::TX_HAS_MWEB;
    opreturn::TxView scripted_view;
    scripted_view.vin = {coin(124, 7000, no_address, 8), coin(125, 2000, no_address, 8)};
    scripted_view.vout = {output(0, script_of("from a script"), true), output(6000, KeyScript(24)), output(2000, no_address)};
    scripted_view.fee = 1000;
    scripted_view.n_pegin = 2;
    scripted_view.n_pegout = 1;
    scripted_view.n_kernel = 3;
    add(4, 0, "from a script", scripted, scripted_view);
    // A payer whose coin this node does not have.
    opreturn::TxBrief unavailable{Brief(26, 1700000015)};
    unavailable.paid_by_kind = opreturn::PaidByKind::UNAVAILABLE;
    unavailable.paid_by.clear();
    unavailable.fee = -1;
    opreturn::TxView unavailable_view;
    opreturn::TxInView unknown;
    unknown.prevout = COutPoint(Txid(126), 0);
    unknown.spent_state = opreturn::SpentState::UNAVAILABLE;
    unavailable_view.vin = {unknown};
    unavailable_view.vout = {output(0, script_of("from an old coin"), true)};
    add(5, 0, "from an old coin", unavailable, unavailable_view);
    record.Show({{0, 5}});
    f.page->attachRecord(f.record);
    f.messages();
    QCOMPARE(f.kinds(), QString{"MMMMMM"});
    const auto cell = [](const FextTransactionTableModel& model, int row, int column) { return model.index(row, column).data().toString(); };
    using Table = FextTransactionTableModel;

    FextTransactionDialog* const coinbase_window{OpenTransaction(f, 0)};
    QVERIFY(coinbase_window && coinbase_window->details()->read);
    QStringList labels{LabelTexts(*coinbase_window)};
    QVERIFY(labels.contains("Coinbase: new coins for the miner"));
    QVERIFY(labels.contains("none: new coins pay no fee"));
    const Table& coinbase_in_table{*coinbase_window->inputsModel()};
    QCOMPARE(cell(coinbase_in_table, 0, Table::IN_SPENDS), QString{"new coins (coinbase)"});
    for (const int column : {Table::IN_ADDRESS, Table::IN_AMOUNT, Table::IN_COIN, Table::IN_NOTES}) QCOMPARE(cell(coinbase_in_table, 0, column), QString{});
    const Table& coinbase_out_table{*coinbase_window->outputsModel()};
    QCOMPARE(cell(coinbase_out_table, 0, Table::OUT_KIND), QString{"this message"});
    QCOMPARE(cell(coinbase_out_table, 1, Table::OUT_KIND), QString{"payment or change"});
    QCOMPARE(cell(coinbase_out_table, 2, Table::OUT_KIND), QString{"witness commitment"});
    // Its data as bytes and printable ASCII, never as text.
    FextTextView* const data_view{coinbase_window->findChild<FextTextView*>()};
    QVERIFY(data_view && data_view->isVisibleTo(coinbase_window));
    QCOMPARE(data_view->toPlainText(), QString{"00000000  02 39 30 0b 2f 70 6f 6f  6c 2f 00 ff 3c 62 3e     .90./pool/..<b>"});

    FextTransactionDialog* const hogex_window{OpenTransaction(f, 1)};
    QVERIFY(hogex_window && hogex_window->details()->read);
    QVERIFY(LabelTexts(*hogex_window).contains("HogEx: the MWEB peg-outs of this block"));
    const Table& hogex_in{*hogex_window->inputsModel()};
    QCOMPARE(cell(hogex_in, 0, Table::IN_NOTES), QString{});
    QCOMPARE(cell(hogex_in, 1, Table::IN_NOTES), QString{});
    const Table& hogex_out{*hogex_window->outputsModel()};
    QCOMPARE(cell(hogex_out, 0, Table::OUT_KIND), QString{"coins held in MWEB"});
    QCOMPARE(cell(hogex_out, 0, Table::OUT_ADDRESS), QString{"script"});
    QCOMPARE(cell(hogex_out, 0, Table::OUT_NOTES), QString{});
    QCOMPARE(cell(hogex_out, 1, Table::OUT_KIND), QString{"this message"});
    QCOMPARE(cell(hogex_out, 2, Table::OUT_KIND), QString{"payment or change"});

    FextTransactionDialog* const pegin_window{OpenTransaction(f, 2)};
    QVERIFY(pegin_window && pegin_window->details()->read);
    QCOMPARE(cell(*pegin_window->outputsModel(), 1, Table::OUT_KIND), QString{"MWEB peg-in"});
    QCOMPARE(cell(*pegin_window->outputsModel(), 2, Table::OUT_NOTES), QString{"back to the address of input 0"});
    QVERIFY(LabelTexts(*pegin_window).contains("This transaction also has an MWEB part: 1 peg-in, 0 peg-outs, 1 kernel. MWEB amounts and addresses are hidden by design."));
    QVERIFY(LabelTexts(*pegin_window).contains("not known: the transaction has an MWEB part, whose amounts are hidden by design"));

    FextTransactionDialog* const pending_window{OpenTransaction(f, 3)};
    QVERIFY(pending_window && pending_window->details()->read);
    QCOMPARE(cell(*pending_window->inputsModel(), 0, Table::IN_ADDRESS), QString{"looking up…"});
    QVERIFY(LabelTexts(*pending_window).contains("not known yet: the coins it spends are still being looked up"));
    // The coin becomes known, and the index says so: the view reads the whole transaction again.
    pending.paid_by_kind = opreturn::PaidByKind::SCRIPT;
    pending.paid_by = KeyScript(25);
    pending.fee = 1000;
    pending.tx_flags = 0;
    pending_view.vin = {coin(123, 10000, KeyScript(25), 7)};
    pending_view.fee = 1000;
    add(3, 0, "soon known", pending, pending_view);
    RecordChange update{Change(RecordChange::ROWS_UPDATED)};
    update.updated = {3, 3};
    record.Notify(update);
    QVERIFY(WaitFor([&] { return cell(*pending_window->inputsModel(), 0, Table::IN_ADDRESS) == AddressOf(KeyScript(25)); }));
    QCOMPARE(cell(*pending_window->inputsModel(), 0, Table::IN_AMOUNT), QString{"10,000 atoms"});
    QVERIFY(WaitFor([&] { return LabelTexts(*pending_window).contains("1,000 atoms · 4.0 atom/vB"); }));

    FextTransactionDialog* const scripted_window{OpenTransaction(f, 4)};
    QVERIFY(scripted_window && scripted_window->details()->read);
    QCOMPARE(cell(*scripted_window->inputsModel(), 0, Table::IN_ADDRESS), QString{"script"});
    QCOMPARE(cell(*scripted_window->inputsModel(), 0, Table::IN_NOTES), QString{"paid by"});
    QCOMPARE(scripted_window->inputsModel()->scriptHexAt(0), QString{"51"});
    QVERIFY(scripted_window->inputsModel()->addressAt(0).isEmpty());
    // Without an address, the notes speak of the script.
    QCOMPARE(cell(*scripted_window->inputsModel(), 1, Table::IN_NOTES), QString{"same script as input 0"});
    QCOMPARE(cell(*scripted_window->outputsModel(), 2, Table::OUT_NOTES), QString{"back to the script of input 0"});
    QVERIFY(LabelTexts(*scripted_window).contains("This transaction also has an MWEB part: 2 peg-ins, 1 peg-out, 3 kernels. MWEB amounts and addresses are hidden by design."));

    // The details windows: who paid, and the note on what that does not prove only where a coin is spent.
    const QString note{"The coin spent by the first input; not proof of who wrote this."};
    const auto note_shown = [&](FextMessageDialog& window) {
        for (const QLabel* label : window.findChildren<QLabel*>()) {
            if (label->text() == note) return label->isVisibleTo(&window);
        }
        return false;
    };
    struct Payer {
        int row;
        QString paid_by;
        QString output;
        bool note;
    };
    const std::vector<Payer> payers{
        {0, "new coins (coinbase): the miner's payout, which spends no coin", "Output 0", false},
        {1, "MWEB peg-out: the paying side is inside MWEB, hidden by design", "Output 1", false},
        {4, "a script without an address", "Output 0", true},
        {5, "not known: this node no longer has the data of the coin (it may prune old blocks)", "Output 0", true},
    };
    for (const Payer& payer : payers) {
        FextMessageDialog* const window{OpenDetails(f, payer.row)};
        QVERIFY(window && window->details()->read);
        const QStringList texts{LabelTexts(*window)};
        QVERIFY2(texts.contains(payer.paid_by), qPrintable(texts.join(" | ")));
        QVERIFY(texts.contains(payer.output));
        QCOMPARE(note_shown(*window), payer.note);
    }
}

//! The keyboard reaches what the mouse does. Enter on another message of a transaction view opens its details (a
//! double click on a payment opens nothing). The ids of the windows (transaction ID, block hash, the payer's address)
//! take the focus by Tab and copy themselves, by Ctrl+C or their own menu, as plain text only.
void FextViewTests::keyboardOpensAndCopies()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    opreturn::TxBrief brief{Brief(4, 1700000000)};
    brief.n_out = 3;
    brief.n_rows = 2;
    brief.tx_flags = opreturn::TX_MULTI_OPRETURN;
    AddOutputRow(record, {0, 0}, 0, Script("first"), brief);
    AddOutputRow(record, {0, 1}, 1, Script("second"), brief);
    record.AddTransaction(MakeTxView(0, 4, {Script("first"), Script("second")}, {{20000, KeyScript(2)}}, {KnownCoin(100, 50000, brief.paid_by, 9)}));
    record.SetBlock(0, BlockId(7), 1700000000);
    record.Show({{0, 0}});
    f.page->attachRecord(f.record);
    f.messages();
    QCOMPARE(f.kinds(), QString{"MM"});
    FextMessageActions& actions{*f.page->messageActions()};
    FextTransactionDialog* const transaction{OpenTransaction(f, 0)};
    QVERIFY(transaction);
    QVERIFY(QTest::qWaitForWindowExposed(transaction));
    QTableView& outputs{*transaction->outputsView()};
    const QModelIndex payment{transaction->outputsModel()->index(2, FextTransactionTableModel::OUT_KIND)};
    QCOMPARE(payment.data().toString(), QString{"payment or change"});
    QTest::mouseClick(outputs.viewport(), Qt::LeftButton, Qt::NoModifier, outputs.visualRect(payment).center());
    QTest::mouseDClick(outputs.viewport(), Qt::LeftButton, Qt::NoModifier, outputs.visualRect(payment).center());
    QCOMPARE(int(actions.detailsWindows().size()), 0);
    outputs.setCurrentIndex(transaction->outputsModel()->index(1, FextTransactionTableModel::OUT_KIND));
    QTest::keyClick(&outputs, Qt::Key_Return);
    QCOMPARE(int(actions.detailsWindows().size()), 1);
    FextMessageDialog* const details{actions.detailsWindows().front()};
    QCOMPARE(details->messageId().vout, uint32_t{1});
    QVERIFY(WaitFor([&] { return !details->reading(); }));

    // Tab reaches the ids after the message and the tables, so that a window opens with the focus on its content.
    const auto tab_chain = [](QWidget& window) {
        std::vector<QWidget*> chain;
        for (QWidget* widget = window.nextInFocusChain(); widget != &window; widget = widget->nextInFocusChain()) {
            if ((widget->focusPolicy() & Qt::TabFocus) && widget->isVisibleTo(&window)) chain.push_back(widget);
        }
        return chain;
    };
    const auto before_ids = [&](QWidget& window, QWidget* content) {
        const std::vector<QWidget*> chain{tab_chain(window)};
        bool content_seen{false};
        for (QWidget* const widget : chain) {
            if (widget == content) content_seen = true;
            if (dynamic_cast<FextIdLabel*>(widget) && !content_seen) return false;
        }
        return content_seen && !chain.empty() && !dynamic_cast<FextIdLabel*>(chain.front());
    };
    QVERIFY(before_ids(*details, details->textView()));
    QVERIFY(before_ids(*transaction, transaction->outputsView()));

    // The ids of both windows.
    const auto id_label = [](QWidget& window, const QString& text) -> FextIdLabel* {
        for (QLabel* const label : window.findChildren<QLabel*>()) {
            if (label->text() == text) return dynamic_cast<FextIdLabel*>(label);
        }
        return nullptr;
    };
    const QString txid{fext::TxidText(Txid(4))};
    const QString hash{fext::TxidText(BlockId(7))};
    const QString payer{AddressOf(brief.paid_by)};
    for (FextIdLabel* const label : {id_label(*details, txid), id_label(*details, hash), id_label(*details, payer), id_label(*transaction, txid), id_label(*transaction, hash)}) {
        QVERIFY(label);
        QCOMPARE(label->focusPolicy(), Qt::StrongFocus);
        QApplication::clipboard()->clear();
        label->setFocus();
        QTest::keyClick(label, Qt::Key_C, Qt::ControlModifier);
        QCOMPARE(QApplication::clipboard()->text(), label->text());
        QCOMPARE(QApplication::clipboard()->mimeData()->formats(), QStringList{"text/plain"});
    }
    // Its own menu has one entry, which copies the same way.
    FextIdLabel& hash_label{*id_label(*details, hash)};
    QApplication::clipboard()->clear();
    // A right click given to the window, which makes the context menu event of it.
    QVERIFY(QTest::qWaitForWindowExposed(details));
    QTest::mouseClick(details->windowHandle(), Qt::RightButton, Qt::NoModifier, hash_label.mapTo(details, QPoint(2, 2)));
    QVERIFY(WaitFor([&] { return hash_label.findChild<QMenu*>() != nullptr; }));
    QMenu* const menu{hash_label.findChild<QMenu*>()};
    QVERIFY(menu);
    QCOMPARE(menu->actions().size(), 1);
    QCOMPARE(menu->actions().front()->text(), QString{"Copy"});
    menu->actions().front()->trigger();
    menu->close();
    QCOMPARE(QApplication::clipboard()->text(), hash);
    QCOMPARE(QApplication::clipboard()->mimeData()->formats(), QStringList{"text/plain"});
}

namespace {

//! Asks for the copy menu of a row of a transaction view's table, as a right click on the row does, and runs `use` on
//! the menu while it shows. `use` is posted before the menu is asked for, so it runs from the event loop: it runs
//! whether the code that shows the menu returns at once or only when the menu has closed. Whether `use` ran.
bool UseCopyMenu(QTableView& view, int row, const std::function<void(QMenu&)>& use)
{
    bool ran{false};
    // The posted call goes with `context`: one that has not run cannot run once this function has returned.
    QObject context;
    QTimer::singleShot(0, &context, [&] {
        QMenu* const menu{qobject_cast<QMenu*>(QApplication::activePopupWidget())};
        if (!menu) return;
        ran = true;
        use(*menu);
    });
    Q_EMIT view.customContextMenuRequested(view.visualRect(view.model()->index(row, 0)).center());
    return WaitFor([&] { return ran; });
}

} // namespace

//! The copy menu of the transaction view's tables. Each entry copies what it names of the row the menu was opened
//! on (the address, the amount, the script, and for an input the output it spends), chosen with the keyboard or the
//! mouse; an entry for something the row does not have is off, and a click on it copies nothing. Escape and a click
//! beside the menu close it, and a menu that closed is deleted. The window can be closed while its menu is open,
//! which deletes the window: the menu goes with it and nothing is copied.
void FextViewTests::transactionCopyMenu()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    opreturn::TxBrief brief{Brief(1, 1700000000)};
    brief.n_in = 2;
    brief.n_out = 2;
    brief.paid_by = KeyScript(1);
    AddOutputRow(record, {0, 0}, 0, Script("hello"), brief);
    // The second input spends a coin whose data this node does not have: only the output it spends is known.
    opreturn::TxInView unavailable;
    unavailable.prevout = COutPoint(Txid(102), 2);
    unavailable.spent_state = opreturn::SpentState::UNAVAILABLE;
    record.AddTransaction(MakeTxView(0, 1, {Script("hello")}, {{20000, KeyScript(2)}}, {KnownCoin(100, 50000, KeyScript(1), 90), unavailable}));
    record.SetBlock(0, BlockId(0), 1700000000);
    record.Show({{0, 0}});
    f.page->attachRecord(f.record);
    f.messages();
    const QPointer<FextTransactionDialog> window{OpenTransaction(f, 0)};
    QVERIFY(window);
    QVERIFY(QTest::qWaitForWindowExposed(window));
    QClipboard& clipboard{*QApplication::clipboard()};
    const QString untouched{"nothing was copied"};
    // A menu that closed is deleted, so that menus do not pile up in a window that stays open.
    const auto no_menu_left = [&] { return WaitFor([&] { return window->findChildren<QMenu*>().isEmpty(); }); };

    // The entries of a row's menu, each chosen in a menu of its own: "<entry>: <the text it copied>" for an entry
    // that is on, chosen with Return (`keyboard`) or with a click, and "<entry>: off" for an entry that is off: a
    // click on it copies nothing and leaves the menu open, and Escape then closes the menu.
    const auto entries_of = [&](QTableView* view, int row, bool keyboard) {
        QStringList lines;
        for (int entry = 0, count = 1; entry < count; ++entry) {
            clipboard.setText(untouched);
            QString name;
            bool on{false};
            bool stayed_open{false};
            const bool used{UseCopyMenu(*view, row, [&](QMenu& menu) {
                count = menu.actions().size();
                QAction* const action{menu.actions().at(entry)};
                name = action->text();
                on = action->isEnabled();
                if (on && keyboard) {
                    menu.setActiveAction(action);
                    QTest::keyClick(&menu, Qt::Key_Return);
                    return;
                }
                QTest::mouseClick(menu.windowHandle(), Qt::LeftButton, Qt::NoModifier, menu.actionGeometry(action).center());
                if (on) return;
                stayed_open = menu.isVisible();
                QTest::keyClick(&menu, Qt::Key_Escape);
            })};
            if (!used) return QStringList{"no menu showed"};
            if (!no_menu_left()) return QStringList{"a menu that closed was not deleted"};
            const QString copied{clipboard.text()};
            if (on) {
                lines << name + ": " + copied;
            } else {
                lines << name + (stayed_open && copied == untouched ? QString{": off"} : ": off, but a click chose it (" + copied + ")");
            }
        }
        return lines;
    };
    const auto hex = [](const CScript& script) { return QString::fromStdString(HexStr(script)); };
    QCOMPARE(entries_of(window->inputsView(), 0, /*keyboard=*/true),
             (QStringList{"Copy address: " + AddressOf(KeyScript(1)), "Copy amount: 50,000 atoms", "Copy script as hex: " + hex(KeyScript(1)),
                          "Copy previous output: " + fext::TxidText(Txid(100)) + ":1"}));
    QCOMPARE(entries_of(window->inputsView(), 1, /*keyboard=*/false),
             (QStringList{"Copy address: off", "Copy amount: off", "Copy script as hex: off", "Copy previous output: " + fext::TxidText(Txid(102)) + ":2"}));
    // The message's output has no address; it holds no coins, and that amount is copied.
    QCOMPARE(entries_of(window->outputsView(), 0, /*keyboard=*/true), (QStringList{"Copy address: off", "Copy amount: 0 atoms", "Copy script as hex: 6a0568656c6c6f"}));
    QCOMPARE(entries_of(window->outputsView(), 1, /*keyboard=*/false),
             (QStringList{"Copy address: " + AddressOf(KeyScript(2)), "Copy amount: 20,000 atoms", "Copy script as hex: " + hex(KeyScript(2))}));

    // Escape, and a click beside the menu, close it; no entry is chosen.
    for (const bool escape : {true, false}) {
        clipboard.setText(untouched);
        bool closed{false};
        QVERIFY(UseCopyMenu(*window->outputsView(), 1, [&](QMenu& menu) {
            if (escape) {
                QTest::keyClick(&menu, Qt::Key_Escape);
            } else {
                // A corner of the window that the menu does not cover.
                QPoint beside{2, 2};
                if (menu.geometry().contains(window->mapToGlobal(beside))) beside = window->rect().bottomRight() - QPoint{2, 2};
                QTest::mouseClick(window->windowHandle(), Qt::LeftButton, Qt::NoModifier, beside);
            }
            closed = !menu.isVisible();
        }));
        QVERIFY(closed);
        QVERIFY(no_menu_left());
        QCOMPARE(clipboard.text(), untouched);
    }

    // The window is closed while its menu is open, as the desktop can close any window at any time. That deletes the
    // window, and the menu with it.
    QPointer<QMenu> open_menu;
    QVERIFY(UseCopyMenu(*window->outputsView(), 1, [&](QMenu& menu) {
        open_menu = &menu;
        window->close();
    }));
    QVERIFY(WaitFor([&] { return window.isNull(); }));
    QVERIFY(open_menu.isNull());
    QVERIFY(!QApplication::activePopupWidget());
    QCOMPARE(clipboard.text(), untouched);
}

//! The transaction of an unconfirmed message comes from the mempool; when it leaves the mempool, the view and the
//! details window say so and keep what they showed.
void FextViewTests::unconfirmedTransaction()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    record.Show({});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(600, "waiting"));
    record.PublishMempool();
    opreturn::TxView view{MakeTxView(-1, 600, {Script("waiting")}, {{7000, KeyScript(3)}}, {KnownCoin(601, 8000, KeyScript(4), 50)})};
    view.key = {-1, 0};
    view.fee = 1000;
    view.version = -1; // four bytes 0xff, which the consensus rules read as an unsigned number
    record.SetMempoolTransaction(Txid(600), view);
    f.page->attachRecord(f.record);
    f.messages();
    QCOMPARE(f.kinds(), QString{"U"});
    FextTransactionDialog* const window{OpenTransaction(f, 0, true)};
    QVERIFY(window);
    QVERIFY(window->details() && window->details()->read);
    QVERIFY(LabelTexts(*window).contains("Unconfirmed, first seen " + GUIUtil::dateTimeStr(1800000000)));
    QVERIFY(LabelTexts(*window).contains("version 4,294,967,295 · lock time 0 (none)"));
    QVERIFY(LabelTexts(*window).contains("1 input, 8,000 atoms · 2 outputs, 7,000 atoms"));
    QCOMPARE(window->outputsModel()->index(0, FextTransactionTableModel::OUT_ADDRESS).data().toString(), QString{"waiting"});
    QCOMPARE(window->inputsModel()->index(0, FextTransactionTableModel::IN_ADDRESS).data().toString(), AddressOf(KeyScript(4)));
    FextMessageDialog* const details{OpenDetails(f, 0)};
    QVERIFY(details);

    record.RemoveUnconfirmed(Txid(600), MempoolRemovalReason::EXPIRED);
    record.PublishMempool();
    QVERIFY(WaitFor([&] { return LabelTexts(*window).contains("This transaction is no longer in this node's mempool"); }));
    QVERIFY(WaitFor([&] { return LabelTexts(*details).contains("This message is no longer in this node's mempool"); }));
    QCOMPARE(window->outputsModel()->rowCount(), 2);
}

//! The row menu acts on the row it opened on: each entry is enabled only where it applies, the ids, the payer's
//! address and the height are copied from what the list read, and the text and the bytes after a worker read them.
void FextViewTests::rowMenuAndCopy()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageWithTransaction(record, 0, "two\nlines", 1);
    AddMessageWithTransaction(record, 5, "after a gap", 6);
    record.Show({{0, 0}, {5, 5}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "unconfirmed"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    f.messages();
    QCOMPARE(f.kinds(), QString{"MGMU"});
    FextMessageActions& actions{*f.page->messageActions()};
    QMenu& menu{*actions.rowMenu()};
    // Every entry, the submenu's included, by its text.
    std::map<QString, QAction*> entries;
    for (QAction* const action : menu.actions()) {
        if (action->isSeparator()) continue;
        entries[action->text()] = action;
        if (action->menu()) {
            for (QAction* const sub : action->menu()->actions()) entries[sub->text()] = sub;
        }
    }
    for (const char* text : {"Show details", "Show transaction", "Copy text", "Copy as hex", "Message bytes", "Whole script", "Copy transaction ID",
                             "Copy message ID", "Copy paid-by address", "Copy block height"}) {
        QVERIFY2(entries.count(text), text);
    }
    const auto copied = [&](const char* entry) {
        QApplication::clipboard()->clear();
        entries[entry]->trigger();
        if (!WaitFor([&] { return actions.copySettled(); })) return QString{"(not settled)"};
        return QApplication::clipboard()->text();
    };

    // A confirmed message. (Only a menu opened on the table shows its entry to expand a row, see fextexpandtests.cpp.)
    actions.prepareRowMenu(0);
    QVERIFY(!entries["Expand this row"]->isVisible());
    for (const auto& entry : entries) QVERIFY2(entry.second->isEnabled() == (entry.first != "Expand this row"), qPrintable(entry.first));
    QCOMPARE(copied("Copy transaction ID"), fext::TxidText(Txid(1)));
    QCOMPARE(copied("Copy message ID"), fext::TxidText(Txid(1)) + ":0");
    QCOMPARE(copied("Copy paid-by address"), AddressOf(Brief(1, 0).paid_by));
    QCOMPARE(copied("Copy block height"), QString{"0"});
    QCOMPARE(copied("Copy text"), QString{"two\nlines"});
    QCOMPARE(copied("Message bytes"), QString{"74776f0a6c696e6573"});
    QCOMPARE(copied("Whole script"), QString{"6a0974776f0a6c696e6573"});
    QCOMPARE(QApplication::clipboard()->mimeData()->formats(), QStringList{"text/plain"});
    entries["Show details"]->trigger();
    QCOMPARE(int(actions.detailsWindows().size()), 1);
    entries["Show transaction"]->trigger();
    QCOMPARE(int(actions.transactionWindows().size()), 1);

    // A gap: nothing to act on but the export.
    actions.prepareRowMenu(1);
    for (const auto& entry : entries) QVERIFY2(entry.second->isEnabled() == (entry.first == "Export…"), qPrintable(entry.first));

    // An unconfirmed message has no block, and its payer is not looked up yet.
    actions.prepareRowMenu(3);
    QVERIFY(entries["Copy text"]->isEnabled());
    QVERIFY(!entries["Copy block height"]->isEnabled());
    QVERIFY(!entries["Copy paid-by address"]->isEnabled());
    QCOMPARE(copied("Copy text"), QString{"unconfirmed"});

    // A copy of a message that is gone copies nothing and says so.
    actions.prepareRowMenu(2);
    record.RaiseRemovals();
    record.EraseRows({5, 5});
    record.Show({{0, 0}});
    MessageBoxAnswerer answerer{QString{}};
    QApplication::clipboard()->setText("before");
    entries["Copy text"]->trigger();
    QVERIFY(WaitFor([&] { return actions.copySettled(); }));
    QCOMPARE(QApplication::clipboard()->text(), QString{"before"});
    QVERIFY(WaitFor([&] { return !answerer.texts.isEmpty(); }));
    QCOMPARE(answerer.texts.front(), QString{"The message could not be read, so nothing was copied. It may have left the chain or the mempool."});
    QCOMPARE(answerer.formats.front(), Qt::PlainText);
}

// ---- the export ----

namespace {

//! The lines of a file. An export begins with a byte order mark, which is no part of its first line: it is left
//! out here, and exportFormulaGuard checks that it is there.
QStringList FileLines(const QString& path)
{
    QFile file{path};
    if (!file.open(QIODevice::ReadOnly)) return {};
    QByteArray bytes{file.readAll()};
    if (bytes.startsWith(fext::UTF8_BOM)) bytes.remove(0, int(qstrlen(fext::UTF8_BOM)));
    return QString::fromUtf8(bytes).split('\n');
}

//! An export request of the messages `items` into `path`, with the texts of the program and a disk of `free` bytes.
FextExportRequest ExportRequest(const QString& path, std::vector<FextExportItem> items, uint64_t free = uint64_t{1} << 40)
{
    FextExportRequest request;
    request.path = path;
    request.items = std::move(items);
    request.columns = {"Block", "Time (UTC)", "Transaction ID", "Output", "Paid by", "Fee rate (atom/vB)", "Size (bytes)", "Text", "Hex"};
    request.unconfirmed = "unconfirmed";
    request.payer_script = "script";
    request.payer_pending = "looking up";
    request.payer_unavailable = "not known";
    request.payer_coinbase = "new coins (coinbase)";
    request.payer_hogex = "MWEB peg-out";
    request.free_space = [free](const QString&) { return free; };
    return request;
}

FextExportItem ConfirmedItem(int32_t height, uint32_t n = 0)
{
    FextExportItem item;
    item.confirmed = true;
    item.key = {height, n};
    return item;
}

/**
 * The cells of a line of a CSV file as a lenient reader splits it at `separator`: a quoted part (its doubled quotes
 * made single) and then whatever follows up to the next separator, as Python's csv module reads in its "excel"
 * dialect and as Excel and LibreOffice read. With the comma, the export's own separator, the cells are its fields.
 */
QStringList Cells(const QString& line, QChar separator)
{
    enum class State { START, UNQUOTED, QUOTED, QUOTE_IN_QUOTED };
    QStringList cells;
    QString cell;
    State state{State::START};
    for (const QChar c : line) {
        if (state == State::QUOTED) {
            if (c == '"') {
                state = State::QUOTE_IN_QUOTED;
            } else {
                cell += c;
            }
        } else if (state == State::QUOTE_IN_QUOTED && c == '"') {
            cell += c;
            state = State::QUOTED;
        } else if (c == separator) {
            cells << cell;
            cell.clear();
            state = State::START;
        } else if (state == State::START && c == '"') {
            state = State::QUOTED;
        } else {
            // After a closing quote too: the rest up to the separator is appended.
            cell += c;
            state = State::UNQUOTED;
        }
    }
    cells << cell;
    return cells;
}

//! The cells of the lines that a spreadsheet could take for a formula: the first character other than white space
//! is =, +, - or @ or a full-width form of them. Read with the comma and with the semicolon as the separator.
QStringList FormulaCells(const QStringList& lines)
{
    QStringList found;
    for (const QString& line : lines) {
        for (const QChar separator : {QChar(','), QChar(';')}) {
            for (const QString& cell : Cells(line, separator)) {
                const QString start{cell.trimmed()};
                if (start.isEmpty()) continue;
                const ushort c{start.at(0).unicode()};
                if (c == '=' || c == '+' || c == '-' || c == '@' || c == 0xFF1D || c == 0xFF0B || c == 0xFF0D || c == 0xFF20) {
                    found << QString("separator %1: %2").arg(separator).arg(cell);
                }
            }
        }
    }
    return found;
}

//! Whether the directory holds no file but these.
bool OnlyFiles(const QString& directory, const QStringList& names)
{
    QStringList entries{QDir(directory).entryList(QDir::Files | QDir::Hidden | QDir::System)};
    entries.sort();
    QStringList expected{names};
    expected.sort();
    return entries == expected;
}

} // namespace

//! A field of the export that a spreadsheet could take for a formula gets an apostrophe in front: one that starts with
//! =, +, - or @ (also after white space, and in their full-width forms), a tab, a carriage return or a line feed. So
//! does each semicolon of a field before such a character (also after white space and quotes), where a reader whose
//! separator is the semicolon starts a cell: read with either separator, no cell of an exported file begins like a
//! formula. Every field is quoted with its quotes doubled, and the hex of each message is exact. The file begins
//! with a byte order mark, so that a spreadsheet reads it as UTF-8 and finds these quotes and apostrophes as written.
void FextViewTests::exportFormulaGuard()
{
    for (const char* field : {"=1+1", "+cmd", "-2", "@SUM(A1)", "\tx", "\rx", "\nx", " =1", "\xe3\x80\x80=1", "\xef\xbc\x9d" "1", "\xef\xbc\x8b" "1",
                              "\xef\xbc\x8d" "1", "\xef\xbc\xa0" "1"}) {
        QCOMPARE(QString::fromStdString(fext::CsvField(field)), "\"'" + QString::fromUtf8(field) + "\"");
    }
    for (const char* field : {"1=1", "a+b", "", "'=x", "\xe2\x90\x89=1", "a;b=1", "a;", "a; b", ";;"}) {
        QCOMPARE(QString::fromStdString(fext::CsvField(field)), "\"" + QString::fromUtf8(field) + "\"");
    }
    QCOMPARE(QString::fromStdString(fext::CsvField("say \"hi\"")), QString{"\"say \"\"hi\"\"\""});
    // After a semicolon, where a reader that splits at semicolons starts a cell: an apostrophe directly after it
    // when its next character other than white space and the quote starts a formula.
    const std::vector<std::pair<std::string, std::string>> guarded{
        {"x;=1+1;y", "\"x;'=1+1;y\""},
        {";=cmd|' /C calc'!A0;", "\";'=cmd|' /C calc'!A0;\""},
        {"x;\"=1+1;y", "\"x;'\"\"=1+1;y\""},
        {";-)", "\";'-)\""},
        {"a; +1;\t@b", "\"a;' +1;'\t@b\""},
        {"a;\xe3\x80\x80\xef\xbc\x9d" "1", "\"a;'\xe3\x80\x80\xef\xbc\x9d" "1\""},
        {"=a;-b", "\"'=a;'-b\""},
    };
    for (const auto& sample : guarded) QCOMPARE(QString::fromStdString(fext::CsvField(sample.first)), QString::fromStdString(sample.second));

    // Through an export: the text as the list shows it, with its apostrophe; the hex exact.
    PageFixture f(false);
    FakeRecord& record{*f.record};
    const std::vector<std::string> texts{"=HYPERLINK(\"http://example.com\")", "+1", "-1", "@A1", "\t=1", "plain"};
    std::vector<FextExportItem> items;
    for (size_t i = 0; i < texts.size(); ++i) {
        AddMessageWithTransaction(record, int32_t(i), texts[i], uint32_t(i + 1));
        items.push_back(ConfirmedItem(int32_t(i)));
    }
    record.Show({{0, int32_t(texts.size()) - 1}});
    QTemporaryDir directory;
    const QString path{directory.filePath("formulas.csv")};
    const std::atomic<bool> no_stop{false};
    const FextExportResult result{fext::WriteExport(record, ExportRequest(path, items), no_stop, [] { return true; }, [](const FextExportProgress&) {})};
    QCOMPARE(int(result.outcome), int(FextExportResult::Outcome::SAVED));
    QCOMPARE(int(result.rows), int(texts.size()));
    const QStringList lines{FileLines(path)};
    QCOMPARE(lines.size(), int(texts.size()) + 2);
    QCOMPARE(lines[0], QString{"\"Block\",\"Time (UTC)\",\"Transaction ID\",\"Output\",\"Paid by\",\"Fee rate (atom/vB)\",\"Size (bytes)\",\"Text\",\"Hex\""});
    // The file's first bytes are the byte order mark, by which a spreadsheet knows that the file is UTF-8, and the
    // mark is nowhere else in the file.
    QFile exported{path};
    QVERIFY(exported.open(QIODevice::ReadOnly));
    const QByteArray bytes{exported.readAll()};
    QVERIFY(bytes.startsWith("\xef\xbb\xbf\"Block\","));
    QCOMPARE(bytes.count("\xef\xbb\xbf"), 1);
    QVERIFY(lines.back().isEmpty());
    const QString address{AddressOf(Brief(1, 0).paid_by)};
    QCOMPARE(lines[1], QString{"\"0\",\"2023-11-14T22:13:20Z\",\""} + fext::TxidText(Txid(1)) + "\",\"0\",\"" + address +
                           "\",\"5.0\",\"" + QString::number(texts[0].size()) + "\",\"'=HYPERLINK(\"\"http://example.com\"\")\",\"" + QString::fromStdString(HexStr(MakeUCharSpan(texts[0]))) + "\"");
    QVERIFY(lines[2].contains(",\"'+1\","));
    QVERIFY(lines[3].contains(",\"'-1\","));
    QVERIFY(lines[4].contains(",\"'@A1\","));
    // A tab shows as its control picture, which no spreadsheet runs.
    QVERIFY(lines[5].contains(",\"" + QString(QChar(0x2409)) + "=1\","));
    QVERIFY(lines[6].contains(",\"plain\","));
    for (size_t i = 0; i < texts.size(); ++i) QVERIFY(lines[int(i) + 1].endsWith(",\"" + QString::fromStdString(HexStr(MakeUCharSpan(texts[i]))) + "\""));
    QVERIFY2(FormulaCells(lines).isEmpty(), qPrintable(FormulaCells(lines).join(" | ")));

    // Read as a comma-separated and as a semicolon-separated file, no cell of a file begins like a formula: the
    // texts with semicolons, and a field that ends in a semicolon before one that begins with a formula character.
    const std::vector<std::string> semicolons{"x;=1+1;y", ";=cmd|' /C calc'!A0;", "x;\"=1+1;y", "x; \" @SUM(A1)", "ends with;", ";+1;-1;", ";-)"};
    const auto second = std::make_shared<FakeRecord>();
    std::vector<FextExportItem> second_items;
    for (size_t i = 0; i < semicolons.size(); ++i) {
        AddMessageWithTransaction(*second, int32_t(i), semicolons[i], uint32_t(i + 1));
        second_items.push_back(ConfirmedItem(int32_t(i)));
    }
    second->Show({{0, int32_t(semicolons.size()) - 1}});
    const QString second_path{directory.filePath("semicolons.csv")};
    const FextExportResult second_result{fext::WriteExport(*second, ExportRequest(second_path, second_items), no_stop, [] { return true; }, [](const FextExportProgress&) {})};
    QCOMPARE(int(second_result.outcome), int(FextExportResult::Outcome::SAVED));
    QStringList second_lines{FileLines(second_path)};
    QCOMPARE(second_lines.size(), int(semicolons.size()) + 2);
    // The text keeps every character, only apostrophes are added; the hex is exact.
    QVERIFY(second_lines[1].contains(",\"x;'=1+1;y\","));
    QVERIFY(second_lines[7].contains(",\";'-)\","));
    for (size_t i = 0; i < semicolons.size(); ++i) {
        QCOMPARE(QString{Cells(second_lines[int(i) + 1], ',').at(7)}.remove('\''), QString::fromStdString(semicolons[i]).remove('\''));
        QVERIFY(second_lines[int(i) + 1].endsWith(",\"" + QString::fromStdString(HexStr(MakeUCharSpan(semicolons[i]))) + "\""));
    }
    for (const auto& fields : std::vector<std::pair<std::string, std::string>>{{"x;", "=1+1"}, {"x; ", "+1"}, {"x;\"", "@A1"}, {"x;", "\xef\xbc\x8d" "1"}}) {
        second_lines << QString::fromStdString(fext::CsvField(fields.first) + "," + fext::CsvField(fields.second));
    }
    QVERIFY2(FormulaCells(second_lines).isEmpty(), qPrintable(FormulaCells(second_lines).join(" | ")));
}

//! The bounds of an export: it does not start when the disk lacks room for its estimate and 64 MiB; it stops when the
//! disk fills while it writes, at its limit of bytes, when the user stops it, when the end of the file cannot be written
//! and when the index removes rows; each time nothing is saved, a file already there is left as it was and no other file
//! is left behind.
void FextViewTests::exportLimits()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    std::vector<FextExportItem> items;
    for (int32_t h = 0; h < 20; ++h) {
        AddMessageWithTransaction(record, h, std::string(1000, char('a' + h)), uint32_t(h + 1));
        items.push_back(ConfirmedItem(h));
    }
    record.Show({{0, 19}});
    QTemporaryDir directory;
    const QString path{directory.filePath("messages.csv")};
    const auto old_file = [&] {
        QFile file{path};
        return file.open(QIODevice::WriteOnly) && file.write("old content") == 11;
    };
    const auto unchanged = [&] { return FileLines(path) == QStringList{"old content"} && OnlyFiles(directory.path(), {"messages.csv"}); };
    const std::atomic<bool> no_stop{false};
    const auto live = [] { return true; };
    const auto no_progress = [](const FextExportProgress&) {};
    using Outcome = FextExportResult::Outcome;

    // Too little room before it starts: the estimate (twice the bytes for the hex, the text) and the margin.
    QVERIFY(old_file());
    FextExportResult result{fext::WriteExport(record, ExportRequest(path, items, fext::EXPORT_DISK_MARGIN), no_stop, live, no_progress)};
    QCOMPARE(int(result.outcome), int(Outcome::NO_SPACE));
    QVERIFY(result.needed > fext::EXPORT_DISK_MARGIN + 20 * 3000);
    QCOMPARE(result.available, fext::EXPORT_DISK_MARGIN);
    QVERIFY(unchanged());

    // The disk fills while it writes: the room is checked again as it writes.
    FextExportRequest filling{ExportRequest(path, items)};
    filling.check_bytes = 4096;
    int looks{0};
    filling.free_space = [&](const QString&) { return ++looks == 1 ? uint64_t{1} << 40 : uint64_t{0}; };
    result = fext::WriteExport(record, filling, no_stop, live, no_progress);
    QCOMPARE(int(result.outcome), int(Outcome::NO_SPACE));
    QVERIFY(looks >= 2);
    QVERIFY(unchanged());

    // Its limit of bytes: here 10,000 for twenty lines of over 3,000 bytes, whose hex alone is 40,000: refused after
    // the sizes were read, before the file is opened (twenty reads, one per message).
    FextExportRequest limited{ExportRequest(path, items)};
    limited.max_bytes = 10000;
    size_t reads{record.ReadSnapshots().size()};
    result = fext::WriteExport(record, limited, no_stop, live, no_progress);
    QCOMPARE(int(result.outcome), int(Outcome::TOO_LARGE));
    QCOMPARE(record.ReadSnapshots().size() - reads, size_t{20});
    QVERIFY(unchanged());
    // 50,000: the hex fits, the texts take it over; it stops where it reaches the limit.
    limited.max_bytes = 50000;
    reads = record.ReadSnapshots().size();
    result = fext::WriteExport(record, limited, no_stop, live, no_progress);
    QCOMPARE(int(result.outcome), int(Outcome::TOO_LARGE));
    QVERIFY(record.ReadSnapshots().size() - reads > 20);
    QVERIFY(unchanged());

    // Stopped by the user after five messages.
    int progress_reports{0};
    int asked{0};
    result = fext::WriteExport(record, ExportRequest(path, items), no_stop, [&] { return ++asked < 30; }, [&](const FextExportProgress&) { ++progress_reports; });
    QCOMPARE(int(result.outcome), int(Outcome::STOPPED));
    QVERIFY(unchanged());

#ifndef WIN32
    // The disk is full when the end of the file is written: four of the lines, which are in the file's buffer till then.
    {
        const FileSizeLimit full{8192};
        result = fext::WriteExport(record, ExportRequest(path, {items.begin(), items.begin() + 4}), no_stop, live, no_progress);
    }
    QCOMPARE(int(result.outcome), int(Outcome::FILE_ERROR));
    QVERIFY(unchanged());
#endif

    // The index removes rows while it reads: what it read may not be the state of its snapshot.
    record.BeforeRead([&](const opreturn::VisibilityRef&) {
        record.BeforeRead(nullptr);
        record.RaiseRemovals();
    });
    result = fext::WriteExport(record, ExportRequest(path, items), no_stop, live, no_progress);
    QCOMPARE(int(result.outcome), int(Outcome::CHANGED));
    QVERIFY(unchanged());

    // A read that fails.
    record.FailNext(FakeRecord::Read::ROW, 1);
    result = fext::WriteExport(record, ExportRequest(path, items), no_stop, live, no_progress);
    QCOMPARE(int(result.outcome), int(Outcome::READ_FAILED));
    QVERIFY(unchanged());

    // A message that left before the export: not in the file, and counted; the others replace the old file whole.
    record.RaiseRemovals();
    record.EraseRows({19, 19});
    record.Show({{0, 18}});
    result = fext::WriteExport(record, ExportRequest(path, items), no_stop, live, no_progress);
    QCOMPARE(int(result.outcome), int(Outcome::SAVED));
    QCOMPARE(int(result.rows), 19);
    QCOMPARE(int(result.left), 1);
    QCOMPARE(FileLines(path).size(), 21);
    QVERIFY(OnlyFiles(directory.path(), {"messages.csv"}));
}

//! Export… in the row menu exports the selected messages, or all that the list holds, through its dialog; the result
//! is a box of plain text that names the file and the number of messages. A NUL is exported as its control picture
//! in the text and as its byte in the hex; an unconfirmed message has "unconfirmed" for its block. More than 100,000
//! messages are refused before anything is read. An export that runs when the page lets go of the index stops and
//! saves nothing.
void FextViewTests::exportFromTheMenu()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageWithTransaction(record, 0, std::string("a\0b", 3), 1);
    AddMessageWithTransaction(record, 1, "second", 2);
    AddMessageWithTransaction(record, 2, "third", 3);
    record.Show({{0, 2}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "unconfirmed message"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    f.messages();
    QCOMPARE(f.kinds(), QString{"MMMU"});
    QTemporaryDir directory;
    const QString path{directory.filePath("export.csv")};
    FextMessageActions& actions{*f.page->messageActions()};
    actions.setExportFileForTest(path);
    FextTableView& view{*f.page->tableView()};
    view.selectionModel()->select(QItemSelection(f.model().index(0, 0), f.model().index(0, Column::COLUMN_COUNT - 1)),
                                  QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    view.selectionModel()->select(QItemSelection(f.model().index(3, 0), f.model().index(3, Column::COLUMN_COUNT - 1)),
                                  QItemSelectionModel::Select | QItemSelectionModel::Rows);
    actions.prepareRowMenu(0);
    MessageBoxAnswerer answerer{QString{}};
    std::map<QString, QAction*> entries;
    for (QAction* const action : actions.rowMenu()->findChildren<QAction*>()) entries[action->text()] = action;
    actions.showRowMenu(&view, view.visualRect(f.model().index(0, Column::MESSAGE_COLUMN)).center());
    actions.rowMenu()->hide();
    entries["Export…"]->trigger();
    FextExportDialog* const dialog{actions.exportDialog()};
    QVERIFY(dialog);
    QCOMPARE(dialog->windowTitle(), QString{"Export FEXT messages"});
    QStringList choices;
    for (const QRadioButton* button : dialog->findChildren<QRadioButton*>()) choices << button->text();
    QCOMPARE(choices, (QStringList{"Selected messages (2)", "All messages the list holds (4)"}));
    Shot(*dialog, "export-dialog");
    // The note is shown whole: the dialog has the height its wrapped text needs.
    QVERIFY(QTest::qWaitForWindowExposed(dialog));
    for (const QLabel* label : dialog->findChildren<QLabel*>()) {
        if (!label->isVisibleTo(dialog) || !label->wordWrap()) continue;
        QVERIFY2(label->height() >= label->heightForWidth(label->width()), qPrintable(QString("%1: %2 < %3").arg(label->text()).arg(label->height()).arg(label->heightForWidth(label->width()))));
    }
    dialog->exportButton()->click();
    QVERIFY(WaitFor([&] { return !actions.exportDialog() && !answerer.texts.isEmpty(); }));
    QCOMPARE(answerer.texts.front(), "Exported 2 messages to " + QDir::toNativeSeparators(path) + ".");
    QCOMPARE(answerer.formats.front(), Qt::PlainText);
    const QStringList lines{FileLines(path)};
    QCOMPARE(lines.size(), 4);
    QVERIFY2(lines[1].contains(",\"a" + QString(QChar(0x2400)) + "b\",\"610062\""), qPrintable(lines[1]));
    QVERIFY2(lines[2].startsWith("\"unconfirmed\",\"2027-01-15T08:00:00Z\",\"" + fext::TxidText(Txid(500)) + "\",\"0\",\"looking up\",\"\","), qPrintable(lines[2]));
    QVERIFY(lines[2].endsWith(",\"unconfirmed message\",\"" + QString::fromStdString(HexStr(MakeUCharSpan(std::string{"unconfirmed message"}))) + "\""));

    // All of them, from the More menu.
    QAction* const more{f.page->findChild<QAction*>("exportAction")};
    QVERIFY(more);
    more->trigger();
    QVERIFY(actions.exportDialog());
    for (QRadioButton* const button : actions.exportDialog()->findChildren<QRadioButton*>()) {
        if (button->text().startsWith("All")) button->setChecked(true);
    }
    answerer.texts.clear();
    actions.exportDialog()->exportButton()->click();
    QVERIFY(WaitFor([&] { return !actions.exportDialog() && !answerer.texts.isEmpty(); }));
    QCOMPARE(answerer.texts.front(), "Exported 4 messages to " + QDir::toNativeSeparators(path) + ".");
    QCOMPARE(FileLines(path).size(), 6);

    // A selection of too many: refused in the dialog, nothing read and no file asked for. Of a list that holds too
    // many, the newest are offered, and not refused.
    int asked{0};
    FextExportDialog refusing{f.record, {}, fext::EXPORT_MAX_ROWS + 1, {}, 300000, [&] { ++asked; return QString{}; }, nullptr};
    refusing.setAttribute(Qt::WA_DeleteOnClose, false);
    QStringList refusing_choices;
    for (const QRadioButton* button : refusing.findChildren<QRadioButton*>()) refusing_choices << button->text();
    QCOMPARE(refusing_choices, (QStringList{"Selected messages (100,001)", "The newest 100,000 messages (the list holds 300,000)"}));
    refusing.exportButton()->click();
    QCOMPARE(asked, 0);
    QVERIFY(!refusing.running());
    bool said{false};
    for (const QLabel* label : refusing.findChildren<QLabel*>()) said = said || label->text() == "These are 100,001 messages, more than an export takes (100,000). Select fewer messages and export them.";
    QVERIFY(said);
    for (QRadioButton* const button : refusing.findChildren<QRadioButton*>()) {
        if (button->text().startsWith("The newest")) button->setChecked(true);
    }
    refusing.exportButton()->click();
    QCOMPARE(asked, 1);

    // The page lets go of the index (the program quits) while an export writes: it stops, saves nothing and leaves no
    // file behind. All four messages: the export's fifth read is its first of the messages' bytes, after it opened
    // its file (it reads the three rows and looks the unconfirmed message up in the index before).
    QTemporaryDir late_directory;
    actions.setExportFileForTest(late_directory.filePath("late.csv"));
    std::atomic<int> reads{0};
    std::atomic<bool> release{false};
    // Released whatever happens, so that a failed check leaves no thread waiting.
    struct Releaser {
        std::atomic<bool>& flag;
        ~Releaser() { flag = true; }
    } releaser{release};
    record.BeforeRead([&](const opreturn::VisibilityRef&) {
        if (++reads != 5) return;
        while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    });
    actions.exportMessages(&view);
    QVERIFY(actions.exportDialog());
    for (QRadioButton* const button : actions.exportDialog()->findChildren<QRadioButton*>()) {
        if (button->text().startsWith("All")) button->setChecked(true);
    }
    answerer.texts.clear();
    actions.exportDialog()->exportButton()->click();
    QVERIFY(WaitFor([&] { return reads.load() >= 5; }));
    f.page->shutdown();
    QVERIFY(!actions.exportDialog());
    release = true;
    QVERIFY(WaitFor([&] { return FextWorker::RunningThreads() == 0; }));
    record.BeforeRead(nullptr);
    QVERIFY(OnlyFiles(late_directory.path(), {}));
    QVERIFY(answerer.texts.isEmpty());
}

//! An export writes the messages the user chose, as the index holds them when it reads: a row whose block was
//! replaced after the list read it (no notification yet) holds another message at its key, which is not written: the
//! chosen one is counted as left. An unconfirmed message that a block took after the dialog opened is written with
//! its block.
void FextViewTests::exportWritesTheChosenMessages()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageWithTransaction(record, 0, "kept", 1);
    AddMessageWithTransaction(record, 1, "replaced", 2);
    record.Show({{0, 1}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(700, "confirmed meanwhile"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    f.messages();
    QCOMPARE(f.kinds(), QString{"MMU"});
    QTemporaryDir directory;
    const QString path{directory.filePath("chosen.csv")};
    FextMessageActions& actions{*f.page->messageActions()};
    actions.setExportFileForTest(path);
    MessageBoxAnswerer answerer{QString{}};
    // Block 1 is replaced by one that holds another message at the same key; the list has not heard of it.
    record.RaiseRemovals();
    record.EraseRows({1, 1});
    AddMessageWithTransaction(record, 1, "another", 3);
    record.Show({{0, 1}});
    actions.exportMessages(f.page->tableView());
    QVERIFY(actions.exportDialog());
    // Then block 2 takes the unconfirmed message: its row shows, and the unconfirmed list lets it go.
    AddMessageWithTransaction(record, 2, "confirmed meanwhile", 700);
    record.Show({{0, 2}});
    record.RemoveUnconfirmed(Txid(700), MempoolRemovalReason::CONFIRMED, BlockId(2));
    record.PublishMempool();
    actions.exportDialog()->exportButton()->click();
    QVERIFY(WaitFor([&] { return !actions.exportDialog() && !answerer.texts.isEmpty(); }));
    const QStringList lines{FileLines(path)};
    QCOMPARE(lines.size(), 4);
    QVERIFY2(lines[1].contains(",\"kept\","), qPrintable(lines[1]));
    QVERIFY2(lines[2].startsWith("\"2\",\"2023-11-14T22:13:22Z\",\"" + fext::TxidText(Txid(700)) + "\",\"0\","), qPrintable(lines[2]));
    QVERIFY(lines[2].contains(",\"confirmed meanwhile\","));
    QVERIFY(!lines.join('\n').contains("another"));
    QVERIFY2(answerer.texts.front().contains("1 more had left the chain or the mempool"), qPrintable(answerer.texts.front()));
}

//! How an export ended, as its box says: each count with its own singular, and a change of the index while it read.
void FextViewTests::exportResultTexts()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h <= 2; ++h) AddMessageWithTransaction(record, h, strprintf("message %d", h), uint32_t(h + 1));
    record.Show({{0, 2}});
    f.page->attachRecord(f.record);
    f.messages();
    QTemporaryDir directory;
    const QString path{directory.filePath("texts.csv")};
    const QString file{QDir::toNativeSeparators(path)};
    FextMessageActions& actions{*f.page->messageActions()};
    actions.setExportFileForTest(path);
    MessageBoxAnswerer answerer{QString{}};
    FextTableView& view{*f.page->tableView()};
    // Exports the selected rows [first, last] and gives the box's text.
    const auto export_rows = [&](int first, int last) {
        view.selectionModel()->select(QItemSelection(f.model().index(first, 0), f.model().index(last, Column::COLUMN_COUNT - 1)),
                                      QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        answerer.texts.clear();
        actions.exportMessages(&view);
        if (!actions.exportDialog()) return QString{"(no dialog)"};
        for (QRadioButton* const button : actions.exportDialog()->findChildren<QRadioButton*>()) {
            if (button->text().startsWith("Selected")) button->setChecked(true);
        }
        actions.exportDialog()->exportButton()->click();
        if (!WaitFor([&] { return !actions.exportDialog() && !answerer.texts.isEmpty(); })) return QString{"(no box)"};
        return answerer.texts.front();
    };
    QCOMPARE(export_rows(0, 0), "Exported 1 message to " + file + ".");
    QCOMPARE(export_rows(0, 1), "Exported 2 messages to " + file + ".");
    // Blocks 1 and 2 replaced, the list not told yet: their messages had left.
    record.RaiseRemovals();
    record.EraseRows({1, 2});
    AddMessageWithTransaction(record, 1, "other 1", 11);
    AddMessageWithTransaction(record, 2, "other 2", 12);
    record.Show({{0, 2}});
    QCOMPARE(export_rows(0, 2), "Exported 1 message to " + file + ". 2 more had left the chain or the mempool and are not in the file.");
    QCOMPARE(export_rows(0, 1), "Exported 1 message to " + file + ". 1 more had left the chain or the mempool and is not in the file.");
    // The index removes rows while the export reads.
    std::atomic<bool> armed{true};
    record.BeforeRead([&](const opreturn::VisibilityRef&) {
        if (armed.exchange(false)) record.RaiseRemovals();
    });
    QCOMPARE(export_rows(0, 0), QString{"The messages changed while they were exported (blocks left the chain, or old blocks were removed). Nothing was saved. Export again."});
    QVERIFY(!armed);
}

//! The user stops an export with Stop, with Escape or by closing its window: it saves nothing and leaves no file, and
//! the page says so once it has stopped. Escape and closing hide the window at once. Stop is not the default button:
//! Enter does not stop an export.
void FextViewTests::exportStoppedByTheUser()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageWithTransaction(record, 0, "message 0", 1);
    AddMessageWithTransaction(record, 1, "message 1", 2);
    record.Show({{0, 1}});
    f.page->attachRecord(f.record);
    f.messages();
    QTemporaryDir directory;
    FextMessageActions& actions{*f.page->messageActions()};
    actions.setExportFileForTest(directory.filePath("stopped.csv"));
    MessageBoxAnswerer answerer{QString{}};
    // The export's third read is its first of the messages' bytes, after it opened its file: it waits there.
    std::atomic<int> reads{0};
    std::atomic<bool> release{false};
    // Released whatever happens, so that a failed check leaves no thread waiting.
    struct Releaser {
        std::atomic<bool>& flag;
        ~Releaser() { flag = true; }
    } releaser{release};
    record.BeforeRead([&](const opreturn::VisibilityRef&) {
        if (++reads != 3) return;
        while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    });
    enum class How { STOP, ESCAPE, CLOSE };
    for (const How how : {How::STOP, How::ESCAPE, How::CLOSE}) {
        reads = 0;
        release = false;
        answerer.texts.clear();
        actions.exportMessages(f.page->tableView());
        FextExportDialog* const dialog{actions.exportDialog()};
        QVERIFY(dialog);
        dialog->exportButton()->click();
        QVERIFY(WaitFor([&] { return reads.load() >= 3; }));
        QVERIFY(dialog->running());
        QVERIFY(!dialog->stopButton()->autoDefault() && !dialog->stopButton()->isDefault());
        dialog->stopButton()->setFocus();
        QTest::keyClick(dialog, Qt::Key_Return);
        QVERIFY(dialog->stopButton()->isEnabled());
        switch (how) {
        case How::STOP:
            dialog->stopButton()->click();
            QVERIFY(actions.exportDialog());
            break;
        case How::ESCAPE:
            QTest::keyClick(dialog, Qt::Key_Escape);
            QVERIFY(!actions.exportDialog());
            break;
        case How::CLOSE:
            dialog->close();
            QVERIFY(!actions.exportDialog());
            break;
        }
        QVERIFY(answerer.texts.isEmpty());
        release = true;
        QVERIFY(WaitFor([&] { return !actions.exportDialog() && !answerer.texts.isEmpty(); }));
        QCOMPARE(answerer.texts.front(), QString{"Export stopped. Nothing was saved."});
        QVERIFY(OnlyFiles(directory.path(), {}));
    }
    record.BeforeRead(nullptr);
}

//! All that the list holds is its messages, without its gap rows; of a list of more messages than an export takes,
//! the newest ones, in the list's order.
void FextViewTests::exportOffersTheNewest()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageWithTransaction(record, 0, "first", 1);
    AddMessageWithTransaction(record, 5, "after a gap", 6);
    record.Show({{0, 0}, {5, 5}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "unconfirmed"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    f.messages();
    QCOMPARE(f.kinds(), QString{"MGMU"});
    size_t total{0};
    const std::vector<FextItemKey> first_two{f.model().messageItems(0, 3, 2, total)};
    QCOMPARE(int(total), 3);
    QCOMPARE(int(first_two.size()), 2);
    QCOMPARE(first_two[0].key.height, 0);
    QCOMPARE(first_two[1].key.height, 5);
    total = 0;
    const std::vector<FextItemKey> newest_two{f.model().messageItems(0, 3, 2, total, true)};
    QCOMPARE(int(total), 3);
    QCOMPARE(int(newest_two.size()), 2);
    QCOMPARE(newest_two[0].key.height, 5);
    QCOMPARE(newest_two[0].txid, Txid(6));
    QCOMPARE(int(newest_two[1].kind), int(FextMessageModel::RowKind::UNCONFIRMED));
    QCOMPARE(newest_two[1].txid, Txid(500));
    // Exported: the three messages, no gap.
    QTemporaryDir directory;
    const QString path{directory.filePath("gap.csv")};
    FextMessageActions& actions{*f.page->messageActions()};
    actions.setExportFileForTest(path);
    MessageBoxAnswerer answerer{QString{}};
    actions.exportMessages(nullptr);
    QVERIFY(actions.exportDialog());
    actions.exportDialog()->exportButton()->click();
    QVERIFY(WaitFor([&] { return !actions.exportDialog() && !answerer.texts.isEmpty(); }));
    QCOMPARE(answerer.texts.front(), "Exported 3 messages to " + QDir::toNativeSeparators(path) + ".");
    QCOMPARE(FileLines(path).size(), 5);
}

//! The Text column holds a message's text on one line, its line breaks shown as U+21B5, and at most 65,536 characters;
//! the Hex column all of its bytes.
void FextViewTests::exportTextOnOneLine()
{
    const auto record = std::make_shared<FakeRecord>();
    AddMessageWithTransaction(*record, 0, "first line\nsecond line", 1);
    const std::string longer(fext::EXPORT_TEXT_CODE_POINTS + 100, 'x');
    AddMessageWithTransaction(*record, 1, longer, 2);
    record->Show({{0, 1}});
    QTemporaryDir directory;
    const QString path{directory.filePath("lines.csv")};
    const std::atomic<bool> no_stop{false};
    const FextExportResult result{fext::WriteExport(*record, ExportRequest(path, {ConfirmedItem(0), ConfirmedItem(1)}), no_stop, [] { return true; }, [](const FextExportProgress&) {})};
    QCOMPARE(int(result.outcome), int(FextExportResult::Outcome::SAVED));
    const QStringList lines{FileLines(path)};
    QCOMPARE(lines.size(), 4);
    QCOMPARE(Cells(lines[1], ',').at(7), QString{"first line"} + QChar(0x21B5) + QString{"second line"});
    QCOMPARE(Cells(lines[2], ',').at(7), QString(int(fext::EXPORT_TEXT_CODE_POINTS), 'x'));
    QCOMPARE(Cells(lines[2], ',').at(8), QString::fromStdString(HexStr(MakeUCharSpan(longer))));
}

//! The state icons and the failed banner's icon are drawn in the palette's text colour, so that they show on a dark
//! palette too.
void FextViewTests::iconsFollowThePalette()
{
    PageFixture f(false);
    QPalette dark{f.page->palette()};
    dark.setColor(QPalette::Base, QColor(30, 30, 30));
    dark.setColor(QPalette::AlternateBase, QColor(45, 45, 45));
    dark.setColor(QPalette::Window, QColor(40, 40, 40));
    dark.setColor(QPalette::Text, QColor(230, 230, 230));
    dark.setColor(QPalette::WindowText, QColor(230, 230, 230));
    f.page->setPalette(dark);
    AddMessages(*f.record, 0, 1);
    f.record->Show({{0, 1}});
    f.page->attachRecord(f.record);
    f.messages();
    const QIcon icon{f.model().index(0, Column::STATE_COLUMN).data(Qt::DecorationRole).value<QIcon>()};
    const QImage image{icon.pixmap(16, 16).toImage().convertToFormat(QImage::Format_ARGB32)};
    int ink{0};
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            const QRgb pixel{image.pixel(x, y)};
            if (qAlpha(pixel) < 128) continue;
            ++ink;
            QVERIFY2(std::abs(qRed(pixel) - 230) <= 2 && std::abs(qGreen(pixel) - 230) <= 2 && std::abs(qBlue(pixel) - 230) <= 2,
                     qPrintable(QColor(pixel).name()));
        }
    }
    QVERIFY(ink > 0);
}

/**
 * The cell cache holds at most CACHE_ROWS rows and lets the rows used least recently go first. Every row of a history
 * of four pages more than the cache comes onto the screen, a page of the list at a time from the newest end up (the
 * cells of the page above the screen are read with it): each screen shows its cells, and at the end the cache holds
 * exactly its bound, every row of the pages read last among them, and none of the two pages read first.
 */
void FextViewTests::cacheDropsTheRowsUsedLeastRecently()
{
    const int page{int(fext::ROWS_PER_JOB)};
    const int cache_pages{int(FextMessageModel::CACHE_ROWS) / page};
    const int rows{(cache_pages + 4) * page};
    PageFixture f(false);
    AddMessages(*f.record, 0, rows - 1);
    f.record->Show({{0, rows - 1}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextTableView& view{*f.page->tableView()};
    for (int height = rows - page; height >= 0; height -= page) {
        // The window holds the newest heights (it grows at its top while the screen nears it), one row each.
        const int row{height - (rows - f.model().rowCount())};
        QVERIFY(row >= 0);
        view.scrollTo(f.model().index(row, 0), QAbstractItemView::PositionAtTop);
        QVERIFY(f.settle());
        QVERIFY2(ScreenRead(view), qPrintable(QString::number(height)));
    }
    QCOMPARE(f.model().rowCount(), rows);
    const QStringList held{f.heldMessages()};
    const QString placeholder{QChar(0x2026)};
    QCOMPARE(int(held.size() - held.count(placeholder)), int(FextMessageModel::CACHE_ROWS));
    // The rows used last: every page but the oldest of the cache's (its rows and the screen's rows of the page below
    // it were used at about the same time). The rows used first: the two newest pages.
    const int kept{(cache_pages - 1) * page};
    QCOMPARE(QStringList(held.mid(0, kept)), MessageTexts(0, kept - 1));
    QStringList gone;
    for (int row = rows - 2 * page; row < rows; ++row) gone << placeholder;
    QCOMPARE(QStringList(held.mid(rows - 2 * page)), gone);
}

/**
 * A removed range that spans the window (the index joins the rows trimmed below a new floor and a replaced tip block
 * into one range) leaves the window the block hashes of its newest heights: when the tip block is replaced once more,
 * the block below it is found standing and only the rows above it are read, not the whole window again.
 */
void FextViewTests::spanningRemovalLeavesStandingBlocks()
{
    const auto fake = std::make_shared<FakeRecord>();
    const auto hooked = std::make_shared<HookedRecord>(fake);
    AddMessages(*fake, 0, 1999);
    fake->Show({{0, 1999}});
    PageFixture f(false);
    f.page->attachRecord(hooked);
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), 2000);
    const auto replace_tip = [&](const std::string& text, uint32_t txid_n, opreturn::HeightRange removed) {
        fake->RaiseRemovals();
        fake->EraseRows({0, 9});
        fake->EraseRows({1999, 1999});
        AddMessage(*fake, 1999, 0, text, txid_n);
        fake->SetBlock(1999, BlockId(txid_n), 1700001999);
        fake->Show({{10, 1999}}, 10);
        fake->Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {1999, 1999}, removed));
    };
    replace_tip("the second tip", 5000, {0, 1999});
    QVERIFY(f.settle());
    QCOMPARE(f.heldMessages().last(), QString{"the second tip"});
    QCOMPARE(f.model().rowCount(), 1991);
    const uint64_t rows_read{hooked->RowsRead()};
    replace_tip("the third tip", 5001, {1999, 1999});
    QVERIFY(f.settle());
    QCOMPARE(f.heldMessages().last(), QString{"the third tip"});
    QCOMPARE(f.model().rowCount(), 1991);
    QVERIFY2(hooked->RowsRead() - rows_read < 10, qPrintable(QString::number(hooked->RowsRead() - rows_read)));
}

/**
 * At its end, after the GUI has gone, the program waits for the loader threads at most a second (main.cpp). While a
 * thread is held inside a read after its loader has gone (as the page lets it go, without waiting), WaitForThreads
 * gives up after its limit, neither at once nor much later; once the read returns, the thread ends and the wait sees
 * it, and only after the thread has let go of everything it held (its relay is gone by then, though letting it go
 * takes a while).
 */
void FextViewTests::waitForLoaderThreadsHasALimit()
{
    QVERIFY(WaitFor([] { return FextLoader::RunningThreads() == 0; }));
    const auto record = std::make_shared<FakeRecord>();
    AddMessages(*record, 0, 0);
    record->Show({{0, 0}});
    // Shared with the thread, which may still be inside the read when a failed check ends the case.
    const auto reading = std::make_shared<std::atomic<bool>>(false);
    const auto release = std::make_shared<std::atomic<bool>>(false);
    record->BeforeRead([reading, release](const opreturn::VisibilityRef&) {
        *reading = true;
        while (!*release) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    });
    // The read returns by itself two seconds from now, or when the case lets it: a wait that ignored its limit
    // would otherwise never end.
    struct Releaser {
        std::shared_ptr<std::atomic<bool>> release;
        std::thread thread;
        ~Releaser()
        {
            *release = true;
            thread.join();
        }
    } releaser{release, std::thread{[release] {
                   for (int ms = 0; ms < 2000 && !*release; ++ms) std::this_thread::sleep_for(std::chrono::milliseconds{1});
                   *release = true;
               }}};
    const auto relay_gone = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<FextRelay> relay{new FextRelay(nullptr), [relay_gone](FextRelay* gone) {
                                         std::this_thread::sleep_for(std::chrono::milliseconds{200});
                                         delete gone;
                                         *relay_gone = true;
                                     }};
    auto loader = std::make_unique<FextLoader>(record, std::move(relay));
    FextJob job;
    job.kind = FextJob::Kind::ROWS;
    job.ticket = 1;
    job.keys = {{0, 0}};
    loader->submit(job);
    QVERIFY(WaitFor([&] { return reading->load(); }));
    loader.reset();
    QCOMPARE(int(FextLoader::RunningThreads()), 1);
    QElapsedTimer timer;
    timer.start();
    QVERIFY(!FextLoader::WaitForThreads(std::chrono::milliseconds{50}));
    const qint64 waited{timer.elapsed()};
    QVERIFY2(waited >= 50 && waited < 1000, qPrintable(QString::number(waited)));
    *release = true;
    QVERIFY(FextLoader::WaitForThreads(std::chrono::seconds{1}));
    QVERIFY(relay_gone->load());
    QCOMPARE(int(FextLoader::RunningThreads()), 0);
}

namespace {
//! The slots of a page that ran while the guard hook counted them.
std::atomic<int> g_page_slots{0};
void CountPageSlots(fext::GuardPlace place)
{
    if (place == fext::GuardPlace::PAGE) ++g_page_slots;
}
} // namespace

/**
 * No slot of a page runs once its destructor's body has ended, though its widgets signal after that: QWidget's
 * destructor hides a page shown as a window before it deletes the page's widgets, the table lays out its header
 * again as it hides, and a column just shown is resized (sectionResized). The page cuts its widgets' connections to it
 * first; on both platforms the header signals while the page goes, and no slot of the page runs.
 */
void FextViewTests::pageGoesWithoutItsSlots()
{
    PageFixture f(false);
    AddMessages(*f.record, 0, 4);
    f.record->Show({{0, 4}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    // The destructor's own work first, so that whatever runs while the page goes is what its widgets start.
    f.page->shutdown();
    QHeaderView& header{*f.page->tableView()->horizontalHeader()};
    QVERIFY(header.isSectionHidden(Column::BURNED_COLUMN));
    header.setSectionHidden(Column::BURNED_COLUMN, false);
    QSignalSpy resized{&header, &QHeaderView::sectionResized};
    f.mirror.reset();
    g_page_slots = 0;
    fext::GuardTestHookRef() = CountPageSlots;
    f.page.reset();
    fext::GuardTestHookRef() = nullptr;
    QVERIFY(resized.count() > 0);
    QCOMPARE(g_page_slots.load(), 0);
}

namespace {
//! Holds the loader's thread where a hook of HookedRecord runs wait(), until the case lets it go on, or ends.
struct LoaderHold {
    std::shared_ptr<std::atomic<bool>> held{std::make_shared<std::atomic<bool>>(false)};
    std::shared_ptr<std::atomic<bool>> release{std::make_shared<std::atomic<bool>>(false)};
    ~LoaderHold() { *release = true; }
    //! The hook: says that the thread is held, and waits for the release.
    std::function<void()> wait() const
    {
        return [held = held, release = release] {
            *held = true;
            while (!*release) std::this_thread::sleep_for(std::chrono::milliseconds{1});
        };
    }
};

//! Replaces the blocks of these heights by others, with one row each under the same key and another text ("other
//! 12") and txid, as a reorganisation does; the snapshot shows heights 0 to `tip`. No notification.
void ReplaceBlocks(FakeRecord& record, opreturn::HeightRange heights, int32_t tip)
{
    record.RaiseRemovals();
    record.EraseRows(heights);
    for (int32_t h = heights.lo; h <= heights.hi; ++h) {
        AddMessage(record, h, 0, strprintf("other %d", h), uint32_t(h + 1000));
        record.SetBlock(h, BlockId(uint32_t(h + 1000)), 1700000000 + uint32_t(h));
    }
    record.Show({{0, tip}});
}

int OtherTexts(const QStringList& texts)
{
    return int(std::count_if(texts.begin(), texts.end(), [](const QString& text) { return text.startsWith("other"); }));
}
} // namespace

/**
 * Cells read after rows were removed that the window has not dropped yet are not merged: the blocks from height 100
 * on are replaced by others with other rows under the same keys, without a notification, just before a page of cells
 * at the top is read. The model holds no cell of the new blocks until the refresh it asks for has brought the window
 * up to the removal (the refresh is held to look); then the cells are read again and every row shows its message.
 */
void FextViewTests::cellsReadAfterARemovalWaitForTheRefresh()
{
    const auto fake = std::make_shared<FakeRecord>();
    const auto hooked = std::make_shared<HookedRecord>(fake);
    AddMessages(*fake, 0, 599);
    fake->Show({{0, 599}});
    PageFixture f(false);
    f.page->attachRecord(hooked);
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), 600);
    hooked->BeforeReadRow([fake] { ReplaceBlocks(*fake, {100, 599}, 599); });
    // The cells' job checks the counter twice (a try spoiled by the removal, and one more); the third check is the
    // refresh's, which waits there until the case lets it go on (or goes away).
    LoaderHold hold;
    hooked->AfterRemovals(3, hold.wait());
    f.page->tableView()->scrollToTop();
    QVERIFY(WaitFor([&] { return hold.held->load(); }));
    QCOMPARE(OtherTexts(f.heldMessages()), 0);
    *hold.release = true;
    QVERIFY(f.settle());
    fake->Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {100, 599}, {100, 599}));
    QStringList expected{MessageTexts(0, 99)};
    for (int32_t h = 100; h <= 599; ++h) expected << QString("other %1").arg(h);
    QCOMPARE(f.messages(), expected);
}

/**
 * A growth read after rows were removed that the window has not dropped yet is not merged either: the blocks below a
 * window that does not reach the oldest end are replaced by others with other rows, without a notification, just
 * before the window grows towards them. The window neither grows nor holds a key of the new blocks until the refresh
 * it asks for has brought it up to the removal (the refresh is held to look); then it grows and shows them.
 */
void FextViewTests::growthReadAfterARemovalWaitsForTheRefresh()
{
    const auto fake = std::make_shared<FakeRecord>();
    const auto hooked = std::make_shared<HookedRecord>(fake);
    // More rows than the first window reads (GROW_KEYS), one per height.
    const int32_t tip{int32_t(fext::GROW_KEYS) + 151};
    AddMessages(*fake, 0, tip);
    fake->Show({{0, tip}});
    PageFixture f(false);
    f.page->attachRecord(hooked);
    QVERIFY(f.settle());
    const int window{f.model().rowCount()};
    QCOMPARE(window, int(fext::GROW_KEYS));
    const int32_t below{tip + 1 - window};
    // The next read of keys is the growth's, when the screen reaches the top of the window (the screen's cells are
    // read row by row); the next look at the unconfirmed list is the refresh's, which waits there. One loader thread
    // runs one job at a time, so the growth's result has come before the refresh starts.
    hooked->BeforeReadRows([fake, below, tip] { ReplaceBlocks(*fake, {0, below - 1}, tip); });
    LoaderHold hold;
    hooked->BeforeMempoolLook(hold.wait());
    f.page->tableView()->scrollToTop();
    QVERIFY(WaitFor([&] { return hold.held->load(); }));
    QCOMPARE(f.model().rowCount(), window);
    QCOMPARE(OtherTexts(f.heldMessages()), 0);
    *hold.release = true;
    QVERIFY(f.settle());
    QStringList expected;
    for (int32_t h = 0; h < below; ++h) expected << QString("other %1").arg(h);
    expected << MessageTexts(below, tip);
    QCOMPARE(f.messages(), expected);
    fake->Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {0, below - 1}, {0, below - 1}));
    QCOMPARE(f.messages(), expected);
}

/**
 * A window that dropped its newest end at its cap, after a removal without a range: its refresh reads again the
 * heights above the newest block that stands (300 rows of 100 replaced blocks) and those of a gap row the index has
 * filled below it (10 rows). The cells it reads with them are those of its newest rows (the last 256 keys), and the
 * block hashes it hands back those of the newest heights, newest first.
 */
void FextViewTests::refreshOfAWindowWithoutItsNewestEnd()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t h = 0; h < 3000; ++h) {
        if (h >= 100 && h <= 109) continue;
        AddMessage(record, h, 0, strprintf("message %d", h), uint32_t(h + 1));
    }
    const auto three_rows = [&](const char* text, uint32_t txid_base) {
        for (int32_t h = 2400; h <= 2499; ++h) {
            for (uint32_t n = 0; n < 3; ++n) AddMessage(record, h, n, strprintf("%s %d.%d", text, h, n), txid_base + uint32_t(h) * 3 + n);
            record.SetBlock(h, BlockId(txid_base + uint32_t(h)), 1700000000 + uint32_t(h));
        }
    };
    three_rows("message", 10000);
    record.Show({{0, 99}, {110, 2999}});
    // 3,191 entries in all: the window drops the newest 500 once it holds them all, and stays under its cap after.
    f.model().setWindowCapForTest(2700, 500);
    f.model().keepWindowResultForTest(true);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    // At the top the window grows to the oldest row and drops its newest end (and with it every block hash it kept).
    FextTableView& view{*f.page->tableView()};
    QVERIFY(WaitFor([&] {
        view.verticalScrollBar()->setValue(0);
        return !f.model().reachesNewestEnd() && f.model().settled() && f.model().kindAt(0) == FextMessageModel::RowKind::MESSAGE &&
               f.model().index(0, Column::MESSAGE_COLUMN).data().toString() == "message 0";
    }));
    QVERIFY(f.settle());
    QCOMPARE(f.model().rowCount(), 2691);
    // A removal without a range: the whole window is read again, and it keeps the hashes of its newest heights.
    record.RaiseRemovals();
    record.Show({{0, 99}, {110, 2999}});
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(f.settle());
    // The blocks 2,400 to 2,499 are replaced and the gap of 100 to 109 is filled, the index's notification of them
    // still on its way.
    record.RaiseRemovals();
    record.EraseRows({2400, 2499});
    three_rows("other", 20000);
    for (int32_t h = 100; h <= 109; ++h) AddMessage(record, h, 0, strprintf("message %d", h), uint32_t(h + 1));
    record.Show({{0, 2999}});
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(f.settle());
    const FextJobResultPtr result{f.model().lastWindowResultForTest()};
    QVERIFY(result && result->kind == FextJob::Kind::REFRESH && result->reread);
    QCOMPARE(result->reread_from, (opreturn::RowKey{2399, FextMessageModel::GAP_N}));
    QCOMPARE(int(result->keys.size()), 310);
    QVERIFY(std::is_sorted(result->keys.begin(), result->keys.end()));
    std::vector<opreturn::RowKey> cells;
    for (const auto& row : result->rows) cells.push_back(row.first);
    QVERIFY(cells == std::vector<opreturn::RowKey>(result->keys.end() - fext::NEWEST_ROWS_READ, result->keys.end()));
    // The heights of the rows found, newest first: the 100 replaced blocks, then the 10 of the gap.
    std::vector<int32_t> heights;
    for (const auto& block_hash : result->block_hashes) heights.push_back(block_hash.first);
    std::vector<int32_t> expected;
    for (int32_t h = 2499; h >= 2400; --h) expected.push_back(h);
    for (int32_t h = 109; h >= 100; --h) expected.push_back(h);
    QVERIFY(heights == expected);
    QCOMPARE(f.heldMessages().indexOf("other 2499.2") >= 0, true);
}

//! A height whose rows could not be read is read again by the retry timer, a second later, without a notification and
//! without Enter: once the read works again, its failed row gives way to its message.
void FextViewTests::failedRowReadAgainByTheTimer()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessages(record, 0, 9);
    record.Show({{0, 9}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), MessageTexts(0, 9));
    AddMessage(record, 10, 0, "message 10", 11);
    record.FailRow({10, 0});
    record.Show({{0, 10}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {10, 10}));
    QVERIFY(WaitFor([&] { return f.model().kindAt(10) == FextMessageModel::RowKind::FAILED; }));
    record.Repair({10, 0});
    QVERIFY(WaitFor([&] { return f.model().kindAt(10) == FextMessageModel::RowKind::MESSAGE; }, 2 * FextMessageModel::RETRY_MS + 500));
    QCOMPARE(f.messages(), MessageTexts(0, 10));
}

//! The model keeps no result once it has applied it (only a test that asks keeps the last one): a window result
//! handed to the page, as the loader hands one, is let go when the page has applied it.
void FextViewTests::appliedResultIsLetGo()
{
    PageFixture f(false);
    AddMessages(*f.record, 0, 9);
    f.record->Show({{0, 9}});
    f.model().keepWindowResultForTest(true);
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), MessageTexts(0, 9));
    const FextJobResultPtr kept{f.model().lastWindowResultForTest()};
    QVERIFY(kept);
    f.model().keepWindowResultForTest(false);
    QVERIFY(!f.model().lastWindowResultForTest());
    // The same result once more: it is applied (and changes nothing), then nothing holds it.
    auto again = std::make_shared<const FextJobResult>(*kept);
    const std::weak_ptr<const FextJobResult> weak{again};
    f.page->onLoaderResult(std::move(again));
    QVERIFY(weak.expired());
    QCOMPARE(f.messages(), MessageTexts(0, 9));
}

//! A job of an earlier window epoch is answered without a read: jobs queued before the model emptied its window
//! (setEpoch) read nothing when their turn comes, and a job of the new epoch queued after them is read.
void FextViewTests::jobsOfAnEarlierEpochReadNothing()
{
    QVERIFY(WaitFor([] { return FextLoader::RunningThreads() == 0; }));
    const auto fake = std::make_shared<FakeRecord>();
    const auto hooked = std::make_shared<HookedRecord>(fake);
    AddMessages(*fake, 0, 9);
    fake->Show({{0, 9}});
    // The first job waits inside its read, so that the others queue behind it.
    struct Hold {
        std::shared_ptr<std::atomic<bool>> held{std::make_shared<std::atomic<bool>>(false)};
        std::shared_ptr<std::atomic<bool>> release{std::make_shared<std::atomic<bool>>(false)};
        ~Hold() { *release = true; }
    } hold;
    hooked->BeforeReadRow([held = hold.held, release = hold.release] {
        *held = true;
        while (!*release) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    });
    hooked->Log(true);
    const auto rows_job = [](uint64_t ticket, uint64_t epoch, int32_t height) {
        FextJob job;
        job.kind = FextJob::Kind::ROWS;
        job.ticket = ticket;
        job.epoch = epoch;
        job.keys = {{height, 0}};
        return job;
    };
    auto loader = std::make_unique<FextLoader>(hooked, std::make_shared<FextRelay>(nullptr));
    loader->setEpoch(1);
    loader->submit(rows_job(1, 1, 0));
    QVERIFY(WaitFor([&] { return hold.held->load(); }));
    loader->submit(rows_job(2, 1, 1));
    loader->submit(rows_job(3, 1, 2));
    loader->setEpoch(2);
    loader->submit(rows_job(4, 2, 9));
    *hold.release = true;
    QVERIFY(WaitFor([&] {
        const std::vector<std::string> calls{hooked->Calls()};
        return std::find(calls.begin(), calls.end(), "9") != calls.end();
    }));
    QCOMPARE(hooked->Calls(), (std::vector<std::string>{"0", "9"}));
    loader.reset();
    QVERIFY(WaitFor([] { return FextLoader::RunningThreads() == 0; }));
}

//! A message whose script is longer than the head the index brings is marked as cut (CutRole) even when the text of
//! the head is short: the rest of the script is not read, and here it holds more of the message.
void FextViewTests::scriptLongerThanItsHeadMarkedCut()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    // OP_RETURN, a push of a short text, pushes of nothing (OP_0) up to past the head, and a push of more text.
    std::vector<unsigned char> script{Script("a short head")};
    script.insert(script.end(), opreturn::SCRIPT_HEAD_SIZE, 0x00);
    const std::vector<unsigned char> rest{Script("the rest of it")};
    script.insert(script.end(), rest.begin() + 1, rest.end());
    record.AddRow({0, 0}, script, Brief(1, 1700000000));
    AddMessage(record, 1, 0, "a whole message", 2);
    record.Show({{0, 1}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages(), (QStringList{"a short head", "a whole message"}));
    QVERIFY(f.model().index(0, Column::MESSAGE_COLUMN).data(FextMessageModel::CutRole).toBool());
    QVERIFY(!f.model().index(1, Column::MESSAGE_COLUMN).data(FextMessageModel::CutRole).toBool());
}
