// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/test/fextsearchtests.h>

#include <fext/query.h>
#include <key_io.h>
#include <qt/fext/fextloader.h>
#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fextpage.h>
#include <qt/fext/fextsearchbar.h>
#include <qt/fext/fextsettings.h>
#include <qt/fext/fextsettingsdialog.h>
#include <qt/fext/fexttableview.h>
#include <qt/fext/fexttexts.h>
#include <qt/test/fexttestutil.h>
#include <script/standard.h>
#include <test/util/opreturn.h>
#include <tinyformat.h>
#include <util/strencodings.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <time.h>

#include <QAccessible>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDate>
#include <QDateTime>
#include <QElapsedTimer>
#include <QLabel>
#include <QLineEdit>
#include <QScrollBar>
#include <QSettings>
#include <QTest>
#include <QThread>
#include <QTime>
#include <QTimer>
#include <QToolButton>

using namespace fexttest;
using Mode = FextSearchBar::Mode;
using opreturn::RowKey;
using opreturn::VisibilityRef;

namespace {

std::unique_ptr<QtMessageLog> g_qt_messages;

//! The messages of the search cases: each the only row of its block, with transaction height + 1.
void AddTexts(FakeRecord& record, const std::vector<std::string>& texts)
{
    for (size_t h = 0; h < texts.size(); ++h) AddMessage(record, int32_t(h), 0, texts[h], uint32_t(h + 1));
}

//! Types a search the way a user does: the mode, the text, and Enter (which runs it at once).
void Search(FextPage& page, Mode mode, const QString& text)
{
    FextSearchBar& bar{*page.searchBar()};
    bar.setMode(mode);
    bar.edit()->setText(text);
    QTest::keyClick(bar.edit(), Qt::Key_Return);
}

//! The message texts of the list, top to bottom, once the page has settled with nothing out.
QStringList Listed(PageFixture& f)
{
    return f.messages();
}

//! The time zone of the process for a part of a case, given back when it goes (the date of a jump is in local time).
class TimeZone
{
public:
    explicit TimeZone(const char* zone) : m_had{qEnvironmentVariableIsSet("TZ")}, m_old{qgetenv("TZ")}
    {
        qputenv("TZ", zone);
        Apply();
    }
    ~TimeZone()
    {
        if (m_had) {
            qputenv("TZ", m_old);
        } else {
            qunsetenv("TZ");
        }
        Apply();
    }

private:
    static void Apply()
    {
#ifdef WIN32
        _tzset();
#else
        tzset();
#endif
    }
    const bool m_had;
    const QByteArray m_old;
};

//! What a screen reader is told of a widget: the name its accessible interface gives.
QString AccessibleName(QWidget* widget)
{
    QAccessibleInterface* const accessible{QAccessible::queryAccessibleInterface(widget)};
    return accessible ? accessible->text(QAccessible::Name) : QString{};
}

//! The row selected (current) in the view shown, and its key.
int CurrentRow(FextPage& page)
{
    return page.shownView()->currentIndex().row();
}

//! Whether the row is on the screen of the view shown.
bool OnScreen(FextPage& page, int row)
{
    FextTableView& view{*page.shownView()};
    const QRect rect{view.visualRect(view.model()->index(row, FextMessageModel::MESSAGE_COLUMN))};
    return rect.isValid() && rect.intersects(view.viewport()->rect());
}

//! Fails the case when a read of the index is made on the GUI thread.
struct ReadThreads {
    std::atomic<int> on_gui{0};
    std::atomic<int> reads{0};
    void Watch(FakeRecord& record)
    {
        QThread* const gui{QCoreApplication::instance()->thread()};
        record.BeforeRead([this, gui](const VisibilityRef&) {
            ++reads;
            if (QThread::currentThread() == gui) ++on_gui;
        });
    }
};

//! The P2PKH script of a key made from `n`, and its address.
CScript PayerScript(uint32_t n)
{
    uint160 key;
    WriteLE32(key.begin(), n);
    return GetScriptForDestination(PKHash(key));
}

} // namespace

void FextSearchTests::init()
{
    QSettings().remove(QStringLiteral("fext"));
    QSettings().setValue(QStringLiteral("fext/introShown"), true);
    g_qt_messages = std::make_unique<QtMessageLog>();
}

void FextSearchTests::cleanup()
{
    const QStringList messages{g_qt_messages->messages()};
    g_qt_messages.reset();
    QSettings().remove(QStringLiteral("fext"));
    QVERIFY2(messages.isEmpty(), qPrintable(messages.join(QStringLiteral("\n"))));
}

//! A text search finds a word whatever letter case it is in and whatever invisible characters, direction controls,
//! tag characters or other white space a writer put into it (the fold of fext/text.h), in confirmed and unconfirmed
//! messages alike; a typed needle is folded the same way; a visible change (a space between the letters) is not the
//! word.
void FextSearchTests::textSearchIgnoresInvisibles()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddTexts(record, {
                         "nothing here",
                         "SCAM alert",
                         "sc\xE2\x80\x8B" "am",                                  // U+200B zero width space
                         "s\xC2\xAD" "c\xE2\x81\xA0" "a\xE2\x80\x8Dm",           // soft hyphen, word joiner, ZWJ
                         "sc\xE2\x80\xAE" "am",                                  // U+202E right-to-left override
                         "scam\xC2\xA0" "alert",                                 // no-break space
                         "sc\xF3\xA0\x81\xA3" "am",                              // tag character
                         "SC\xCD\x8F" "AM",                                      // combining grapheme joiner
                         "s cam",                                                // a visible space: not the word
                     });
    record.Show({{0, 8}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "unconfirmed sCaM"));
    record.PutUnconfirmed(Unconfirmed(501, "unconfirmed, harmless"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    QCOMPARE(Listed(f).size(), 11);

    Search(*f.page, Mode::TEXT, QStringLiteral("scam"));
    QVERIFY(f.page->searching());
    const QStringList found{Listed(f)};
    QCOMPARE(found.size(), 8);
    QCOMPARE(f.kinds(), QStringLiteral("MMMMMMMU"));
    QVERIFY(!found.contains(QStringLiteral("nothing here")) && !found.contains(QStringLiteral("s cam")));
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("Searched every message on this computer: 8 found."));
    Shot(*f.page, "search-text-found");

    // The needle is folded as the messages are: an invisible character typed into it changes nothing.
    Search(*f.page, Mode::TEXT, QString::fromUtf8("s\xE2\x80\x8B" "CAM"));
    QCOMPARE(Listed(f).size(), 8);
    // Words apart by any white space are found with a space between them.
    Search(*f.page, Mode::TEXT, QStringLiteral("scam alert"));
    QCOMPARE(Listed(f).size(), 2);
    // A needle of nothing but invisible characters searches for nothing: every message shows.
    Search(*f.page, Mode::TEXT, QString::fromUtf8("\xE2\x80\x8B\xE2\x80\x8D"));
    QVERIFY(!f.page->searching());
    QCOMPARE(Listed(f).size(), 11);
}

//! Ending a search (Esc) shows every message again, read around the message that was selected among those found,
//! which stays selected and on the screen.
void FextSearchTests::searchEndsAroundTheSelectedRow()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 2999);
    AddMessage(record, 3000, 0, "the one to find", 3001);
    AddMessageRun(record, 3001, 5999);
    record.Show({{0, 5999}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    Search(*f.page, Mode::TEXT, QStringLiteral("one to find"));
    QCOMPARE(Listed(f), QStringList{QStringLiteral("the one to find")});
    FextTableView& view{*f.page->shownView()};
    view.setFocus();
    view.selectionModel()->setCurrentIndex(f.model().index(0, FextMessageModel::MESSAGE_COLUMN), QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);

    QTest::keyClick(f.page->searchBar()->edit(), Qt::Key_Escape);
    QVERIFY(f.page->searchBar()->text().isEmpty());
    QVERIFY(!f.page->searching());
    QVERIFY(f.settle());
    const int row{CurrentRow(*f.page)};
    QVERIFY(row > 0);
    QCOMPARE(f.model().anchorAt(row).key, (RowKey{3000, 0}));
    QVERIFY(OnScreen(*f.page, row));
    // The messages on either side of it are listed again.
    QCOMPARE(f.model().anchorAt(row - 1).key, (RowKey{2999, 0}));
    QCOMPARE(f.model().anchorAt(row + 1).key, (RowKey{3001, 0}));
}

//! Every read a search, a payer search and the jumps make is made on the loader thread, never on the GUI thread.
void FextSearchTests::searchReadsOnlyOnTheLoader()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 499);
    for (int32_t h = 0; h <= 499; ++h) record.SetBlock(h, FakeRecord::BlockHash(h), uint32_t(1700000000 + 60 * h));
    record.Show({{0, 499}});
    ReadThreads threads;
    threads.Watch(record);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    Search(*f.page, Mode::TEXT, QStringLiteral("message 4"));
    QVERIFY(f.settle());
    CTxDestination payer;
    QVERIFY(ExtractDestination(PayerScript(1), payer));
    Search(*f.page, Mode::PAID_BY, QString::fromStdString(EncodeDestination(payer)));
    QVERIFY(f.settle());
    Search(*f.page, Mode::TRANSACTION, QString::fromStdString(Txid(17).GetHex()));
    QVERIFY(f.settle());
    Search(*f.page, Mode::BLOCK_OR_DATE, QStringLiteral("250"));
    QVERIFY(f.settle());
    Search(*f.page, Mode::BLOCK_OR_DATE, QDateTime::fromSecsSinceEpoch(1700000000 + 60 * 300).date().toString(Qt::ISODate));
    QVERIFY(f.settle());
    QVERIFY(threads.reads > 0);
    QCOMPARE(threads.on_gui.load(), 0);
}

//! A job of an older epoch that runs when the model starts a new one (a new search) stops at its next read: its
//! slice says it was cancelled instead of reading on to its end.
void FextSearchTests::newEpochStopsTheRunningJob()
{
    const auto record{std::make_shared<FakeRecord>()};
    AddMessageRun(*record, 0, 999);
    record->Show({{0, 999}});
    // The first read of rows waits until the test lets it go.
    std::mutex mutex;
    std::condition_variable changed;
    bool entered{false};
    bool released{false};
    record->BeforeRead([&](const VisibilityRef&) {
        std::unique_lock<std::mutex> lock{mutex};
        if (entered) return;
        entered = true;
        changed.notify_all();
        changed.wait(lock, [&] { return released; });
    });
    FextResultCatcher catcher;
    const auto relay{std::make_shared<FextRelay>(&catcher)};
    fext::RegisterLoaderMetaTypes();
    auto loader{std::make_unique<FextLoader>(record, relay)};
    loader->setEpoch(1);
    FextJob job;
    job.kind = FextJob::Kind::OLDER;
    job.epoch = 1;
    job.ticket = 1;
    job.older_pos = opreturn::ROW_KEY_AFTER_ALL;
    job.filter.text = std::make_shared<const fext::TextNeedle>(std::string{"not in any message"});
    loader->submit(job);
    {
        std::unique_lock<std::mutex> lock{mutex};
        QVERIFY(changed.wait_for(lock, std::chrono::seconds{10}, [&] { return entered; }));
    }
    // A new search begins while the job is inside its first read.
    loader->setEpoch(2);
    {
        std::lock_guard<std::mutex> lock{mutex};
        released = true;
    }
    changed.notify_all();
    QVERIFY(WaitFor([&] { return catcher.results.size() == 1; }));
    const FextJobResult& result{*catcher.results[0]};
    QCOMPARE(result.epoch, uint64_t{1});
    // Cancelled in the search of the first row it read: no row decided, nothing found (without the cancel, the slice
    // would have gone on through the batch and beyond).
    QVERIFY(result.failed);
    QVERIFY(result.keys.empty());
    QVERIFY(result.next == opreturn::ROW_KEY_AFTER_ALL);
    relay->clear();
    loader->stop();
}

//! A search typed while another runs replaces it: the list shows what the new one finds, and nothing of the old.
void FextSearchTests::typingAgainReplacesTheSearch()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 4999);
    record.Show({{0, 4999}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    // The first search runs (it matches every message), and the second is typed before it ends.
    Search(*f.page, Mode::TEXT, QStringLiteral("message"));
    Search(*f.page, Mode::TEXT, QStringLiteral("message 4321"));
    QCOMPARE(Listed(f), QStringList{QStringLiteral("message 4321")});
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("Searched every message on this computer: 1 found."));
}

//! Stop stops a search after the slice it is in: nothing more is read, the list keeps what was found, and the line
//! says where the search stopped. The history is one of a million messages, made up as they are read.
void FextSearchTests::stopEndsTheSearch()
{
    const auto record{std::make_shared<SyntheticRecord>(1000000)};
    FextPage page;
    page.resize(1000, 680);
    page.show();
    page.attachRecord(record);
    QVERIFY(WaitFor([&] { return page.messageModel()->rowCount() > 0 && page.messageModel()->settled(); }));
    // A text no message holds: the search would read the whole history, slice by slice. Stop while it grows the list
    // at its top (its first slice, from the newest end, has come back).
    Search(page, Mode::TEXT, QStringLiteral("no message holds this"));
    FextStatusLine& line{*page.statusLine()};
    QVERIFY(WaitFor([&] {
        const FextMessageModel::Progress progress{page.messageModel()->progress()};
        return progress.oldest_height >= 0 && progress.oldest_height < 999999 && line.stopButton()->isVisible();
    }));
    QTest::mouseClick(line.stopButton(), Qt::LeftButton);
    QVERIFY(WaitFor([&] { return page.messageModel()->settled(); }));
    const FextMessageModel::Progress progress{page.messageModel()->progress()};
    QVERIFY(progress.stopped);
    QVERIFY(!progress.oldest_end);
    QVERIFY(progress.oldest_height > 0);
    QVERIFY(!line.stopButton()->isVisible());
    QCOMPARE(line.text(), QStringLiteral("Stopped at %1 (block %2): 0 found.")
                              .arg(fext::DateText(1700000000 + int64_t(progress.oldest_height)), fext::NumberText(progress.oldest_height)));
    // Nothing more is read.
    const uint64_t reads{record->reads.load()};
    QTest::qWait(200);
    QCOMPARE(record->reads.load(), reads);
    Shot(page, "search-stopped");
}

/**
 * Stop stays, with the keyboard focus on it, while the search goes on through notifications of the unconfirmed list:
 * each brings a refresh between two slices of the search. Every read waits until the case lets it go, one at a time,
 * and a notification comes before each: so every slice is out when one comes.
 */
void FextSearchTests::stopStaysWhileTheSearchRuns()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 19999);
    record.Show({{0, 19999}});
    record.SetMempool(true);
    record.PublishMempool();
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    f.page->activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(f.page.get()));
    FextStatusLine& line{*f.page->statusLine()};
    FextMessageModel& model{f.model()};
    std::mutex mutex;
    std::condition_variable changed;
    int allowed{0};
    bool waiting{false};
    record.BeforeRead([&](const VisibilityRef&) {
        std::unique_lock<std::mutex> lock{mutex};
        waiting = true;
        changed.notify_all();
        changed.wait(lock, [&] { return allowed > 0; });
        --allowed;
        waiting = false;
    });
    const auto let_one_read = [&] {
        {
            std::lock_guard<std::mutex> lock{mutex};
            ++allowed;
        }
        changed.notify_all();
        return WaitFor([&] {
            std::lock_guard<std::mutex> lock{mutex};
            return (waiting && allowed == 0) || model.settled();
        });
    };
    int events{0};
    int hidden{0};
    int focus_lost{0};
    bool focused{false};
    QObject::connect(&model, &FextMessageModel::progressChanged, &line, [&] {
        const FextMessageModel::Progress progress{model.progress()};
        if (!focused || progress.oldest_end || progress.stopped) return;
        ++events;
        if (!line.stopButton()->isVisible()) ++hidden;
        if (QApplication::focusWidget() != line.stopButton()) ++focus_lost;
    });
    Search(*f.page, Mode::TEXT, QStringLiteral("no message holds this"));
    for (int read = 0; read < 400 && !model.progress().oldest_end; ++read) {
        if (!focused && line.stopButton()->isVisible()) {
            line.stopButton()->setFocus(Qt::TabFocusReason);
            focused = QApplication::focusWidget() == line.stopButton();
        }
        record.PutUnconfirmed(Unconfirmed(uint32_t(900 + read), "an unconfirmed message"));
        record.PublishMempool();
        QCoreApplication::processEvents();
        QVERIFY(let_one_read());
    }
    {
        std::lock_guard<std::mutex> lock{mutex};
        allowed = std::numeric_limits<int>::max();
    }
    changed.notify_all();
    QVERIFY(WaitFor([&] { return model.progress().oldest_end && model.settled(); }));
    record.BeforeRead(nullptr);
    QVERIFY(focused);
    QVERIFY(events >= 3);
    QCOMPARE(hidden, 0);
    QCOMPARE(focus_lost, 0);
}

/**
 * Under a search that shows no row near the tip, the tip's block replaced (with and without its range named) is read
 * again alone: the list remembers the blocks of the newest heights with rows whatever the search shows, so the
 * refresh finds the block below the tip standing instead of reading the search's whole range again (a whole pass
 * here is about 80 reads of 256 rows). The same with matches far below the tip; and the list stays right.
 */
void FextSearchTests::refreshUnderASearchReadsLittle()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    const int32_t heights{20000};
    AddMessageRun(record, 0, heights - 1);
    record.Show({{0, heights - 1}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextMessageModel& model{f.model()};
    std::atomic<uint64_t> reads{0};
    record.BeforeRead([&](const VisibilityRef&) { ++reads; });
    uint32_t serial{0};
    const auto replace_tip = [&](bool named) {
        const uint64_t before{reads.load()};
        record.RaiseRemovals();
        record.EraseRows({heights - 1, heights - 1});
        AddMessage(record, heights - 1, 0, "the tip block replaced", 900000 + serial);
        record.SetBlock(heights - 1, FakeRecord::BlockHash(int32_t(500000 + serial)), 1700000000);
        record.Show({{0, heights - 1}});
        ++serial;
        if (named) {
            record.Notify(Change(opreturn::RecordChange::ROWS_REMOVED | opreturn::RecordChange::ROWS_ADDED | opreturn::RecordChange::STATUS,
                                 {heights - 1, heights - 1}, {heights - 1, heights - 1}));
        } else {
            record.Notify(Change(opreturn::RecordChange::STATUS));
        }
        return f.settle() ? reads.load() - before : std::numeric_limits<uint64_t>::max();
    };
    Search(*f.page, Mode::TEXT, QStringLiteral("no message holds this"));
    QVERIFY(WaitFor([&] { return model.progress().oldest_end && model.settled(); }));
    for (const bool named : {false, true}) {
        const uint64_t count{replace_tip(named)};
        QVERIFY2(count < 20, qPrintable(QStringLiteral("%1 reads").arg(count)));
        QCOMPARE(Listed(f).size(), 0);
    }
    Search(*f.page, Mode::TEXT, QStringLiteral("message 777"));
    QVERIFY(WaitFor([&] { return model.progress().oldest_end && model.settled(); }));
    QCOMPARE(Listed(f).size(), 11);
    for (const bool named : {false, true}) {
        const uint64_t count{replace_tip(named)};
        QVERIFY2(count < 20, qPrintable(QStringLiteral("%1 reads").arg(count)));
        QCOMPARE(Listed(f).size(), 11);
    }
    record.BeforeRead(nullptr);
}

//! A problem's red stands out from the line's background on light themes and on dark ones: a contrast of at least
//! 4.5:1, as text should have (measured as WCAG 2 measures it).
void FextSearchTests::problemColourStandsOut()
{
    PageFixture f(false);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    const auto luminance = [](const QColor& colour) {
        const auto linear = [](double c) { return c <= 0.03928 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); };
        return 0.2126 * linear(colour.redF()) + 0.7152 * linear(colour.greenF()) + 0.0722 * linear(colour.blueF());
    };
    for (const QColor& window : {QColor(0xff, 0xff, 0xff), QColor(0xef, 0xef, 0xef), QColor(0xe0, 0xe0, 0xe0), QColor(0x45, 0x45, 0x45),
                                 QColor(0x35, 0x35, 0x35), QColor(0x1e, 0x1e, 0x1e)}) {
        QPalette palette{f.page->palette()};
        palette.setColor(QPalette::Window, window);
        f.page->setPalette(palette);
        Search(*f.page, Mode::TRANSACTION, QStringLiteral("12ab"));
        QVERIFY(f.page->statusLine()->showsProblem());
        const QColor text{f.page->statusLine()->findChild<QLabel*>()->palette().color(QPalette::WindowText)};
        const double lt{luminance(text)};
        const double lw{luminance(window)};
        const double contrast{(std::max(lt, lw) + 0.05) / (std::min(lt, lw) + 0.05)};
        QVERIFY2(contrast >= 4.5, qPrintable(QStringLiteral("%1 on %2: %3").arg(text.name(), window.name()).arg(contrast)));
    }
}

//! The search can stop before the first read. Long notices must fit beside Stop on a narrow page.
void FextSearchTests::searchStatusTransitions()
{
    QWidget parent;
    FextStatusLine line{&parent};
    FextMessageModel::Progress progress;
    progress.growing = true;
    line.showProgress(progress, -1);
    QCOMPARE(line.text(), QStringLiteral("Searching…"));
    QVERIFY(!line.stopButton()->isHidden());
    progress.growing = false;
    progress.stopped = true;
    line.showProgress(progress, -1);
    QCOMPARE(line.text(), QStringLiteral("Search stopped. 0 found."));
    QVERIFY(line.stopButton()->isHidden());

    progress.stopped = false;
    progress.growing = true;
    progress.oldest_height = 1000000;
    progress.searched_in_part = 12;
    progress.unreadable = 3;
    line.showProgress(progress, -1);
    QVERIFY(line.minimumSizeHint().width() < 640);
    QVERIFY(!line.stopButton()->isHidden());
    QVERIFY(!line.text().contains(QStringLiteral("Scroll up")));
    progress.growing = false;
    line.showProgress(progress, -1);
    QVERIFY(line.text().endsWith(QStringLiteral("Scroll up to search older messages.")));
    QVERIFY(line.stopButton()->isHidden());

    progress.oldest_end = true;
    progress.searched_in_part = 0;
    line.showProgress(progress, -1);
    QCOMPARE(line.text(), QStringLiteral("Partial results. 0 found. 3 message reads failed."));
    QCOMPARE(AccessibleName(line.findChild<QLabel*>()), line.text());
}

//! The line under the box: how far back a search has read, what it found, the long messages it read only in part,
//! and, at the oldest end, that history before a block is missing on this computer.
void FextSearchTests::progressSaysHowFar()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 100, 199);
    // Heights below 100 were removed to keep the index under its size limit.
    record.Show({{100, 199}}, 100);
    record.EditStatus([](opreturn::RecordStatus& status) { status.cap_bytes = 1 << 30; });
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    Search(*f.page, Mode::TEXT, QStringLiteral("message 15"));
    Listed(f);
    // The gap row of the heights below the floor, and the messages found.
    QCOMPARE(f.kinds(), QStringLiteral("GMMMMMMMMMM"));
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("10 found. No more messages on this computer before block 100."));
    QVERIFY(!f.page->statusLine()->showsProblem());
    // A screen reader is told the line's text, in a line of its own name.
    QCOMPARE(AccessibleName(f.page->statusLine()->findChild<QLabel*>()), f.page->statusLine()->text());
    QCOMPARE(AccessibleName(f.page->statusLine()), QStringLiteral("Search and hiding"));
    // No search: no line.
    QTest::keyClick(f.page->searchBar()->edit(), Qt::Key_Escape);
    QVERIFY(f.settle());
    QCOMPARE(f.page->statusLine()->text(), QString{});

    // A search whose list fills the screens above the one shown waits there, and says how far back it has read.
    PageFixture g(false);
    AddMessageRun(*g.record, 0, 9999);
    g.record->Show({{0, 9999}});
    g.page->attachRecord(g.record);
    QVERIFY(g.settle());
    Search(*g.page, Mode::TEXT, QStringLiteral("message"));
    QVERIFY(g.settle());
    const FextMessageModel::Progress progress{g.model().progress()};
    QVERIFY(!progress.oldest_end && !progress.growing && progress.oldest_height > 0);
    QCOMPARE(int64_t(progress.found), int64_t(9999 - progress.oldest_height + 1));
    QCOMPARE(g.page->statusLine()->text(), QStringLiteral("Searched back to %1 (block %2): %3 found. Scroll up to search older messages.")
                                               .arg(fext::DateText(1700000000 + int64_t(progress.oldest_height)), fext::NumberText(progress.oldest_height),
                                                    fext::NumberText(int64_t(progress.found))));
    QVERIFY(!g.page->statusLine()->stopButton()->isVisible());
}

//! A text search looks at the first 64 KiB of a long message, and says so; with "Search whole messages" it reads
//! the whole message.
void FextSearchTests::searchWholeMessages()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessage(record, 0, 0, "a short message", 1);
    std::string long_text(70000, 'a');
    long_text += " far needle";
    AddMessage(record, 1, 0, long_text, 2);
    record.Show({{0, 1}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    Search(*f.page, Mode::TEXT, QStringLiteral("far needle"));
    QCOMPARE(Listed(f).size(), 0);
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("Partial results. 0 found. 1 long message was searched only in part. "
                                                         "To check long confirmed messages in full, turn on Search whole messages in FEXT settings."));
    // The setting, as the settings dialog stores it, applies to the search that runs.
    f.page->openSettings();
    FextSettingsDialog* const dialog{f.page->findChild<FextSettingsDialog*>()};
    QVERIFY(dialog);
    QCheckBox* const whole{dialog->findChild<QCheckBox*>(QStringLiteral("searchWhole"))};
    QVERIFY(whole && !whole->isChecked());
    whole->click();
    QVERIFY(QSettings().value(QStringLiteral("fext/searchWhole")).toBool());
    QCOMPARE(Listed(f).size(), 1);
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("Searched every message on this computer: 1 found."));
    delete dialog;
    // Read back when a page is made.
    QSettings settings;
    QVERIFY(fext::ReadTabSettings(settings).search_whole);
}

//! The plain ASCII rule reads the same part of a confirmed message as text search, even in a search by payer.
void FextSearchTests::wholeMessagesWithAsciiOnly()
{
    QSettings().setValue(QStringLiteral("fext/asciiOnly"), true);
    PageFixture f(false);
    opreturn::TxBrief tx{Brief(1, 1700000000)};
    tx.paid_by = PayerScript(4242);
    f.record->AddRow({0, 0}, Script(std::string(70000, 'a') + "\xc3\xa9"), tx);
    AddMessage(*f.record, 1, 0, "another payer", 2);
    f.record->Show({{0, 1}});
    f.page->attachRecord(f.record);
    QCOMPARE(Listed(f).size(), 2);
    Search(*f.page, Mode::PAID_BY, QString::fromStdString(HexStr(tx.paid_by)));
    QCOMPARE(Listed(f).size(), 1);
    QVERIFY(f.page->statusLine()->text().contains(QStringLiteral("Search whole messages")));

    f.page->openSettings();
    FextSettingsDialog* const dialog{f.page->findChild<FextSettingsDialog*>()};
    QVERIFY(dialog);
    QCheckBox* const whole{dialog->findChild<QCheckBox*>(QStringLiteral("searchWhole"))};
    QVERIFY(whole && !whole->isChecked());
    whole->click();
    QCOMPARE(Listed(f).size(), 0);
    QVERIFY(f.page->searching());
    QVERIFY(!f.page->statusLine()->text().contains(QStringLiteral("Search whole messages")));
    QTest::keyClick(f.page->searchBar()->edit(), Qt::Key_Escape);
    QCOMPARE(Listed(f), QStringList{QStringLiteral("another payer")});
    whole->click();
    QCOMPARE(Listed(f).size(), 2);
    delete dialog;
}

//! Even whole-message search only has the head of an unconfirmed script. A missed match still needs a notice.
void FextSearchTests::unconfirmedSearchLimit()
{
    QSettings().setValue(QStringLiteral("fext/searchWhole"), true);
    PageFixture f(false);
    AddMessage(*f.record, 0, 0, "a confirmed message", 1);
    f.record->Show({{0, 0}});
    f.record->SetMempool(true);
    auto entry{Unconfirmed(2, std::string(5000, 'a') + " far needle")};
    entry.outputs.front().script_prefix.resize(opreturn::SCRIPT_HEAD_SIZE);
    f.record->PutUnconfirmed(entry);
    f.record->PublishMempool();
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    // A payer search alone does not read the message text.
    Search(*f.page, Mode::PAID_BY, QString::fromStdString(HexStr(PayerScript(2))));
    QCOMPARE(Listed(f), QStringList{QStringLiteral("a confirmed message")});
    QVERIFY(!f.page->statusLine()->text().contains(QStringLiteral("Partial results")));
    Search(*f.page, Mode::TEXT, QStringLiteral("far needle"));
    QCOMPARE(Listed(f).size(), 0);
    const QString partial{QStringLiteral("Partial results. 0 found. Long unconfirmed messages can only be searched in part. "
                                         "Search again after confirmation.")};
    QCOMPARE(f.page->statusLine()->text(), partial);
    // A refresh can reuse the decision about the long message. The notice goes away with that message.
    f.record->PutUnconfirmed(Unconfirmed(3, "short"));
    f.record->PublishMempool();
    QVERIFY(f.settle());
    QCOMPARE(f.page->statusLine()->text(), partial);
    f.record->SetMempool(false);
    QVERIFY(f.settle());
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("Searched every message on this computer: 0 found."));
}

//! A late match still lies beyond the default limit when a long unconfirmed message confirms during a search.
void FextSearchTests::searchDuringConfirmation()
{
    PageFixture f(false);
    AddMessage(*f.record, 0, 0, "short", 1);
    f.record->Show({{0, 0}});
    f.record->SetMempool(true);
    const std::string text{std::string(70000, 'a') + " far needle"};
    auto entry{Unconfirmed(2, text)};
    entry.outputs.front().script_prefix.resize(opreturn::SCRIPT_HEAD_SIZE);
    f.record->PutUnconfirmed(entry);
    f.record->PublishMempool();
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    Search(*f.page, Mode::TEXT, QStringLiteral("far needle"));
    QCOMPARE(Listed(f).size(), 0);
    QVERIFY(f.page->statusLine()->text().contains(QStringLiteral("after confirmation")));

    AddMessage(*f.record, 1, 0, text, 2);
    f.record->Show({{0, 1}});
    f.record->Notify(Change(opreturn::RecordChange::ROWS_ADDED | opreturn::RecordChange::STATUS, {1, 1}));
    f.record->RemoveUnconfirmed(Txid(2), opreturn::MempoolRemovalReason::CONFIRMED, FakeRecord::BlockHash(1));
    f.record->PublishMempool();
    QCOMPARE(Listed(f).size(), 0);
    const QString status{f.page->statusLine()->text()};
    QVERIFY2(status.contains(QStringLiteral("Search whole messages")), qPrintable(status));
    QVERIFY(!status.contains(QStringLiteral("after confirmation")));
    // A refresh of the unconfirmed list alone must not change what happened during the confirmed search.
    f.record->PutUnconfirmed(Unconfirmed(3, "short"));
    f.record->PublishMempool();
    QVERIFY(f.settle());
    QCOMPARE(f.page->statusLine()->text(), status);
    Search(*f.page, Mode::TEXT, QStringLiteral("far needle"));
    QCOMPARE(Listed(f).size(), 0);
    QCOMPARE(f.page->statusLine()->text(), status);
}

//! A confirmed script read failure on a live search must not look like a complete search with no matches.
void FextSearchTests::searchDuringReadFailure()
{
    PageFixture f(false);
    AddMessage(*f.record, 0, 0, "short", 1);
    f.record->Show({{0, 0}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    Search(*f.page, Mode::TEXT, QStringLiteral("far needle"));
    QCOMPARE(Listed(f).size(), 0);
    AddMessage(*f.record, 1, 0, std::string(5000, 'a') + " far needle", 2);
    f.record->FailNext(FakeRecord::Read::SCRIPT);
    f.record->Show({{0, 1}});
    f.record->Notify(Change(opreturn::RecordChange::ROWS_ADDED | opreturn::RecordChange::STATUS, {1, 1}));
    QCOMPARE(Listed(f).size(), 0);
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("Partial results. 0 found. 1 message could not be read."));
    Search(*f.page, Mode::TEXT, QStringLiteral("far needle"));
    QCOMPARE(Listed(f).size(), 1);
    QVERIFY(!f.page->statusLine()->text().contains(QStringLiteral("Partial results")));
}

//! Turning on the ASCII rule during a payer search checks the rows already on screen.
void FextSearchTests::asciiDuringPayerSearch()
{
    PageFixture f(false);
    opreturn::TxBrief tx{Brief(1, 1700000000)};
    tx.paid_by = PayerScript(4242);
    f.record->AddRow({0, 0}, Script(std::string(70000, 'a') + "\xc3\xa9"), tx);
    f.record->Show({{0, 0}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    Search(*f.page, Mode::PAID_BY, QString::fromStdString(HexStr(tx.paid_by)));
    QCOMPARE(Listed(f).size(), 1);
    QVERIFY(!f.page->statusLine()->text().contains(QStringLiteral("Partial results")));
    f.page->openSettings();
    FextSettingsDialog* const dialog{f.page->findChild<FextSettingsDialog*>()};
    QVERIFY(dialog);
    QCheckBox* const ascii{dialog->findChild<QCheckBox*>(QStringLiteral("asciiOnly"))};
    QVERIFY(ascii && !ascii->isChecked());
    ascii->click();
    QCOMPARE(Listed(f).size(), 1);
    const QString status{f.page->statusLine()->text()};
    QVERIFY2(status.contains(QStringLiteral("Search whole messages")), qPrintable(status));
    delete dialog;
}

//! Transaction ID: the list is read around the transaction's message, which is selected and on the screen, also for
//! an ID with white space around it; an unconfirmed transaction's row is selected at the newest end; a transaction
//! with no message here, one whose messages the list hides, and a text that is no transaction ID are said to be so, in
//! red.
void FextSearchTests::transactionJump()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 2999);
    // A row whose data is not text: binary messages are hidden.
    record.AddRow({3000, 0}, opreturn::test::OneDataPush(std::vector<unsigned char>{0xff, 0xfe, 0x00, 0x80}), Brief(7000, 1700003000));
    record.Show({{0, 3000}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(5000, "pending message"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());

    // Transaction 11 holds the message of height 10, far above the newest end the list shows.
    Search(*f.page, Mode::TRANSACTION, QString::fromStdString(Txid(11).GetHex()).toUpper());
    QVERIFY(f.settle());
    int row{CurrentRow(*f.page)};
    QVERIFY(row >= 0);
    QCOMPARE(f.model().anchorAt(row).key, (RowKey{10, 0}));
    QVERIFY(OnScreen(*f.page, row));
    QCOMPARE(f.page->statusLine()->text(), QString{});
    Shot(*f.page, "search-transaction-jump");
    // An ID pasted with white space around it is the same ID (transaction 21, the message of height 20).
    Search(*f.page, Mode::TRANSACTION, QStringLiteral(" \t") + QString::fromStdString(Txid(21).GetHex()) + QStringLiteral("  "));
    QVERIFY(f.settle());
    row = CurrentRow(*f.page);
    QVERIFY(row >= 0);
    QCOMPARE(f.model().anchorAt(row).key, (RowKey{20, 0}));
    QCOMPARE(f.page->statusLine()->text(), QString{});

    Search(*f.page, Mode::TRANSACTION, QString::fromStdString(Txid(5000).GetHex()));
    QVERIFY(f.settle());
    QVERIFY(WaitFor([&] { return CurrentRow(*f.page) >= 0 && f.model().kindAt(CurrentRow(*f.page)) == FextMessageModel::RowKind::UNCONFIRMED; }));
    QVERIFY(OnScreen(*f.page, CurrentRow(*f.page)));

    Search(*f.page, Mode::TRANSACTION, QString::fromStdString(Txid(9999).GetHex()));
    QVERIFY(f.settle());
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("No message of this transaction is on this computer."));
    QVERIFY(f.page->statusLine()->showsProblem());

    Search(*f.page, Mode::TRANSACTION, QString::fromStdString(Txid(7000).GetHex()));
    QVERIFY(f.settle());
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("This transaction's messages are not shown: they are not text, or the list hides them."));

    Search(*f.page, Mode::TRANSACTION, QStringLiteral("12ab"));
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("A transaction ID has 64 hexadecimal digits."));
    QCOMPARE(AccessibleName(f.page->statusLine()->findChild<QLabel*>()), QStringLiteral("A transaction ID has 64 hexadecimal digits."));
    Shot(*f.page, "search-transaction-format");
    // While the user types, a part of an ID is no mistake yet.
    f.page->searchBar()->edit()->setText(QStringLiteral("12abc"));
    QVERIFY(WaitFor([&] { return !f.page->searchBar()->searchPending(); }));
    QCOMPARE(f.page->statusLine()->text(), QString{});
}

//! A jump still on its way when a new search is typed moves the new search's list no more: the find is held inside its
//! first read while a text search is typed, then let go; the search's list shows its newest end, nothing selected.
void FextSearchTests::newSearchForgetsTheJumpOnItsWay()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 5999);
    record.Show({{0, 5999}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    std::mutex mutex;
    std::condition_variable changed;
    bool hold{true};
    bool entered{false};
    record.BeforeRead([&](const VisibilityRef&) {
        std::unique_lock<std::mutex> lock{mutex};
        entered = true;
        changed.notify_all();
        changed.wait(lock, [&] { return !hold; });
    });
    Search(*f.page, Mode::TRANSACTION, QString::fromStdString(Txid(11).GetHex()));
    QVERIFY(WaitFor([&] {
        std::lock_guard<std::mutex> lock{mutex};
        return entered;
    }));
    Search(*f.page, Mode::TEXT, QStringLiteral("message 59"));
    {
        std::lock_guard<std::mutex> lock{mutex};
        hold = false;
    }
    changed.notify_all();
    QVERIFY(f.settle());
    record.BeforeRead(nullptr);
    const QStringList listed{Listed(f)};
    QCOMPARE(listed.size(), 111);
    QCOMPARE(listed.back(), QStringLiteral("message 5999"));
    QVERIFY(f.model().lastFind().found == FextJobResult::Found::NONE);
    QCOMPARE(CurrentRow(*f.page), -1);
    QScrollBar* const bar{f.page->shownView()->verticalScrollBar()};
    QCOMPARE(bar->value(), bar->maximum());
}

/**
 * A jump selects the transaction it found, never another one under the same key. The block of the transaction
 * replaced right after the find's own check of the removal counter: the find is asked again, and says that the
 * transaction is gone. Replaced after the find was answered, before the list read the row: the row there is another
 * transaction's, and nothing is selected.
 */
void FextSearchTests::foundRowIsTheTransactions()
{
    const auto fake{std::make_shared<FakeRecord>()};
    const auto hooked{std::make_shared<HookedRecord>(fake)};
    AddMessageRun(*fake, 0, 5999);
    fake->Show({{0, 5999}});
    PageFixture f(false);
    f.page->attachRecord(hooked);
    QVERIFY(f.settle());
    // Another transaction in the block of height `height`, under the same key, and the notification of it.
    const auto replace = [&](int32_t height, uint32_t txid_n) {
        fake->RaiseRemovals();
        fake->EraseRows({height, height});
        AddMessage(*fake, height, 0, "another transaction", txid_n);
        fake->SetBlock(height, FakeRecord::BlockHash(500000 + height), 1700000000);
        fake->Show({{0, 5999}});
        fake->Notify(Change(opreturn::RecordChange::ROWS_REMOVED | opreturn::RecordChange::ROWS_ADDED | opreturn::RecordChange::STATUS,
                            {height, height}, {height, height}));
    };
    hooked->AfterRemovals(1, [&] { replace(10, 9999); });
    Search(*f.page, Mode::TRANSACTION, QString::fromStdString(Txid(11).GetHex()));
    QVERIFY(f.settle());
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("No message of this transaction is on this computer."));
    QCOMPARE(CurrentRow(*f.page), -1);

    // Every read waits from the find's check on, until the block is replaced.
    std::mutex mutex;
    std::condition_variable changed;
    bool armed{false};
    bool waiting{false};
    fake->BeforeRead([&](const VisibilityRef&) {
        std::unique_lock<std::mutex> lock{mutex};
        if (!armed) return;
        waiting = true;
        changed.notify_all();
        changed.wait(lock, [&] { return !armed; });
    });
    hooked->AfterRemovals(1, [&] {
        std::lock_guard<std::mutex> lock{mutex};
        armed = true;
    });
    Search(*f.page, Mode::TRANSACTION, QString::fromStdString(Txid(21).GetHex()));
    QVERIFY(WaitFor([&] {
        std::lock_guard<std::mutex> lock{mutex};
        return waiting && f.model().lastFind().found == FextJobResult::Found::ROW;
    }));
    replace(20, 9998);
    {
        std::lock_guard<std::mutex> lock{mutex};
        armed = false;
    }
    changed.notify_all();
    QVERIFY(f.settle());
    fake->BeforeRead(nullptr);
    QVERIFY(Listed(f).contains(QStringLiteral("another transaction")));
    QCOMPARE(CurrentRow(*f.page), -1);
}

//! Paid by: the messages a coin of an address paid for, by the address or by its script in hexadecimal; a text that
//! is neither is said to be so.
void FextSearchTests::paidBySearch()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 599);
    // Three messages paid for by one address, among others.
    for (const int32_t h : {600, 650, 700}) {
        opreturn::TxBrief tx{Brief(uint32_t(10000 + h), 1700000000 + uint32_t(h))};
        tx.paid_by = PayerScript(4242);
        record.AddRow({h, 0}, Script(strprintf("paid by the payer %d", h)), tx);
    }
    // A message paid for by a coin with an empty script.
    opreturn::TxBrief empty_payer{Brief(20000, 1700000701)};
    empty_payer.paid_by.clear();
    record.AddRow({701, 0}, Script("paid by a coin with an empty script"), empty_payer);
    record.Show({{0, 701}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    const QStringList expected{QStringLiteral("paid by the payer 600"), QStringLiteral("paid by the payer 650"), QStringLiteral("paid by the payer 700")};
    CTxDestination destination;
    QVERIFY(ExtractDestination(PayerScript(4242), destination));
    Search(*f.page, Mode::PAID_BY, QString::fromStdString(EncodeDestination(destination)));
    QCOMPARE(Listed(f), expected);
    Shot(*f.page, "search-paid-by");
    const CScript script{PayerScript(4242)};
    Search(*f.page, Mode::PAID_BY, QString::fromStdString(HexStr(script)));
    QCOMPARE(Listed(f), expected);
    Search(*f.page, Mode::PAID_BY, QStringLiteral("not an address"));
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("This is neither an address of this network nor a script in hexadecimal."));
    QVERIFY(!f.page->searching());
    QCOMPARE(Listed(f).size(), 604);
    // An MWEB address pays for no message, and has no script to search for.
    const QString mweb{QString::fromStdString(EncodeDestination(StealthAddress::Random()))};
    CScript none;
    QVERIFY(fext::ParsePayer(mweb, none) == fext::PayerText::MWEB);
    QVERIFY(none.empty());
    Search(*f.page, Mode::PAID_BY, mweb);
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("An MWEB address pays for no message: the payer shown is an ordinary address."));
    QVERIFY(f.page->statusLine()->showsProblem());
    QVERIFY(!f.page->searching());
    QCOMPARE(Listed(f).size(), 604);
    // Typed without Enter, an address is searched for, but a script only with Enter: the first characters of many
    // addresses are hexadecimal digits too ("fe" would be a script of one byte).
    FextSearchBar& bar{*f.page->searchBar()};
    for (const QString& typed : {QStringLiteral("fe"), QString::fromStdString(HexStr(script))}) {
        bar.edit()->setText(typed);
        QVERIFY(WaitFor([&] { return !bar.searchPending(); }));
        QVERIFY(!f.page->searching());
        QVERIFY(!f.page->statusLine()->showsProblem());
    }
    QTest::keyClick(bar.edit(), Qt::Key_Return);
    QCOMPARE(Listed(f), expected);
    QTest::keyClick(bar.edit(), Qt::Key_Escape);
    QVERIFY(!f.page->searching());
    bar.edit()->setText(QString::fromStdString(EncodeDestination(destination)));
    QVERIFY(WaitFor([&] { return !bar.searchPending(); }));
    QVERIFY(f.page->searching());
    QCOMPARE(Listed(f), expected);
}

//! While a search by payer is on, a new message of that payer comes in when the index has looked up who paid for it,
//! which is a moment after the list hears of its block; one of another payer does not.
void FextSearchTests::paidBySearchTakesNewMessages()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    const auto put_block = [&](int32_t height, bool coins_known) {
        opreturn::TxBrief found{Brief(uint32_t(2 * height + 1), 1700000000 + uint32_t(height))};
        found.paid_by = PayerScript(4242);
        const opreturn::TxBrief other{Brief(uint32_t(2 * height + 2), 1700000000 + uint32_t(height))};
        record.AddRow({height, 0}, Script(strprintf("paid by the payer %d", height)), coins_known ? found : CoinsToCome(found));
        record.AddRow({height, 1}, Script(strprintf("paid by another %d", height)), coins_known ? other : CoinsToCome(other));
        record.Show({{0, height}});
    };
    put_block(0, true);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    Search(*f.page, Mode::PAID_BY, QString::fromStdString(HexStr(PayerScript(4242))));
    QCOMPARE(Listed(f), QStringList{"paid by the payer 0"});
    put_block(1, false);
    record.Notify(Change(opreturn::RecordChange::ROWS_ADDED | opreturn::RecordChange::STATUS, {1, 1}));
    QVERIFY(f.settle());
    QCOMPARE(Listed(f), QStringList{"paid by the payer 0"});
    put_block(1, true);
    NotifyCoinsFound(record, {1, 1});
    QVERIFY(f.settle());
    QCOMPARE(Listed(f), (QStringList{"paid by the payer 0", "paid by the payer 1"}));
}

//! A date jumps to the first block with messages from that day on (local time), found by the loader through the
//! index's block entries; the message there is selected. A date after the last message is said to be so.
void FextSearchTests::dateJump()
{
    // A zone with an offset (5:45 ahead of UTC), so that a date read as UTC would jump elsewhere.
    TimeZone zone{"Asia/Kathmandu"};
    QCOMPARE(QDateTime(QDate(2023, 11, 16), QTime(0, 0), Qt::LocalTime).toSecsSinceEpoch(), qint64{1700072100});
    PageFixture f(false);
    FakeRecord& record{*f.record};
    // More than the list reads at first from the newest end, so that the jump must read the list anew.
    AddMessageRun(record, 0, 5999);
    // A block a minute, from 1,700,000,000 (14 November 2023) on.
    for (int32_t h = 0; h <= 5999; ++h) record.SetBlock(h, FakeRecord::BlockHash(h), uint32_t(1700000000 + 60 * h));
    record.Show({{0, 5999}});
    ReadThreads threads;
    threads.Watch(record);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    const QDate day{2023, 11, 16};
    // Midnight of that day in Kathmandu: 18:15 the day before in UTC.
    const int64_t start{1700072100};
    const int32_t expected{int32_t((start - 1700000000 + 59) / 60)};
    Search(*f.page, Mode::BLOCK_OR_DATE, day.toString(Qt::ISODate));
    QVERIFY(f.settle());
    const int row{CurrentRow(*f.page)};
    QVERIFY(row >= 0);
    QCOMPARE(f.model().anchorAt(row).key, (RowKey{expected, 0}));
    QVERIFY(OnScreen(*f.page, row));
    QCOMPARE(threads.on_gui.load(), 0);

    Search(*f.page, Mode::BLOCK_OR_DATE, QStringLiteral("2031-01-01"));
    QVERIFY(f.settle());
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("No message on this computer is from that date or later."));
    Search(*f.page, Mode::BLOCK_OR_DATE, QStringLiteral("2023-13-45"));
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("Type a block height, such as 1094000, or a date, such as 2026-11-14."));

    // A date is year, month and day and nothing more; a height's separators part groups of three digits.
    int32_t height{-1};
    int64_t time{-1};
    for (const QString& typed : {QStringLiteral("2026-11-14 x"), QStringLiteral("2026-11-14T10:00"), QStringLiteral("2026-11-14..2026-11-01"),
                                 QStringLiteral("2026a11b14"), QStringLiteral("2026-2-14"), QStringLiteral("14.11.2026"), QStringLiteral("3.5"),
                                 QStringLiteral("1,,2"), QStringLiteral("12,"), QStringLiteral(",12"), QStringLiteral("1,0940,00")}) {
        QVERIFY2(!fext::ParseHeightOrDate(typed, height, time), qPrintable(typed));
    }
    for (const QString& typed : {QStringLiteral("1094000"), QStringLiteral("1,094,000"), QStringLiteral(" 1 094 000 ")}) {
        QVERIFY2(fext::ParseHeightOrDate(typed, height, time) && height == 1094000 && time == -1, qPrintable(typed));
    }
    // Where the clocks jump over midnight the day starts when they land; a day the zone skips starts with the next.
    {
        TimeZone havana{"America/Havana"};
        QVERIFY(fext::ParseHeightOrDate(QStringLiteral("2026-03-08"), height, time));
        QCOMPARE(time, int64_t{1772946000});
        QCOMPARE(height, -1);
    }
    {
        TimeZone apia{"Pacific/Apia"};
        QVERIFY(fext::ParseHeightOrDate(QStringLiteral("2011-12-30"), height, time));
        QCOMPARE(time, int64_t{1325239200});
    }
}

//! A height jumps to the first message of that block or after it, written with or without separators; a block above
//! the newest the index has is said to be so.
void FextSearchTests::blockJump()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    // Block 1,500 has no message: the jump goes to the next that has one, far above what the list reads at first.
    AddMessageRun(record, 0, 1499);
    AddMessageRun(record, 1501, 5999);
    record.Show({{0, 5999}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    for (const QString& typed : {QStringLiteral("1500"), QStringLiteral("1,500"), QStringLiteral(" 1 500 ")}) {
        Search(*f.page, Mode::BLOCK_OR_DATE, typed);
        QVERIFY(f.settle());
        const int row{CurrentRow(*f.page)};
        QVERIFY2(row >= 0, qPrintable(typed));
        QCOMPARE(f.model().anchorAt(row).key, (RowKey{1501, 0}));
        QVERIFY(OnScreen(*f.page, row));
    }
    Search(*f.page, Mode::BLOCK_OR_DATE, QStringLiteral("8000"));
    QVERIFY(f.settle());
    QCOMPARE(f.page->statusLine()->text(), QStringLiteral("The FEXT record does not have block %1 yet.").arg(fext::NumberText(8000)));
    // The jump left the list where it was.
    QCOMPARE(f.model().anchorAt(CurrentRow(*f.page)).key, (RowKey{1501, 0}));
}

//! In Text mode a transaction ID in the box offers "Go to transaction", which changes the mode and jumps; the mode
//! never changes by itself.
void FextSearchTests::goToTransactionOffered()
{
    PageFixture f(false);
    AddMessageRun(*f.record, 0, 2999);
    f.record->Show({{0, 2999}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextSearchBar& bar{*f.page->searchBar()};
    bar.setMode(Mode::TEXT);
    QVERIFY(!bar.goToTransactionButton()->isVisible());
    bar.edit()->setText(QString::fromStdString(Txid(101).GetHex()));
    QVERIFY(bar.goToTransactionButton()->isVisible());
    QVERIFY(f.settle());
    QCOMPARE(bar.mode(), Mode::TEXT);
    Shot(*f.page, "search-go-to-transaction");
    QTest::mouseClick(bar.goToTransactionButton(), Qt::LeftButton);
    QCOMPARE(bar.mode(), Mode::TRANSACTION);
    QVERIFY(!bar.goToTransactionButton()->isVisible());
    QVERIFY(f.settle());
    QCOMPARE(f.model().anchorAt(CurrentRow(*f.page)).key, (RowKey{100, 0}));
}

//! Ctrl+F goes to the box; typing runs the search only after the delay; Enter runs it at once; Esc empties the box
//! and ends the search.
void FextSearchTests::keysOfTheSearch()
{
    PageFixture f(false);
    AddMessageRun(*f.record, 0, 99);
    f.record->Show({{0, 99}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    f.page->activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(f.page.get()));
    f.page->shownView()->setFocus();
    QTest::keyClick(f.page->shownView(), Qt::Key_F, Qt::ControlModifier);
    FextSearchBar& bar{*f.page->searchBar()};
    QCOMPARE(QApplication::focusWidget(), static_cast<QWidget*>(bar.edit()));
    QTest::keyClicks(bar.edit(), QStringLiteral("message 7"));
    QVERIFY(bar.searchPending());
    QVERIFY(!f.page->searching());
    QVERIFY(WaitFor([&] { return f.page->searching(); }));
    QCOMPARE(Listed(f).size(), 11);
    QTest::keyClicks(bar.edit(), QStringLiteral("7"));
    QTest::keyClick(bar.edit(), Qt::Key_Return);
    QVERIFY(!bar.searchPending());
    QCOMPARE(Listed(f), QStringList{QStringLiteral("message 77")});
    QTest::keyClick(bar.edit(), Qt::Key_Escape);
    QVERIFY(bar.text().isEmpty());
    QVERIFY(!f.page->searching());
    QCOMPARE(Listed(f).size(), 100);
}

//! A measurement, not a test (FEXT_MEASURE): a text search through a million messages, made up as they are read.
//! The GUI's event loop keeps turning (a 10 ms timer's lateness), and a new search stops the old one at once.
void FextSearchTests::largeSearch()
{
    if (qEnvironmentVariableIsEmpty("FEXT_MEASURE")) QSKIP("set FEXT_MEASURE to measure");
    const int32_t heights{1000000};
    const auto record{std::make_shared<SyntheticRecord>(heights)};
    FextPage page;
    page.resize(1000, 680);
    page.show();
    page.attachRecord(record);
    QVERIFY(WaitFor([&] { return page.messageModel()->rowCount() > 0 && page.messageModel()->settled(); }));
    // A timer every 10 ms: how late it ever is while the search runs.
    QElapsedTimer clock;
    clock.start();
    qint64 last{0};
    qint64 worst{0};
    QTimer tick;
    tick.setInterval(10);
    QObject::connect(&tick, &QTimer::timeout, [&] {
        const qint64 now{clock.elapsed()};
        worst = std::max(worst, now - last - 10);
        last = now;
    });
    QElapsedTimer search;
    search.start();
    Search(page, Mode::TEXT, QStringLiteral("no message holds this"));
    last = clock.elapsed();
    tick.start();
    QVERIFY(WaitFor([&] { return page.messageModel()->progress().oldest_end && page.messageModel()->settled(); }, 600000));
    const qint64 whole_ms{search.elapsed()};
    tick.stop();
    // A new search while one runs: how long until the old one's job has stopped and the new one has its result.
    Search(page, Mode::TEXT, QStringLiteral("no message holds this either"));
    QVERIFY(WaitFor([&] { return page.messageModel()->progress().growing; }));
    QElapsedTimer replace;
    replace.start();
    Search(page, Mode::TEXT, QStringLiteral("message number 999999"));
    QVERIFY(WaitFor([&] { return page.messageModel()->progress().found == 1; }, 60000));
    const qint64 replace_ms{replace.elapsed()};
    qInfo("search of %d messages: %lld ms in all, the GUI's 10 ms timer at most %lld ms late; a new search found its "
          "message %lld ms after it was typed",
          heights, whole_ms, worst, replace_ms);
}
