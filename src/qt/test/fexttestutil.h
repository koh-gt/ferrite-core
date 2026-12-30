// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_FEXTTESTUTIL_H
#define BITCOIN_QT_TEST_FEXTTESTUTIL_H

#include <interfaces/handler.h>
#include <interfaces/opreturn.h>
#include <opreturn/script.h>
#include <qt/fext/fextmessagemodel.h>
#include <test/util/opreturn.h>
#include <tinyformat.h>
#include <uint256.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <QCoreApplication>
#include <QList>
#include <QMetaObject>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <QtGlobal>

#ifndef WIN32
#include <sys/resource.h>
#endif

class FextPage;

QT_BEGIN_NAMESPACE
class QImage;
class QStackedWidget;
class QWidget;
QT_END_NAMESPACE

/**
 * What the FEXT tab's Qt tests share: messages for the test double of the OP_RETURN index, a page shown on it, and
 * the pictures of the tab's states.
 */
namespace fexttest {

using opreturn::test::FakeRecord;

//! A 32-byte id made from a number; its last byte tells the kinds of ids apart and is never 0.
uint256 Txid(uint32_t n);
uint256 BlockId(uint32_t n);

//! An OP_RETURN script with one push of these bytes.
std::vector<unsigned char> Script(const std::string& bytes);

//! The facts of a transaction with one OP_RETURN row, paid for by a coin of a P2PKH address made from `n`, with a
//! fee of 1,000 atoms on 200 virtual bytes, in a block of time `time`.
opreturn::TxBrief Brief(uint32_t n, uint32_t time);

//! Adds a confirmed message (row `row` of `height`) with its transaction `txid_n`, at time 1,700,000,000 + height.
void AddMessage(FakeRecord& record, int32_t height, uint32_t row, const std::string& text, uint32_t txid_n);

//! "message <h>" at each height from `from` to `to`, each the only row of its block, with transaction h + 1.
void AddMessageRun(FakeRecord& record, int32_t from, int32_t to);

//! An unconfirmed transaction of the list with one output of `text`, first seen at 1,800,000,000.
opreturn::MempoolEntry Unconfirmed(uint32_t txid_n, const std::string& text);

//! The same facts before the index has looked up the coins that the transaction spends: neither payer nor fee known.
opreturn::TxBrief CoinsToCome(opreturn::TxBrief tx);
//! Tells the page, as the record's worker does, that the coins spent by the transactions of these heights are known.
void NotifyCoinsFound(FakeRecord& record, opreturn::HeightRange heights);

//! A change of the index, as the record's worker would send it.
opreturn::RecordChange Change(uint8_t kinds, opreturn::HeightRange added = {0, -1}, opreturn::HeightRange removed = {0, -1});

/**
 * Records Qt's messages while it lives, and passes each on to the handler installed before it. The test classes make
 * one in init() and fail the case in cleanup() on every warning, critical or fatal message it recorded but the notes
 * of the platform plugins without a window manager ("This plugin does not support propagateSizeHints()" for every
 * window, "... raise()" and "... grabbing the keyboard" for a popup): a page must not make Qt complain. Any thread may send messages; one recorder at a time.
 */
class QtMessageRecorder
{
public:
    QtMessageRecorder();
    ~QtMessageRecorder();
    QtMessageRecorder(const QtMessageRecorder&) = delete;
    QtMessageRecorder& operator=(const QtMessageRecorder&) = delete;
    //! The messages that fail a case.
    QStringList unexpected() const;

private:
    static void Handle(QtMsgType type, const QMessageLogContext& context, const QString& text);
    QtMessageHandler m_previous;
    mutable std::mutex m_mutex;
    QStringList m_unexpected;
};

/**
 * The display texts of a model as its signals alone say them: it reads the cells of rows when they are inserted (also
 * in one layout change: FextMessageModel::rowsChange) and when dataChanged names them, and nothing else, and drops
 * those of rows that go. When the model holds other texts than the mirror, a cell changed
 * without a signal, and the view would keep showing the old text until something else repaints it. It reads with
 * the model passive (setPassiveForTest), so that it asks for no read. GUI thread.
 */
class ModelMirror
{
public:
    explicit ModelMirror(FextMessageModel& model);
    ~ModelMirror();
    //! The first difference between the mirror and the model, or nothing.
    QString difference() const;

private:
    QStringList rowTexts(int row) const;
    FextMessageModel& m_model;
    std::vector<QStringList> m_rows;
    QList<QMetaObject::Connection> m_connections;
};

/**
 * A FEXT page of 1000 x 680 pixels, shown, on a FakeRecord. The record is attached at once unless `attach` is false.
 * The page is made in a fresh settings state for its table, with its introduction closed, and with a mirror of its
 * model (ModelMirror).
 */
struct PageFixture {
    //! Where the page is: a window of its own, shown; or, as the program makes it, the second page of a shown stack
    //! whose first page shows, so that the page itself has never been shown (stack->setCurrentWidget shows it).
    enum class Place { WINDOW, HIDDEN_IN_STACK };

    explicit PageFixture(bool attach = true, Place place = Place::WINDOW);
    ~PageFixture();

    //! The stack of HIDDEN_IN_STACK, null otherwise. It goes after the page, which leaves it when destroyed.
    std::unique_ptr<QStackedWidget> stack;
    std::shared_ptr<FakeRecord> record;
    std::unique_ptr<FextPage> page;
    std::unique_ptr<ModelMirror> mirror;

    FextMessageModel& model() const;
    /**
     * Processes events until the page has asked for nothing it has not got and has told the model its screen, at
     * most 10 seconds; whether it got there. Then compares the mirror with the model: a difference is written as a
     * Qt warning, which fails the case.
     */
    bool settle();
    //! The text of each row's message cell (or the text a row spans: a gap row, a failed read), after settling, top
    //! to bottom. A page that does not settle fails the case (a Qt warning).
    QStringList messages();
    //! The texts of the message cells the model holds now, without asking for any read (a placeholder where none).
    QStringList heldMessages() const;
    //! The kinds of the rows, top to bottom: "M" message, "G" gap, "F" failed, "U" unconfirmed.
    QString kinds() const;
};

//! Holds every read of the record that is not made on the GUI thread, from Hold to Release.
class ReadGate
{
public:
    explicit ReadGate(FakeRecord& record)
    {
        QThread* const gui{QCoreApplication::instance()->thread()};
        record.BeforeRead([this, gui](const opreturn::VisibilityRef&) {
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

//! The text of these code points in UTF-8, `count` code points long (the list repeated).
std::string Utf8Repeated(const std::vector<uint>& code_points, int count);

/**
 * A record of `heights` blocks with one message each, made up as it is read, for measurements with a history of
 * millions of messages (FakeRecord keeps its rows in memory). The messages of the oldest LONG_ROWS heights are 200
 * code points of stacked marks, emoji sequences or Arabic, after the height; the others are short. Rows are read as
 * the index reads them; everything else finds nothing. Shared by the measurements of the list (FextViewTests) and of
 * the cards (FextPageTests).
 */
class SyntheticRecord final : public interfaces::OpReturnRecord
{
public:
    static constexpr int32_t LONG_ROWS{2000};

    explicit SyntheticRecord(int32_t heights) : m_heights(heights)
    {
        // A letter with four marks above and below it; a family, a flag and a thumb with a skin tone, each one
        // sequence; Arabic words.
        m_samples.push_back(Utf8Repeated({'a', 0x0301, 0x0308, 0x0323, 0x0330}, 200));
        m_samples.push_back(Utf8Repeated({0x1F468, 0x200D, 0x1F469, 0x200D, 0x1F467, 0x200D, 0x1F466, 0x1F1E9, 0x1F1EA, 0x1F44D, 0x1F3FD, ' '}, 200));
        m_samples.push_back(Utf8Repeated({0x0645, 0x0631, 0x062D, 0x0628, 0x0627, ' ', 0x0628, 0x0627, 0x0644, 0x0639, 0x0627, 0x0644, 0x0645, ' '}, 200));
        auto visibility = std::make_shared<opreturn::Visibility>();
        visibility->coverage = std::make_shared<const std::vector<opreturn::HeightRange>>(std::vector<opreturn::HeightRange>{{0, heights - 1}});
        visibility->gaps = std::make_shared<const std::vector<opreturn::GapRange>>();
        visibility->live_tip = heights - 1;
        visibility->generation = 1;
        m_visibility = visibility;
    }
    opreturn::RowView Row(int32_t height) const
    {
        opreturn::RowView row;
        row.key = {height, 0};
        row.txpos = 1;
        const std::vector<unsigned char> script{Script(height < LONG_ROWS ? strprintf("%d %s", height, m_samples[height % m_samples.size()]) : strprintf("message number %d", height))};
        const opreturn::ParsedScript parsed{opreturn::ParseOpReturn(script, opreturn::PARSE_FACTS)};
        row.flags = parsed.flags;
        row.script_size = uint32_t(script.size());
        row.data_size = uint32_t(parsed.data_size);
        row.script_prefix = script;
        row.tx = Brief(uint32_t(height + 1), 1700000000 + uint32_t(height));
        return row;
    }
    opreturn::RecordStatus getStatus() override
    {
        opreturn::RecordStatus status;
        status.state = opreturn::State::RUNNING;
        status.node_known = true;
        status.live_tip = m_heights - 1;
        status.coverage = m_visibility->coverage;
        return status;
    }
    opreturn::VisibilityRef getVisibility() override { return m_visibility; }
    uint64_t getRemovals() override { return 0; }
    opreturn::RowBatch readRows(const opreturn::RowRequest& request) override
    {
        ++reads;
        opreturn::RowBatch batch;
        batch.next = request.from;
        batch.generation = 1;
        const int32_t lo{std::max(0, request.heights.lo)};
        const int32_t hi{std::min(m_heights - 1, request.heights.hi)};
        if (request.older) {
            // The rows before `from`: (h, 0) < from.
            int32_t h{std::min(request.from.n == 0 ? request.from.height - 1 : request.from.height, hi)};
            for (; h >= lo && batch.rows.size() < request.max_rows; --h) {
                batch.rows.push_back(Row(h));
                batch.next = {h, 0};
            }
            batch.end = h < lo;
        } else {
            int32_t h{std::max(request.from.height + 1, lo)};
            for (; h <= hi && batch.rows.size() < request.max_rows; ++h) {
                batch.rows.push_back(Row(h));
                batch.next = {h, 0};
            }
            batch.end = h > hi;
        }
        return batch;
    }
    opreturn::ReadResult readRow(const opreturn::RowKey& key, opreturn::RowView& out, const opreturn::VisibilityRef&) override
    {
        ++reads;
        if (key.n != 0 || key.height < 0 || key.height >= m_heights) return opreturn::ReadResult::NOT_FOUND;
        out = Row(key.height);
        return opreturn::ReadResult::FOUND;
    }
    opreturn::ReadResult readScript(const opreturn::RowKey&, size_t, size_t, std::vector<unsigned char>&, const opreturn::VisibilityRef&) override { return opreturn::ReadResult::NOT_FOUND; }
    opreturn::ReadResult readTransaction(const opreturn::TxKey&, size_t, size_t, opreturn::TxView&, const opreturn::VisibilityRef&) override { return opreturn::ReadResult::NOT_FOUND; }
    opreturn::ReadResult readBlock(int32_t, opreturn::BlockView&, const opreturn::VisibilityRef&) override { return opreturn::ReadResult::NOT_FOUND; }
    opreturn::ReadResult findTransaction(const uint256&, opreturn::TxKey&, const opreturn::VisibilityRef&) override { return opreturn::ReadResult::NOT_FOUND; }
    opreturn::ReadResult findHeightForTime(int64_t, int32_t&, const opreturn::VisibilityRef&) override { return opreturn::ReadResult::NOT_FOUND; }
    bool waitForTip(int) override { return false; }
    opreturn::MempoolSnapshotRef getMempoolSnapshot() override { return nullptr; }
    std::unique_ptr<interfaces::Handler> requestMempoolTransaction(const uint256&, size_t, size_t, std::function<void(bool, opreturn::TxView)> done) override
    {
        done(false, {});
        return interfaces::MakeHandler([] {});
    }
    void markOwn(const uint256&) override {}
    void setStartOptions(const opreturn::Options&) override {}
    void setRecordEnabled(bool) override {}
    void setMempoolEnabled(bool) override {}
    bool setMaxSize(uint64_t) override { return false; }
    void requestRebuild() override {}
    std::unique_ptr<interfaces::Handler> handleChanged(std::function<void(const opreturn::RecordChange&)>) override { return interfaces::MakeHandler([] {}); }
    std::unique_ptr<interfaces::Handler> handleMempoolChanged(std::function<void()>) override { return interfaces::MakeHandler([] {}); }

    std::atomic<uint64_t> reads{0};

private:
    std::vector<std::string> m_samples;
    const int32_t m_heights;
    opreturn::VisibilityRef m_visibility;
};

/**
 * A record that forwards every call to a FakeRecord, and runs a test's function once at a moment of the loader's
 * thread (never of the GUI thread): between a refresh's look at the unconfirmed list and its look at the index, in
 * whichever order the loader takes them (BetweenTheLooks); at the start of a refresh (BeforeMempoolLook); after the
 * n-th getRemovals() from now (AfterRemovals: after a job's check of the removal counter, before its result is
 * posted); or at the next read of a row or of rows (BeforeReadRow, AfterReadRow, BeforeReadRows).
 */
class HookedRecord final : public interfaces::OpReturnRecord
{
public:
    explicit HookedRecord(std::shared_ptr<FakeRecord> fake) : m_fake(std::move(fake)) {}
    //! Runs once, before the second of the next two looks (getMempoolSnapshot() or getVisibility()) of a thread
    //! other than the GUI thread (the loader's). Armed while the page is settled, the next two looks are those of
    //! one refresh, so it runs between them whichever the loader takes first.
    void BetweenTheLooks(std::function<void()> fn);
    //! Runs once, after the n-th getRemovals() from now of a thread other than the GUI thread.
    void AfterRemovals(int n, std::function<void()> fn);
    //! Runs once, at the next readRow() of a thread other than the GUI thread: before it forwards, or after.
    void BeforeReadRow(std::function<void()> fn);
    void AfterReadRow(std::function<void()> fn);
    //! Runs once, at the next readRows() of a thread other than the GUI thread, before it forwards: the next read of
    //! keys (a growth's or a refresh's; a read of cells reads row by row).
    void BeforeReadRows(std::function<void()> fn);
    //! Runs once, at the next getMempoolSnapshot() of a thread other than the GUI thread, before it forwards: the
    //! start of the next refresh, the only job that looks at the unconfirmed list.
    void BeforeMempoolLook(std::function<void()> fn);
    //! The rows every readRows() returned, of any thread.
    uint64_t RowsRead() const { return m_rows_read.load(); }
    //! What the loader called, in order, while Log(true): 'M' getMempoolSnapshot, 'B' readRows, and the height of
    //! each readRow (as its decimal digits). Any thread.
    void Log(bool on);
    std::vector<std::string> Calls() const;

    opreturn::RecordStatus getStatus() override { return m_fake->getStatus(); }
    opreturn::VisibilityRef getVisibility() override;
    uint64_t getRemovals() override;
    opreturn::RowBatch readRows(const opreturn::RowRequest& request) override;
    opreturn::ReadResult readRow(const opreturn::RowKey& key, opreturn::RowView& out, const opreturn::VisibilityRef& v) override;
    opreturn::ReadResult readScript(const opreturn::RowKey& key, size_t offset, size_t max_bytes, std::vector<unsigned char>& out, const opreturn::VisibilityRef& v) override { return m_fake->readScript(key, offset, max_bytes, out, v); }
    opreturn::ReadResult readTransaction(const opreturn::TxKey& key, size_t a, size_t b, opreturn::TxView& out, const opreturn::VisibilityRef& v) override { return m_fake->readTransaction(key, a, b, out, v); }
    opreturn::ReadResult readBlock(int32_t height, opreturn::BlockView& out, const opreturn::VisibilityRef& v) override { return m_fake->readBlock(height, out, v); }
    opreturn::ReadResult findTransaction(const uint256& txid, opreturn::TxKey& out, const opreturn::VisibilityRef& v) override { return m_fake->findTransaction(txid, out, v); }
    opreturn::ReadResult findHeightForTime(int64_t time, int32_t& out, const opreturn::VisibilityRef& v) override { return m_fake->findHeightForTime(time, out, v); }
    bool waitForTip(int timeout_ms) override { return m_fake->waitForTip(timeout_ms); }
    opreturn::MempoolSnapshotRef getMempoolSnapshot() override;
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
    const std::shared_ptr<FakeRecord> m_fake;
    mutable std::mutex m_mutex;
    //! Runs the function of BetweenTheLooks at its moment.
    void look();
    void logCall(std::string call);
    //! A hook to run now, taken from `hook` (it runs once) on a thread other than the GUI thread; empty on the GUI
    //! thread.
    std::function<void()> take(std::function<void()>& hook);

    std::function<void()> m_between_looks;
    int m_looks{0};
    std::function<void()> m_before_read_row;
    std::function<void()> m_after_read_row;
    std::function<void()> m_before_read_rows;
    std::function<void()> m_before_mempool_look;
    std::atomic<uint64_t> m_rows_read{0};
    bool m_logging{false};
    std::vector<std::string> m_calls;
    int m_removals_left{0};
    std::function<void()> m_after_removals;
};

/**
 * Records every warning Qt writes while it lives (qWarning, qCritical and qFatal, from Qt itself or from any code),
 * from any thread, and passes every message on as before. One at a time. It leaves out the warnings that the headless platforms of the tests (offscreen
 * and minimal) write when a window is shown or raised, "This plugin does not support propagateSizeHints()" and the
 * like: they say what the platform lacks, not what the code under test did.
 */
class QtMessageLog
{
public:
    QtMessageLog();
    ~QtMessageLog();
    QtMessageLog(const QtMessageLog&) = delete;
    QtMessageLog& operator=(const QtMessageLog&) = delete;

    QStringList messages() const;

private:
    static void Handle(QtMsgType type, const QMessageLogContext& context, const QString& text);
    QtMessageHandler m_previous;
    mutable std::mutex m_mutex;
    QStringList m_messages;
};

#ifndef WIN32
/**
 * While it lives, no file of the program can grow beyond this number of bytes. A write past them fails, as on a disk
 * that is full, and it fails late: when the file's buffer is written out.
 */
class FileSizeLimit
{
public:
    explicit FileSizeLimit(rlim_t bytes);
    ~FileSizeLimit();
    FileSizeLimit(const FileSizeLimit&) = delete;
    FileSizeLimit& operator=(const FileSizeLimit&) = delete;

private:
    //! What the signal of a write past the limit did before; it would end the program.
    void (*m_old_action)(int);
    struct rlimit m_old_limit;
};
#endif

/**
 * While it lives, answers every message box that shows: clicks its button with this text, or, for an empty text or a
 * box without such a button, closes it as Escape would (Cancel, or the only button). It keeps the boxes' texts and
 * text formats.
 */
class MessageBoxAnswerer
{
public:
    explicit MessageBoxAnswerer(const QString& button);
    QStringList texts;
    QList<Qt::TextFormat> formats;

private:
    QTimer m_timer;
};

//! The resident memory of the process, in KiB (Linux), or 0.
long ResidentKiB();

//! Processes events until the condition holds, at most `timeout_ms`; whether it holds.
bool WaitFor(const std::function<bool()>& condition, int timeout_ms = 10000);

//! Whether text is drawn: "Hello" and a CJK pair drawn into an image leave dark pixels. A pixel test that draws
//! no text would test nothing.
bool FontsDrawText();

//! Writes a picture of the widget to $FEXT_SHOTS_DIR/<name>.png when that variable is set; nothing otherwise.
void Shot(QWidget& widget, const QString& name);

//! The widget's pixels.
QImage Grab(QWidget& widget);

} // namespace fexttest

#endif // BITCOIN_QT_TEST_FEXTTESTUTIL_H
