// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/test/fexttestutil.h>

#include <crypto/common.h>
#include <opreturn/script.h>
#include <qt/fext/fextpage.h>
#include <qt/fext/fexttableview.h>
#include <script/standard.h>

#include <atomic>
#include <csignal>

#include <QAbstractButton>
#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFont>
#include <QImage>
#include <QMessageBox>
#include <QPainter>
#include <QSettings>
#include <QStackedWidget>
#include <QThread>
#include <QWidget>

namespace fexttest {

namespace {
uint256 MakeId(uint32_t n, uint8_t kind)
{
    uint256 id;
    WriteLE32(id.begin(), n);
    *(id.end() - 1) = kind;
    return id;
}
} // namespace

uint256 Txid(uint32_t n) { return MakeId(n, 0x7a); }
uint256 BlockId(uint32_t n) { return MakeId(n, 0xb1); }

std::vector<unsigned char> Script(const std::string& bytes)
{
    return opreturn::test::OneDataPush(std::vector<unsigned char>(bytes.begin(), bytes.end()));
}

opreturn::TxBrief Brief(uint32_t n, uint32_t time)
{
    opreturn::TxBrief tx;
    tx.txid = Txid(n);
    tx.block_time = time;
    tx.paid_by_kind = opreturn::PaidByKind::SCRIPT;
    uint160 key;
    WriteLE32(key.begin(), n + 1);
    tx.paid_by = GetScriptForDestination(PKHash(key));
    tx.fee = 1000;
    tx.vsize = 200;
    tx.n_in = 1;
    tx.n_out = 2;
    tx.n_rows = 1;
    tx.n_other = 1;
    return tx;
}

void AddMessage(FakeRecord& record, int32_t height, uint32_t row, const std::string& text, uint32_t txid_n)
{
    record.AddRow({height, row}, Script(text), Brief(txid_n, 1700000000 + uint32_t(height)));
}

void AddMessageRun(FakeRecord& record, int32_t from, int32_t to)
{
    for (int32_t h = from; h <= to; ++h) AddMessage(record, h, 0, "message " + std::to_string(h), uint32_t(h + 1));
}

opreturn::MempoolEntry Unconfirmed(uint32_t txid_n, const std::string& text)
{
    opreturn::MempoolEntry entry;
    entry.tx = Brief(txid_n, 0);
    entry.tx.paid_by_kind = opreturn::PaidByKind::PENDING;
    entry.tx.paid_by.clear();
    entry.tx.fee = -1;
    const std::vector<unsigned char> script{Script(text)};
    const opreturn::ParsedScript parsed{opreturn::ParseOpReturn(script, opreturn::PARSE_FACTS)};
    opreturn::MempoolOutput output;
    output.vout = 0;
    output.flags = parsed.flags;
    output.script_size = uint32_t(script.size());
    output.data_size = uint32_t(parsed.data_size);
    output.script_prefix = script;
    entry.outputs.push_back(output);
    entry.first_seen = 1800000000;
    return entry;
}

#ifndef WIN32
FileSizeLimit::FileSizeLimit(rlim_t bytes) : m_old_action(std::signal(SIGXFSZ, SIG_IGN))
{
    if (::getrlimit(RLIMIT_FSIZE, &m_old_limit) != 0) qFatal("getrlimit failed");
    struct rlimit limit{m_old_limit};
    limit.rlim_cur = bytes;
    if (::setrlimit(RLIMIT_FSIZE, &limit) != 0) qFatal("setrlimit failed");
}

FileSizeLimit::~FileSizeLimit()
{
    ::setrlimit(RLIMIT_FSIZE, &m_old_limit);
    std::signal(SIGXFSZ, m_old_action);
}
#endif

opreturn::TxBrief CoinsToCome(opreturn::TxBrief tx)
{
    tx.fee = -1;
    tx.paid_by_kind = opreturn::PaidByKind::PENDING;
    tx.paid_by.clear();
    tx.tx_flags |= opreturn::TX_SPENT_PENDING;
    return tx;
}

void NotifyCoinsFound(FakeRecord& record, opreturn::HeightRange heights)
{
    opreturn::RecordChange change{Change(opreturn::RecordChange::ROWS_UPDATED)};
    change.updated = heights;
    record.Notify(change);
}

opreturn::RecordChange Change(uint8_t kinds, opreturn::HeightRange added, opreturn::HeightRange removed)
{
    opreturn::RecordChange change;
    change.kinds = kinds;
    change.added = added;
    change.removed = removed;
    return change;
}

void HookedRecord::BetweenTheLooks(std::function<void()> fn)
{
    std::lock_guard<std::mutex> lock{m_mutex};
    m_between_looks = std::move(fn);
    m_looks = 0;
}

void HookedRecord::look()
{
    std::function<void()> fn;
    if (QThread::currentThread() != QCoreApplication::instance()->thread()) {
        std::lock_guard<std::mutex> lock{m_mutex};
        if (m_between_looks && ++m_looks == 2) fn.swap(m_between_looks);
    }
    if (fn) fn();
}

opreturn::VisibilityRef HookedRecord::getVisibility()
{
    look();
    return m_fake->getVisibility();
}

opreturn::MempoolSnapshotRef HookedRecord::getMempoolSnapshot()
{
    const std::function<void()> before{take(m_before_mempool_look)};
    if (before) before();
    look();
    logCall("M");
    return m_fake->getMempoolSnapshot();
}

opreturn::RowBatch HookedRecord::readRows(const opreturn::RowRequest& request)
{
    const std::function<void()> before{take(m_before_read_rows)};
    logCall("B");
    if (before) before();
    opreturn::RowBatch batch{m_fake->readRows(request)};
    m_rows_read += batch.rows.size();
    return batch;
}

opreturn::ReadResult HookedRecord::readRow(const opreturn::RowKey& key, opreturn::RowView& out, const opreturn::VisibilityRef& v)
{
    const std::function<void()> before{take(m_before_read_row)};
    const std::function<void()> after{take(m_after_read_row)};
    logCall(std::to_string(key.height));
    if (before) before();
    const opreturn::ReadResult read{m_fake->readRow(key, out, v)};
    if (after) after();
    return read;
}

void HookedRecord::BeforeReadRow(std::function<void()> fn)
{
    std::lock_guard<std::mutex> lock{m_mutex};
    m_before_read_row = std::move(fn);
}

void HookedRecord::AfterReadRow(std::function<void()> fn)
{
    std::lock_guard<std::mutex> lock{m_mutex};
    m_after_read_row = std::move(fn);
}

void HookedRecord::BeforeReadRows(std::function<void()> fn)
{
    std::lock_guard<std::mutex> lock{m_mutex};
    m_before_read_rows = std::move(fn);
}

void HookedRecord::BeforeMempoolLook(std::function<void()> fn)
{
    std::lock_guard<std::mutex> lock{m_mutex};
    m_before_mempool_look = std::move(fn);
}

std::function<void()> HookedRecord::take(std::function<void()>& hook)
{
    std::function<void()> fn;
    if (QThread::currentThread() != QCoreApplication::instance()->thread()) {
        std::lock_guard<std::mutex> lock{m_mutex};
        fn.swap(hook);
    }
    return fn;
}

void HookedRecord::Log(bool on)
{
    std::lock_guard<std::mutex> lock{m_mutex};
    m_logging = on;
    if (on) m_calls.clear();
}

std::vector<std::string> HookedRecord::Calls() const
{
    std::lock_guard<std::mutex> lock{m_mutex};
    return m_calls;
}

void HookedRecord::logCall(std::string call)
{
    std::lock_guard<std::mutex> lock{m_mutex};
    if (m_logging) m_calls.push_back(std::move(call));
}

void HookedRecord::AfterRemovals(int n, std::function<void()> fn)
{
    std::lock_guard<std::mutex> lock{m_mutex};
    m_removals_left = n;
    m_after_removals = std::move(fn);
}

uint64_t HookedRecord::getRemovals()
{
    const uint64_t removals{m_fake->getRemovals()};
    std::function<void()> fn;
    if (QThread::currentThread() != QCoreApplication::instance()->thread()) {
        std::lock_guard<std::mutex> lock{m_mutex};
        if (m_after_removals && --m_removals_left == 0) fn.swap(m_after_removals);
    }
    if (fn) fn();
    return removals;
}

namespace {
QtMessageRecorder* g_recorder{nullptr};
std::mutex g_recorder_mutex;
} // namespace

QtMessageRecorder::QtMessageRecorder()
{
    std::lock_guard<std::mutex> lock{g_recorder_mutex};
    g_recorder = this;
    m_previous = qInstallMessageHandler(&Handle);
}

QtMessageRecorder::~QtMessageRecorder()
{
    qInstallMessageHandler(m_previous);
    std::lock_guard<std::mutex> lock{g_recorder_mutex};
    g_recorder = nullptr;
}

QStringList QtMessageRecorder::unexpected() const
{
    std::lock_guard<std::mutex> lock{m_mutex};
    return m_unexpected;
}

void QtMessageRecorder::Handle(QtMsgType type, const QMessageLogContext& context, const QString& text)
{
    QtMessageHandler previous{nullptr};
    {
        std::lock_guard<std::mutex> lock{g_recorder_mutex};
        if (g_recorder) {
            previous = g_recorder->m_previous;
            const bool serious{type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg};
            // The platform plugins without a window manager (offscreen, minimal) note what they cannot do, for every
            // window (propagateSizeHints) and for every popup (raise, grabbing the keyboard): not the page's doing.
            if (serious && !text.startsWith(QLatin1String("This plugin does not support "))) {
                std::lock_guard<std::mutex> recorded{g_recorder->m_mutex};
                g_recorder->m_unexpected << text;
            }
        }
    }
    if (previous) previous(type, context, text);
}

ModelMirror::ModelMirror(FextMessageModel& model) : m_model(model)
{
    for (int row = 0; row < m_model.rowCount(); ++row) m_rows.push_back(rowTexts(row));
    m_connections << QObject::connect(&m_model, &QAbstractItemModel::rowsInserted, [this](const QModelIndex&, int first, int last) {
        for (int row = first; row <= last; ++row) m_rows.insert(m_rows.begin() + row, rowTexts(row));
    });
    m_connections << QObject::connect(&m_model, &QAbstractItemModel::rowsRemoved, [this](const QModelIndex&, int first, int last) {
        m_rows.erase(m_rows.begin() + first, m_rows.begin() + last + 1);
    });
    m_connections << QObject::connect(&m_model, &QAbstractItemModel::dataChanged, [this](const QModelIndex& top_left, const QModelIndex& bottom_right) {
        for (int row = top_left.row(); row <= bottom_right.row() && row < int(m_rows.size()); ++row) m_rows[row] = rowTexts(row);
    });
    // Rows that went or came in many places at once, as the model says (one pass over the mirror, so that a measurement
    // with a mirror sees the model's cost).
    m_connections << QObject::connect(&m_model, &QAbstractItemModel::layoutChanged, [this] {
        const FextMessageModel::RowsChange& change{m_model.rowsChange()};
        std::vector<QStringList> rows;
        rows.reserve(m_rows.size() + change.inserted.size());
        size_t removed{0};
        for (size_t row = 0; row < m_rows.size(); ++row) {
            if (removed < change.removed.size() && change.removed[removed] == int(row)) {
                ++removed;
                continue;
            }
            rows.push_back(std::move(m_rows[row]));
        }
        for (const int row : change.inserted) rows.insert(rows.begin() + row, rowTexts(row));
        m_rows = std::move(rows);
    });
}

ModelMirror::~ModelMirror()
{
    for (const QMetaObject::Connection& connection : m_connections) QObject::disconnect(connection);
}

QStringList ModelMirror::rowTexts(int row) const
{
    m_model.setPassiveForTest(true);
    QStringList texts;
    for (int column = 0; column < FextMessageModel::COLUMN_COUNT; ++column) texts << m_model.index(row, column).data().toString();
    texts << m_model.index(row, FextMessageModel::STATE_COLUMN).data(Qt::AccessibleTextRole).toString();
    m_model.setPassiveForTest(false);
    return texts;
}

QString ModelMirror::difference() const
{
    if (int(m_rows.size()) != m_model.rowCount()) return QString("the mirror has %1 rows, the model %2").arg(m_rows.size()).arg(m_model.rowCount());
    for (int row = 0; row < m_model.rowCount(); ++row) {
        const QStringList now{rowTexts(row)};
        if (now != m_rows[row]) {
            for (int column = 0; column < now.size(); ++column) {
                if (now[column] != m_rows[row][column]) {
                    return QString("row %1, column %2: \"%3\" without a signal, after \"%4\"").arg(row).arg(column).arg(now[column], m_rows[row][column]);
                }
            }
        }
    }
    return {};
}

PageFixture::PageFixture(bool attach, Place place) : record(std::make_shared<FakeRecord>())
{
    // Each page begins with the table's default columns, whatever an earlier test stored, and without the
    // introduction to FEXT, which a first start shows above the list.
    QSettings().remove("fext/tableState");
    QSettings().setValue("fext/introShown", true);
    if (place == Place::HIDDEN_IN_STACK) {
        stack = std::make_unique<QStackedWidget>();
        stack->addWidget(new QWidget(stack.get()));
        page = std::make_unique<FextPage>(stack.get());
        stack->addWidget(page.get());
        stack->setCurrentIndex(0);
        stack->resize(1000, 680);
        stack->show();
    } else {
        page = std::make_unique<FextPage>();
    }
    mirror = std::make_unique<ModelMirror>(*page->messageModel());
    if (!stack) {
        page->resize(1000, 680);
        page->show();
    }
    if (attach) page->attachRecord(record);
}

PageFixture::~PageFixture()
{
    mirror.reset();
}

FextMessageModel& PageFixture::model() const
{
    return *page->messageModel();
}

bool PageFixture::settle()
{
    // Settled twice in a row with the events in between handled: a layout after a result can ask for more.
    int calm{0};
    const bool settled{WaitFor([&] {
        calm = model().settled() && !page->viewportPending() ? calm + 1 : 0;
        return calm >= 3;
    })};
    if (mirror) {
        const QString difference{mirror->difference()};
        if (!difference.isEmpty()) qWarning("The list's model changed a cell without telling its view: %s", qPrintable(difference));
    }
    return settled;
}

QStringList PageFixture::heldMessages() const
{
    QStringList texts;
    FextMessageModel& m{model()};
    m.setPassiveForTest(true);
    for (int row = 0; row < m.rowCount(); ++row) {
        const int span{m.spanColumn(row)};
        texts << m.index(row, span >= 0 ? span : int(FextMessageModel::MESSAGE_COLUMN)).data().toString();
    }
    m.setPassiveForTest(false);
    return texts;
}

QStringList PageFixture::messages()
{
    QStringList texts;
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (!settle()) qWarning("The page did not settle within 10 seconds");
        texts.clear();
        bool placeholder{false};
        const FextMessageModel& m{model()};
        for (int row = 0; row < m.rowCount(); ++row) {
            // A row's text is in its message cell, or in the cell its text spans from (a gap row, a failed read).
            const int span{m.spanColumn(row)};
            const QModelIndex cell{m.index(row, span >= 0 ? span : int(FextMessageModel::MESSAGE_COLUMN))};
            const QString text{cell.data().toString()};
            if (span < 0 && text == QString(QChar(0x2026)) && cell.data(FextMessageModel::ProgramTextRole).toBool()) placeholder = true;
            texts << text;
        }
        if (!placeholder) break;
    }
    return texts;
}

QString PageFixture::kinds() const
{
    QString kinds;
    const FextMessageModel& m{model()};
    for (int row = 0; row < m.rowCount(); ++row) {
        switch (FextMessageModel::RowKind(m.index(row, 0).data(FextMessageModel::KindRole).toInt())) {
        case FextMessageModel::RowKind::MESSAGE:
            kinds += 'M';
            break;
        case FextMessageModel::RowKind::GAP:
            kinds += 'G';
            break;
        case FextMessageModel::RowKind::FAILED:
            kinds += 'F';
            break;
        case FextMessageModel::RowKind::UNCONFIRMED:
            kinds += 'U';
            break;
        }
    }
    return kinds;
}

MessageBoxAnswerer::MessageBoxAnswerer(const QString& button)
{
    QObject::connect(&m_timer, &QTimer::timeout, [this, button] {
        for (QWidget* widget : QApplication::topLevelWidgets()) {
            QMessageBox* const box{qobject_cast<QMessageBox*>(widget)};
            if (!box || !box->isVisible()) continue;
            texts << box->text();
            formats << box->textFormat();
            for (QAbstractButton* candidate : box->buttons()) {
                if (!button.isEmpty() && candidate->text().remove(QLatin1Char('&')) == button) {
                    candidate->click();
                    return;
                }
            }
            // No button of that text: another box than the case expects, which fails on what it checks instead of
            // waiting for the box to go.
            box->reject();
            return;
        }
    });
    m_timer.start(10);
}

namespace {
//! The log that records Qt's messages now, if any.
std::atomic<QtMessageLog*> g_message_log{nullptr};
} // namespace

QtMessageLog::QtMessageLog()
{
    g_message_log = this;
    m_previous = qInstallMessageHandler(&Handle);
}

QtMessageLog::~QtMessageLog()
{
    qInstallMessageHandler(m_previous);
    g_message_log = nullptr;
}

QStringList QtMessageLog::messages() const
{
    std::lock_guard<std::mutex> lock{m_mutex};
    return m_messages;
}

void QtMessageLog::Handle(QtMsgType type, const QMessageLogContext& context, const QString& text)
{
    QtMessageLog* const log{g_message_log.load()};
    if (!log) return;
    // Every message still goes where it went before (the test's output).
    if (log->m_previous) log->m_previous(type, context, text);
    if (type != QtWarningMsg && type != QtCriticalMsg && type != QtFatalMsg) return;
    // "This plugin does not support propagateSizeHints()", "... raise()": what the headless platform lacks.
    if (text.startsWith(QStringLiteral("This plugin does not support ")) && text.endsWith(QStringLiteral("()"))) return;
    std::lock_guard<std::mutex> lock{log->m_mutex};
    log->m_messages << text;
}

std::string Utf8Repeated(const std::vector<uint>& code_points, int count)
{
    std::vector<uint> text;
    while (int(text.size()) < count) text.push_back(code_points[text.size() % code_points.size()]);
    const QByteArray bytes{QString::fromUcs4(text.data(), int(text.size())).toUtf8()};
    return std::string(bytes.constData(), size_t(bytes.size()));
}

long ResidentKiB()
{
    QFile statm(QStringLiteral("/proc/self/statm"));
    if (!statm.open(QIODevice::ReadOnly)) return 0;
    const QList<QByteArray> fields{statm.readAll().split(' ')};
    return fields.size() > 1 ? fields[1].toLong() * 4 : 0;
}

bool WaitFor(const std::function<bool()>& condition, int timeout_ms)
{
    QElapsedTimer timer;
    timer.start();
    while (!condition()) {
        if (timer.elapsed() > timeout_ms) return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QCoreApplication::sendPostedEvents();
        QThread::msleep(1);
    }
    return true;
}

bool FontsDrawText()
{
    QImage image(200, 60, QImage::Format_ARGB32);
    image.fill(Qt::white);
    {
        QPainter painter(&image);
        painter.setPen(Qt::black);
        painter.setFont(QFont(QString(), 20));
        painter.drawText(10, 40, QString::fromUtf8("Hello 你好"));
    }
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            if (qGray(image.pixel(x, y)) < 128) return true;
        }
    }
    return false;
}

void Shot(QWidget& widget, const QString& name)
{
    const QByteArray dir{qgetenv("FEXT_SHOTS_DIR")};
    if (dir.isEmpty()) return;
    QDir().mkpath(QString::fromLocal8Bit(dir));
    widget.grab().save(QString::fromLocal8Bit(dir) + "/" + name + ".png");
}

QImage Grab(QWidget& widget)
{
    return widget.grab().toImage();
}

} // namespace fexttest
