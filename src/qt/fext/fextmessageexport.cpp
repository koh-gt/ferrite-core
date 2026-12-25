// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextmessageexport.h>

#include <fext/text.h>
#include <fext/unicode_data.h>
#include <key_io.h>
#include <opreturn/script.h>
#include <qt/fext/displaytext.h>
#include <qt/fext/fextmessagedetails.h>
#include <qt/fext/fexttexts.h>
#include <qt/fext/fextworker.h>
#include <qt/fext/safeconnect.h>
#include <script/standard.h>
#include <tinyformat.h>
#include <util/strencodings.h>
#include <util/time.h>

#include <algorithm>
#include <utility>

#include <QByteArray>
#include <QCloseEvent>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileInfo>
#include <QLabel>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QSaveFile>
#include <QStorageInfo>
#include <QVBoxLayout>

namespace {

using fext::GuardPlace;
using opreturn::ReadResult;
using Outcome = FextExportResult::Outcome;

const char* const PROGRESS_METHOD{"onProgress"};
const char* const PROGRESS_TYPE{"FextExportProgressPtr"};
const char* const FINISHED_METHOD{"onFinished"};
const char* const FINISHED_TYPE{"FextExportResultPtr"};

//! The messages written between two reports of the progress.
constexpr size_t PROGRESS_EVERY{256};
//! The dialog's width, in average characters of its font: its note wraps into a few lines.
constexpr int DIALOG_WIDTH_CHARACTERS{64};
//! What the export holds per message of a list, as the file comment states.
static_assert(sizeof(FextExportItem) <= 48, "an export item grew past the size the file comment states");
//! An upper bound of a line's bytes besides its text and hex: the other fields, their quotes and the separators.
constexpr uint64_t LINE_OVERHEAD{256};
//! The most bytes of UTF-8 a code point of the text takes, and the most a field grows by its quotes being doubled.
constexpr uint64_t UTF8_MAX_BYTES{4};
constexpr uint64_t QUOTES_FACTOR{2};

//! The characters before which an apostrophe makes a cell text in a spreadsheet: the starts of a formula, as ASCII
//! and in their full-width forms.
bool StartsFormula(uint32_t c)
{
    switch (c) {
    case '=':
    case '+':
    case '-':
    case '@':
    case 0xFF1D: // FULLWIDTH EQUALS SIGN
    case 0xFF0B: // FULLWIDTH PLUS SIGN
    case 0xFF0D: // FULLWIDTH HYPHEN-MINUS
    case 0xFF20: // FULLWIDTH COMMERCIAL AT
        return true;
    }
    return false;
}

//! An upper bound of the bytes a message of `data_size` bytes adds to the file: its hex, its text (each byte of the
//! message becomes at most one character, of at most four bytes, and at most EXPORT_TEXT_CODE_POINTS of them are
//! written; doubled quotes at most double it) and the other fields.
uint64_t LineEstimate(uint32_t data_size)
{
    const uint64_t text_code_points{std::min<uint64_t>(data_size, fext::EXPORT_TEXT_CODE_POINTS)};
    return 2 * uint64_t{data_size} + QUOTES_FACTOR * UTF8_MAX_BYTES * text_code_points + LINE_OVERHEAD;
}

//! A message of the export, as one operation's snapshots show it.
struct Found {
    ReadResult read{ReadResult::NOT_FOUND};
    bool confirmed{false};
    int32_t height{-1};
    int64_t time{0};
    uint32_t vout{0};
    uint32_t data_size{0};
    uint32_t script_size{0};
    uint16_t flags{0};
    opreturn::TxBrief tx;
    //! The head of the script the list's snapshot holds: the whole script when it is no longer.
    std::vector<unsigned char> head;
    //! Where it is: a row's key, or the entry and output of the unconfirmed list.
    opreturn::RowKey key;
};

//! A confirmed message of the export, as its row shows it.
void SetConfirmed(Found& found, opreturn::RowView& row)
{
    found.read = ReadResult::FOUND;
    found.confirmed = true;
    found.key = row.key;
    found.height = row.key.height;
    found.time = row.tx.block_time;
    found.vout = row.vout;
    found.data_size = row.data_size;
    found.script_size = row.script_size;
    found.flags = row.flags;
    found.tx = row.tx;
    found.head = std::move(row.script_prefix);
}

/**
 * Finds an item of the export with the snapshots of the export. A confirmed message at its key, when the row there is
 * the message the list read (NOT_FOUND, so counted as left, when another message stands there now). An unconfirmed
 * one in the index first, as the interface orders the two lists: a block may have taken it since the list last heard
 * of the mempool, and it is then written with its block; otherwise in the unconfirmed list. One read for a confirmed
 * message; a look-up for an unconfirmed one, and two reads more when a block holds it.
 */
Found Find(interfaces::OpReturnRecord& record, const opreturn::MempoolSnapshotRef& mempool, const opreturn::VisibilityRef& visibility,
           const FextExportItem& item)
{
    Found found;
    opreturn::RowView row;
    if (item.confirmed) {
        found.read = record.readRow(item.key, row, visibility);
        if (found.read != ReadResult::FOUND) return found;
        if (!item.txid.IsNull() && (row.tx.txid != item.txid || row.vout != item.vout)) {
            found.read = ReadResult::NOT_FOUND;
            return found;
        }
        SetConfirmed(found, row);
        return found;
    }
    opreturn::TxKey tx_key;
    found.read = record.findTransaction(item.txid, tx_key, visibility);
    if (found.read == ReadResult::FAILED) return found;
    if (found.read == ReadResult::FOUND) {
        // The row of the message's output, which the transaction's record names. Not there with the same snapshot:
        // removed meanwhile, which the export's last look at the removal counter finds.
        opreturn::TxView view;
        found.read = record.readTransaction(tx_key, 0, 0, view, visibility);
        if (found.read != ReadResult::FOUND) return found;
        if (item.vout >= view.vout.size() || !view.vout[item.vout].is_row) {
            found.read = ReadResult::NOT_FOUND;
            return found;
        }
        found.read = record.readRow({tx_key.height, view.vout[item.vout].row_n}, row, visibility);
        if (found.read != ReadResult::FOUND) return found;
        if (row.tx.txid != item.txid || row.vout != item.vout) {
            found.read = ReadResult::NOT_FOUND;
            return found;
        }
        SetConfirmed(found, row);
        return found;
    }
    if (!mempool) return found;
    for (const std::shared_ptr<const opreturn::MempoolEntry>& entry : mempool->entries) {
        if (entry->tx.txid != item.txid) continue;
        for (const opreturn::MempoolOutput& output : entry->outputs) {
            if (output.vout != item.vout) continue;
            found.read = ReadResult::FOUND;
            found.time = entry->first_seen;
            found.vout = output.vout;
            found.data_size = output.data_size;
            found.script_size = output.script_size;
            found.flags = output.flags;
            found.tx = entry->tx;
            found.head = output.script_prefix;
            return found;
        }
    }
    return found;
}

//! The whole script of a message Find found: its head, and the rest of a longer script.
ReadResult ReadScript(interfaces::OpReturnRecord& record, const opreturn::VisibilityRef& visibility, const Found& found,
                      const std::atomic<bool>& stop, std::vector<unsigned char>& script)
{
    script = found.head;
    if (found.script_size <= script.size()) return ReadResult::FOUND;
    // An unconfirmed one from the mempool: no answer in time fails the export as a failed read does, since the message
    // did not leave.
    if (!found.confirmed) return fext::ReadUnconfirmedScript(record, found.tx.txid, found.vout, found.script_size, stop, script);
    std::vector<unsigned char> rest;
    const ReadResult read{record.readScript(found.key, script.size(), found.script_size - script.size(), rest, visibility)};
    if (read != ReadResult::FOUND) return read;
    script.insert(script.end(), rest.begin(), rest.end());
    return script.size() == found.script_size ? ReadResult::FOUND : ReadResult::FAILED;
}

//! The line of the file of a message. Uses the chain's parameters (the payer's address): not after a stop.
std::string Line(const FextExportRequest& request, const Found& found, const std::vector<unsigned char>& script)
{
    const std::vector<unsigned char> data{opreturn::ParseOpReturn(script, opreturn::PARSE_DATA).data};
    std::vector<uint32_t> decoded;
    fext::DecodeUtf8(data, decoded);
    const QByteArray text{fext::MakeDisplayText(fext::DisplayMap(decoded, fext::DisplayMode::ONE_LINE), fext::EXPORT_TEXT_CODE_POINTS).text().toUtf8()};
    std::string payer;
    switch (found.tx.paid_by_kind) {
    case opreturn::PaidByKind::SCRIPT: {
        CTxDestination destination;
        payer = ExtractDestination(found.tx.paid_by, destination) && IsValidDestination(destination) ? EncodeDestination(destination) : request.payer_script;
        break;
    }
    case opreturn::PaidByKind::PENDING:
        payer = request.payer_pending;
        break;
    case opreturn::PaidByKind::UNAVAILABLE:
        payer = request.payer_unavailable;
        break;
    case opreturn::PaidByKind::COINBASE:
        payer = request.payer_coinbase;
        break;
    case opreturn::PaidByKind::HOGEX:
        payer = request.payer_hogex;
        break;
    }
    // The fee rate with a point, whatever the language: it is data for a program.
    const std::string fee_rate{found.tx.fee >= 0 && found.tx.vsize > 0 ? strprintf("%.1f", double(found.tx.fee) / found.tx.vsize) : std::string{}};
    const std::vector<std::string> fields{
        found.confirmed ? strprintf("%d", found.height) : request.unconfirmed,
        FormatISO8601DateTime(found.time),
        found.tx.txid.GetHex(),
        strprintf("%u", found.vout),
        payer,
        fee_rate,
        strprintf("%u", found.data_size),
        std::string(text.constData(), size_t(text.size())),
        HexStr(data),
    };
    std::string line;
    for (size_t i = 0; i < fields.size(); ++i) {
        if (i > 0) line += ',';
        line += fext::CsvField(fields[i]);
    }
    line += '\n';
    return line;
}

//! A label of the dialog: plain text, no link, not selectable.
QLabel* PlainLabel(QWidget* parent)
{
    QLabel* const label{new QLabel(parent)};
    label->setTextFormat(Qt::PlainText);
    label->setTextInteractionFlags(Qt::NoTextInteraction);
    label->setOpenExternalLinks(false);
    label->setWordWrap(true);
    return label;
}

} // namespace

namespace fext {

std::string CsvField(const std::string& utf8)
{
    std::vector<uint32_t> text;
    std::vector<uint32_t> offsets;
    DecodeUtf8(MakeUCharSpan(utf8), text, &offsets);
    // Whether the first character of text[from...] that is not white space (nor, with `quotes`, a quote) starts a
    // formula. Spreadsheets may drop white space before a formula; a reader that splits at semicolons also drops
    // the quotes of a quoted part, which may stand between a semicolon and a formula.
    const auto formula_from = [&](size_t from, bool quotes) {
        for (size_t i = from; i < text.size(); ++i) {
            if (unicode::GetProperties(text[i]).Has(unicode::WHITE_SPACE) || (quotes && text[i] == '"')) continue;
            return StartsFormula(text[i]);
        }
        return false;
    };
    // The byte offsets of the field's text before which an apostrophe goes, in order.
    std::vector<size_t> guards;
    // At the start of the field: where every reader starts a cell.
    if (!text.empty() && (text[0] == '\t' || text[0] == '\r' || text[0] == '\n' || formula_from(0, false))) guards.push_back(0);
    // Directly after each semicolon: where a reader whose separator is the semicolon (Excel in the many languages
    // whose list separator it is) starts a cell in the middle of a field. A semicolon is one byte.
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == ';' && formula_from(i + 1, true)) guards.push_back(size_t{offsets[i]} + 1);
    }
    std::string field{"\""};
    size_t next_guard{0};
    for (size_t i = 0; i < utf8.size(); ++i) {
        if (next_guard < guards.size() && guards[next_guard] == i) {
            field += '\'';
            ++next_guard;
        }
        if (utf8[i] == '"') field += '"';
        field += utf8[i];
    }
    field += '"';
    return field;
}

FextExportResult WriteExport(interfaces::OpReturnRecord& record, const FextExportRequest& request, const std::atomic<bool>& stop,
                             const std::function<bool()>& live, const std::function<void(const FextExportProgress&)>& progress)
{
    FextExportResult result;
    const auto stopped = [&] { return stop.load() || !live(); };
    const auto ended = [&](Outcome outcome) {
        result.outcome = outcome;
        return result;
    };
    // One operation: the unconfirmed list's snapshot first, the index's second (the order of the interface).
    const opreturn::MempoolSnapshotRef mempool{record.getMempoolSnapshot()};
    const opreturn::VisibilityRef visibility{record.getVisibility()};

    // 1. Every message's size, for the estimate of the file. Its first line: the byte order mark, the column names.
    std::string header{UTF8_BOM};
    for (size_t i = 0; i < request.columns.size(); ++i) header += (i > 0 ? "," : "") + CsvField(request.columns[i]);
    header += '\n';
    uint64_t estimate{header.size()};
    // The least the file holds: its first line and the hex of every message (two digits a byte).
    uint64_t least{header.size()};
    for (const FextExportItem& item : request.items) {
        if (stopped()) return ended(Outcome::STOPPED);
        const Found found{Find(record, mempool, visibility, item)};
        if (found.read == ReadResult::FAILED) return ended(Outcome::READ_FAILED);
        if (found.read == ReadResult::FOUND) {
            estimate = std::min(estimate + LineEstimate(found.data_size), request.max_bytes);
            least += 2 * uint64_t{found.data_size};
        }
    }
    // Over its limit whatever the texts: refused before anything is written. A file that only the texts take over it
    // stops where it reaches the limit.
    if (least > request.max_bytes) return ended(Outcome::TOO_LARGE);

    // 2. Room for it on the disk.
    const QString directory{QFileInfo(request.path).absolutePath()};
    const uint64_t available{request.free_space(directory)};
    if (available < estimate + EXPORT_DISK_MARGIN) {
        result.needed = estimate + EXPORT_DISK_MARGIN;
        result.available = available;
        return ended(Outcome::NO_SPACE);
    }

    // 3. The file, which replaces the chosen one only when it is complete: a QSaveFile that is not committed is
    // removed when it goes.
    QSaveFile file{request.path};
    if (!file.open(QIODevice::WriteOnly)) return ended(Outcome::FILE_ERROR);
    uint64_t written{0};
    uint64_t next_check{request.check_bytes};
    const auto write = [&](const std::string& bytes) {
        written += bytes.size();
        return file.write(bytes.data(), qint64(bytes.size())) == qint64(bytes.size());
    };
    if (!write(header)) return ended(Outcome::FILE_ERROR);
    FextExportProgress report;
    report.total = request.items.size();
    std::vector<unsigned char> script;
    for (const FextExportItem& item : request.items) {
        if (stopped()) return ended(Outcome::STOPPED);
        const Found found{Find(record, mempool, visibility, item)};
        ReadResult read{found.read};
        if (read == ReadResult::FOUND) read = ReadScript(record, visibility, found, stop, script);
        if (stopped()) return ended(Outcome::STOPPED);
        if (read == ReadResult::FAILED) return ended(Outcome::READ_FAILED);
        if (read == ReadResult::NOT_FOUND) {
            // In neither list any more (it left before the export's snapshots): not in the file, and counted.
            ++result.left;
        } else {
            const std::string line{Line(request, found, script)};
            if (written + line.size() > request.max_bytes) return ended(Outcome::TOO_LARGE);
            if (!write(line)) return ended(Outcome::FILE_ERROR);
            ++result.rows;
        }
        if (written >= next_check) {
            // The disk may fill while the export writes: what is still to come, and the margin, must fit.
            next_check = written + request.check_bytes;
            const uint64_t still{estimate > written ? estimate - written : 0};
            const uint64_t free{request.free_space(directory)};
            if (free < still + EXPORT_DISK_MARGIN) {
                result.needed = still + EXPORT_DISK_MARGIN;
                result.available = free;
                return ended(Outcome::NO_SPACE);
            }
        }
        ++report.written;
        if (report.written % PROGRESS_EVERY == 0) progress(report);
    }
    // After the last read: what was read is the state of the snapshots only if no row was removed meanwhile.
    if (record.getRemovals() != visibility->removals) return ended(Outcome::CHANGED);
    if (stopped()) return ended(Outcome::STOPPED);
    // flush() first: commit() does not say when the end of the file, still in a buffer, could not be written.
    if (!file.flush() || !file.commit()) return ended(Outcome::FILE_ERROR);
    progress(report);
    return ended(Outcome::SAVED);
}

} // namespace fext

FextExportDialog::FextExportDialog(std::shared_ptr<interfaces::OpReturnRecord> record, std::vector<FextExportItem> selected, size_t selected_total,
                                   std::vector<FextExportItem> all, size_t all_total, std::function<QString()> choose_file, QWidget* parent)
    : QDialog(parent), m_record(std::move(record)), m_selected(std::move(selected)), m_selected_total(selected_total), m_all(std::move(all)),
      m_all_total(all_total), m_choose_file(std::move(choose_file)), m_stop(std::make_shared<std::atomic<bool>>(false))
{
    qRegisterMetaType<FextExportProgressPtr>(PROGRESS_TYPE);
    qRegisterMetaType<FextExportResultPtr>(FINISHED_TYPE);
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowTitle(tr("Export FEXT messages"));
    setAccessibleName(tr("Export FEXT messages"));
    QVBoxLayout* const layout{new QVBoxLayout(this)};

    // The choice.
    // Two pages in the dialog's own layout, one hidden: so the height that the note's wrapped text needs for the
    // dialog's width reaches the dialog, which a QStackedWidget would keep from it (the note would be cut).
    QWidget* const choice{new QWidget(this)};
    m_choice_page = choice;
    QVBoxLayout* const choice_layout{new QVBoxLayout(choice)};
    m_selected_choice = new QRadioButton(choice);
    m_selected_choice->setText(tr("Selected messages (%1)").arg(fext::NumberText(int64_t(m_selected_total))));
    m_selected_choice->setAccessibleName(tr("Export the selected messages"));
    m_selected_choice->setEnabled(m_selected_total > 0);
    m_all_choice = new QRadioButton(choice);
    if (m_all_total > fext::EXPORT_MAX_ROWS) {
        // More than an export takes: the newest of them, and how many the list holds.
        m_all_choice->setText(tr("The newest %1 messages (the list holds %2)").arg(fext::NumberText(int64_t(fext::EXPORT_MAX_ROWS)), fext::NumberText(int64_t(m_all_total))));
        m_all_choice->setAccessibleName(tr("Export the newest messages the list holds"));
    } else {
        m_all_choice->setText(tr("All messages the list holds (%1)").arg(fext::NumberText(int64_t(m_all_total))));
        m_all_choice->setAccessibleName(tr("Export all messages the list holds"));
    }
    // A selection of more than one message is what the user most likely wants to export.
    if (m_selected_total > 1) {
        m_selected_choice->setChecked(true);
    } else {
        m_all_choice->setChecked(true);
    }
    QLabel* const note{PlainLabel(choice)};
    note->setText(tr("The file is a CSV file in UTF-8. Each message is a line: its block, time, transaction, output, payer, fee rate and size, "
                     "its text as the list shows it, and its bytes in hexadecimal. Where a spreadsheet could take the start of a cell "
                     "for a formula, an apostrophe is put before it: at the start of a field and after a semicolon. At most %1 messages "
                     "and %2.")
                      .arg(fext::NumberText(int64_t(fext::EXPORT_MAX_ROWS)), fext::SizeText(fext::EXPORT_MAX_BYTES)));
    m_refusal = PlainLabel(choice);
    m_refusal->hide();
    QDialogButtonBox* const choice_buttons{new QDialogButtonBox(choice)};
    m_export_button = choice_buttons->addButton(tr("Export…"), QDialogButtonBox::AcceptRole);
    m_export_button->setAccessibleName(tr("Choose the file and export"));
    QPushButton* const cancel{choice_buttons->addButton(QDialogButtonBox::Cancel)};
    cancel->setAccessibleName(tr("Cancel"));
    choice_layout->addWidget(m_selected_choice);
    choice_layout->addWidget(m_all_choice);
    choice_layout->addWidget(note);
    choice_layout->addWidget(m_refusal);
    choice_layout->addWidget(choice_buttons);
    layout->addWidget(choice);
    fext::SafeConnect(m_export_button, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { start(); });
    fext::SafeConnect(cancel, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { close(); });

    // The progress.
    QWidget* const running{new QWidget(this)};
    m_running_page = running;
    QVBoxLayout* const running_layout{new QVBoxLayout(running)};
    m_progress_text = PlainLabel(running);
    m_progress = new QProgressBar(running);
    m_progress->setAccessibleName(tr("Messages exported"));
    m_stop_button = new QPushButton(running);
    m_stop_button->setText(tr("Stop"));
    m_stop_button->setAccessibleName(tr("Stop the export"));
    // Not the default button: a second Enter (the first chose the file) must not stop the export.
    m_stop_button->setAutoDefault(false);
    m_stop_button->setDefault(false);
    running_layout->addWidget(m_progress_text);
    running_layout->addWidget(m_progress);
    running_layout->addWidget(m_stop_button, 0, Qt::AlignRight);
    layout->addWidget(running);
    running->hide();
    fext::SafeConnect(m_stop_button, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) {
        // The export stops at its next message, saves nothing and says so.
        m_stop->store(true);
        m_stop_button->setEnabled(false);
    });
    // The height its wrapped texts need at its width: what show() would choose, it chooses for a wider dialog than the
    // screen allows, and the note would be cut.
    const int width{fontMetrics().averageCharWidth() * DIALOG_WIDTH_CHARACTERS};
    resize(width, heightForWidth(width));
}

FextExportDialog::~FextExportDialog()
{
    // A dialog closed while its export runs stops it: nothing is saved.
    m_stop->store(true);
    if (m_reply) m_reply->clear();
    if (m_worker) m_worker->stop();
}

void FextExportDialog::abandon()
{
    m_abandoned = true;
    m_stop->store(true);
    if (m_reply) m_reply->clear();
    if (m_worker) m_worker->stop();
    close();
}

void FextExportDialog::start()
{
    const bool selected{m_selected_choice->isChecked()};
    // A selection of more than an export takes is refused; all the list holds is its newest EXPORT_MAX_ROWS.
    if (selected && m_selected_total > fext::EXPORT_MAX_ROWS) {
        m_refusal->setText(tr("These are %1 messages, more than an export takes (%2). Select fewer messages and export them.")
                               .arg(fext::NumberText(int64_t(m_selected_total)), fext::NumberText(int64_t(fext::EXPORT_MAX_ROWS))));
        m_refusal->show();
        return;
    }
    if (!m_record) return;
    const QString path{m_choose_file()};
    if (path.isEmpty()) return;
    m_path = path;
    FextExportRequest request;
    request.path = path;
    request.items = selected ? m_selected : m_all;
    for (const QString& column : {tr("Block"), tr("Time (UTC)"), tr("Transaction ID"), tr("Output"), tr("Paid by"), tr("Fee rate (atom/vB)"),
                                  tr("Size (bytes)"), tr("Text"), tr("Hex")}) {
        request.columns.push_back(column.toStdString());
    }
    request.unconfirmed = tr("unconfirmed").toStdString();
    request.payer_script = tr("script").toStdString();
    request.payer_pending = tr("looking up").toStdString();
    request.payer_unavailable = tr("not known").toStdString();
    request.payer_coinbase = tr("new coins (coinbase)").toStdString();
    request.payer_hogex = tr("MWEB peg-out").toStdString();
    request.free_space = m_free_space ? m_free_space : [](const QString& directory) { return uint64_t(std::max<qint64>(0, QStorageInfo(directory).bytesAvailable())); };

    m_progress->setRange(0, int(request.items.size()));
    m_progress->setValue(0);
    m_progress_text->setText(tr("Exporting %1 messages…").arg(fext::NumberText(int64_t(request.items.size()))));
    m_choice_page->hide();
    m_running_page->show();
    m_reply = std::make_shared<FextReply>(this);
    m_worker = std::make_shared<FextWorker>(m_record);
    const std::shared_ptr<FextReply> reply{m_reply};
    const std::shared_ptr<std::atomic<bool>> stopped{m_stop};
    m_worker->submit([reply, stopped, request](interfaces::OpReturnRecord& record, const std::atomic<bool>& stop) {
        const auto live = [&] { return reply->live() && !stopped->load(); };
        const auto progress = [&](const FextExportProgress& report) {
            reply->post(PROGRESS_METHOD, PROGRESS_TYPE, FextExportProgressPtr{std::make_shared<const FextExportProgress>(report)});
        };
        const FextExportResult result{fext::WriteExport(record, request, stop, live, progress)};
        if (!stop.load()) reply->post(FINISHED_METHOD, FINISHED_TYPE, FextExportResultPtr{std::make_shared<const FextExportResult>(result)});
    });
}

void FextExportDialog::onProgress(FextExportProgressPtr progress)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        m_progress->setValue(int(progress->written));
        m_progress_text->setText(tr("Exported %1 of %2 messages…").arg(fext::NumberText(int64_t(progress->written)), fext::NumberText(int64_t(progress->total))));
    });
}

void FextExportDialog::reject()
{
    fext::Guard(GuardPlace::PAGE, [&] {
        if (!stopWhileRunning()) QDialog::reject();
    });
}

void FextExportDialog::closeEvent(QCloseEvent* event)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        if (stopWhileRunning()) {
            event->ignore();
        } else {
            QDialog::closeEvent(event);
        }
    });
}

bool FextExportDialog::stopWhileRunning()
{
    if (!m_worker || m_ended || m_abandoned) return false;
    // As Stop. The export saves nothing; it may have just ended, saving, which its result then says: so the box
    // waits for the result, and the window waits hidden.
    m_stop->store(true);
    m_stop_button->setEnabled(false);
    hide();
    return true;
}

void FextExportDialog::onFinished(FextExportResultPtr result)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        m_ended = true;
        m_worker->stop();
        // A box of plain text above the page, which names only the file the user chose and the number of messages.
        if (QWidget* const page{parentWidget()}) fext::ShowNotice(page, outcomeText(*result));
        Q_EMIT exportEnded(*result);
        close();
    });
}

QString FextExportDialog::outcomeText(const FextExportResult& result) const
{
    const QString file{QDir::toNativeSeparators(m_path)};
    switch (result.outcome) {
    case Outcome::SAVED: {
        // Each count with its own singular. The file is %2 and the count of the messages left %3 in every form, so
        // that a translation keeps them apart.
        QString text{result.rows == 1 ? tr("Exported 1 message to %2.").arg(file) : tr("Exported %1 messages to %2.").arg(fext::NumberText(int64_t(result.rows)), file)};
        if (result.left == 1) {
            text += QLatin1Char(' ') + tr("1 more had left the chain or the mempool and is not in the file.");
        } else if (result.left > 1) {
            text += QLatin1Char(' ') + tr("%3 more had left the chain or the mempool and are not in the file.").arg(fext::NumberText(int64_t(result.left)));
        }
        return text;
    }
    case Outcome::STOPPED:
        return tr("Export stopped. Nothing was saved.");
    case Outcome::TOO_LARGE:
        return tr("The export stopped at its limit of %1. Nothing was saved. Export fewer messages.").arg(fext::SizeText(fext::EXPORT_MAX_BYTES));
    case Outcome::NO_SPACE:
        return tr("There is not enough free disk space for the export: it needs about %1, and %2 are free. Nothing was saved.")
            .arg(fext::SizeText(result.needed), fext::SizeText(result.available));
    case Outcome::CHANGED:
        // Blocks left the chain, or old blocks were removed for the size limit (or the record went off or was rebuilt).
        return tr("The messages changed while they were exported (blocks left the chain, or old blocks were removed). Nothing was saved. Export again.");
    case Outcome::READ_FAILED:
        return tr("The FEXT record could not be read. Nothing was saved. Export again later.");
    case Outcome::FILE_ERROR:
        return tr("The file could not be written. Nothing was saved.");
    }
    return {};
}
