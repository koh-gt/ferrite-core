// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTMESSAGEEXPORT_H
#define BITCOIN_QT_FEXT_FEXTMESSAGEEXPORT_H

#include <interfaces/opreturn.h>
#include <opreturn/format.h>
#include <uint256.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <QDialog>
#include <QMetaType>
#include <QString>

class FextReply;
class FextWorker;

QT_BEGIN_NAMESPACE
class QCloseEvent;
class QLabel;
class QProgressBar;
class QPushButton;
class QRadioButton;
QT_END_NAMESPACE

/**
 * The export of the FEXT tab's messages to a CSV file the user chooses: the selected messages, or all that the list
 * holds, in the list's order.
 *
 * The file. UTF-8, with a byte order mark at its start (UTF8_BOM); then a line of column names and a line per
 * message, each ended by a line feed. The columns: Block ("unconfirmed" for an unconfirmed message), Time (UTC) in
 * ISO 8601, Transaction ID, Output, Paid by, Fee rate (atom/vB), Size (bytes), Text and Hex. Text is the message as
 * the list shows it, on one line (line breaks as U+21B5), at most EXPORT_TEXT_CODE_POINTS characters; Hex is all of
 * the message's bytes in lowercase hexadecimal. Every field is quoted, with its quotes doubled. Where a spreadsheet
 * could take the start of a cell for a formula, an apostrophe is put before it: at the start of a field and after a
 * semicolon (CsvField). Nothing of a message is ever part of the file's name or path.
 *
 * Bounds. At most EXPORT_MAX_ROWS messages and EXPORT_MAX_BYTES in all. Before it writes, the export reads every
 * message's size: messages whose hex alone (twice their bytes) is over EXPORT_MAX_BYTES are refused at once, and the
 * disk of the file must have room for an estimate of the file (the hex, and the text, at most EXPORT_MAX_BYTES) and
 * EXPORT_DISK_MARGIN more; it checks again every EXPORT_DISK_CHECK_BYTES written. At either limit, when the disk is
 * short, when the user stops it, when the index removes rows while it reads, or when the file cannot be written, it
 * stops and nothing is saved: it writes into a QSaveFile, which replaces the chosen file only when the export is
 * complete.
 *
 * Threads. The export runs on a worker of its own (fextworker.h), with one snapshot of the unconfirmed list and one
 * of the index, so the list and the windows go on while it runs; the GUI thread only shows its progress. It reads
 * each message twice (its size, then its bytes): about 2 x 100,000 reads of a row at most, and for an unconfirmed
 * message a look-up in the index each time, with two reads more when a block holds it now. Memory: one message at a
 * time, and 48 bytes per message of each list it is given (FextExportItem).
 */
namespace fext {
//! The most messages an export writes.
static constexpr size_t EXPORT_MAX_ROWS{100000};
//! The most bytes an export writes. 100,000 messages of 2 MiB of hex each would be far too many.
static constexpr uint64_t EXPORT_MAX_BYTES{uint64_t{256} << 20};
//! The free space an export leaves on the disk of its file.
static constexpr uint64_t EXPORT_DISK_MARGIN{uint64_t{64} << 20};
//! The bytes written between two checks of the free space.
static constexpr uint64_t EXPORT_DISK_CHECK_BYTES{uint64_t{16} << 20};
//! The characters of a message's text a line of the file holds.
static constexpr size_t EXPORT_TEXT_CODE_POINTS{65536};
//! The file's first bytes: the byte order mark (U+FEFF) in UTF-8. A spreadsheet that finds it reads the file as
//! UTF-8; without it, many read a CSV file in the encoding of the user's system. The quotes and apostrophes that
//! CsvField() writes are what a reader finds only when it reads the file as UTF-8: read in another encoding, the
//! bytes of a message can make other characters, and a field can end where a message says.
static constexpr const char* UTF8_BOM{"\xef\xbb\xbf"};

/**
 * A field of the file: quoted, every quote doubled. `utf8` is the field's text in UTF-8.
 *
 * The formula rule. Where a spreadsheet could take the start of a cell for a formula, an apostrophe is put before
 * it: at the start of a field and after a semicolon. The formula characters are =, +, - and @ and their full-width
 * forms (U+FF1D, U+FF0B, U+FF0D, U+FF20).
 * - At the start of a field, where every reader starts a cell: the apostrophe is the field's first character when
 *   the field starts with a tab, a carriage return or a line feed, or when its first character other than white
 *   space is a formula character.
 * - After a semicolon: a reader whose separator is the semicolon (Excel in the many languages whose list separator
 *   it is) reads a quoted field up to its closing quote, appends what follows up to the next semicolon, and starts
 *   a new cell there, also in the middle of a field. So an apostrophe directly follows every semicolon of a field
 *   whose next character other than white space and the quote is a formula character.
 * The field's text changes only by these apostrophes: "x;=1+1" is written "x;'=1+1", and ";-)" ";'-)".
 */
std::string CsvField(const std::string& utf8);
} // namespace fext

//! A message to export: a confirmed one by its row's key, an unconfirmed one by its transaction and output.
struct FextExportItem {
    bool confirmed{false};
    opreturn::RowKey key;
    //! Unconfirmed: the message. Confirmed: the transaction and output the list read at the key, or a null txid when
    //! it had not read the row; the export writes the row at the key only when it is that message (blocks can be
    //! replaced between the list's last refresh and the export).
    uint256 txid;
    uint32_t vout{0};
};

//! What an export writes, and where.
struct FextExportRequest {
    QString path;
    std::vector<FextExportItem> items;
    //! The program's own texts the file holds, in UTF-8: the column names and the words of Block and Paid by.
    std::vector<std::string> columns;
    std::string unconfirmed;
    std::string payer_script;
    std::string payer_pending;
    std::string payer_unavailable;
    std::string payer_coinbase;
    std::string payer_hogex;
    //! The bytes free on the disk of a directory; tests give their own.
    std::function<uint64_t(const QString& directory)> free_space;
    //! The limit of the file and the bytes between two checks of the free space; tests give smaller ones.
    uint64_t max_bytes{fext::EXPORT_MAX_BYTES};
    uint64_t check_bytes{fext::EXPORT_DISK_CHECK_BYTES};
};

//! How far an export is.
struct FextExportProgress {
    size_t written{0};
    size_t total{0};
};

//! How an export ended.
struct FextExportResult {
    enum class Outcome : uint8_t {
        SAVED,      //!< the file holds every message that could be read
        STOPPED,    //!< the user stopped it
        TOO_LARGE,  //!< it would have been larger than its limit, EXPORT_MAX_BYTES
        NO_SPACE,   //!< the disk had too little room
        CHANGED,    //!< the index removed rows while the export read them
        READ_FAILED, //!< a read of the index's files failed
        FILE_ERROR, //!< the file could not be written
    };
    Outcome outcome{Outcome::FILE_ERROR};
    size_t rows{0};        //!< SAVED: the messages written
    size_t left{0};        //!< SAVED: messages that were no longer in either list, and are not in the file
    uint64_t needed{0};    //!< NO_SPACE: the room the export needed, its margin included
    uint64_t available{0}; //!< NO_SPACE: the room the disk had
};

using FextExportProgressPtr = std::shared_ptr<const FextExportProgress>;
using FextExportResultPtr = std::shared_ptr<const FextExportResult>;
Q_DECLARE_METATYPE(FextExportProgressPtr)
Q_DECLARE_METATYPE(FextExportResultPtr)

namespace fext {
/**
 * Writes the export (see the top of this file), reporting its progress through `progress` now and then, and stops
 * when `stop` is set or `live()` turns false. Runs on a worker thread.
 */
FextExportResult WriteExport(interfaces::OpReturnRecord& record, const FextExportRequest& request, const std::atomic<bool>& stop,
                             const std::function<bool()>& live, const std::function<void(const FextExportProgress&)>& progress);
} // namespace fext

/**
 * The dialog of an export: the choice between the selected messages and all that the list holds (with their
 * numbers), then the progress with Stop. When the export ends it closes, and the page shows how it ended in a box of
 * plain text that names only the file the user chose and the number of messages. Escape or closing the window while
 * the export runs is Stop: the window goes at once, the export saves nothing, and the box says so when it has ended
 * (until then the dialog stays, hidden, to hear how it ended). Stop is not the default button: Enter never stops an
 * export. Not modal to the program: the list goes on while an export runs. GUI thread only.
 */
class FextExportDialog : public QDialog
{
    Q_OBJECT

public:
    /**
     * `selected` are the selected messages (at most EXPORT_MAX_ROWS + 1: one more says that there are too many, and
     * the export refuses them), `all` the newest EXPORT_MAX_ROWS messages the list holds at most, which it offers
     * when the list holds more (`all_total`). `choose_file` asks the user for the file, an empty text when the user
     * cancels.
     */
    FextExportDialog(std::shared_ptr<interfaces::OpReturnRecord> record, std::vector<FextExportItem> selected, size_t selected_total,
                     std::vector<FextExportItem> all, size_t all_total, std::function<QString()> choose_file, QWidget* parent);
    ~FextExportDialog();

    //! Stops the export without a word and closes: the page lets go of the index (the program quits). Nothing is saved.
    void abandon();
    //! The free space the export sees, for tests; by default QStorageInfo's.
    void setFreeSpaceForTest(std::function<uint64_t(const QString& directory)> free_space) { m_free_space = std::move(free_space); }
    //! For tests: whether an export runs, and the "Export…" and "Stop" buttons.
    bool running() const { return bool(m_worker); }
    QPushButton* exportButton() const { return m_export_button; }
    QPushButton* stopButton() const { return m_stop_button; }

Q_SIGNALS:
    //! The export ended, and the page shows how; the dialog closes itself after this.
    void exportEnded(const FextExportResult& result);

public:
    //! Escape: Stop while the export runs.
    void reject() override;

protected:
    //! Closing the window: Stop while the export runs.
    void closeEvent(QCloseEvent* event) override;

public Q_SLOTS:
    // Queued calls from the export's worker (FextReply), by these names.
    void onProgress(FextExportProgressPtr progress);
    void onFinished(FextExportResultPtr result);

private:
    void start();
    //! Escape, or closing the window, while the export runs: Stop, and the window hides until the export has ended.
    //! Whether it did so.
    bool stopWhileRunning();
    //! The text of the box that says how the export ended.
    QString outcomeText(const FextExportResult& result) const;

    std::shared_ptr<interfaces::OpReturnRecord> m_record;
    std::vector<FextExportItem> m_selected;
    size_t m_selected_total;
    std::vector<FextExportItem> m_all;
    size_t m_all_total;
    std::function<QString()> m_choose_file;
    std::function<uint64_t(const QString& directory)> m_free_space;
    QString m_path;
    std::shared_ptr<FextWorker> m_worker;
    std::shared_ptr<FextReply> m_reply;
    //! Set by Stop: the export stops at its next message, and says so.
    std::shared_ptr<std::atomic<bool>> m_stop;
    //! The export has ended (its result came), or abandon() let it go without a word.
    bool m_ended{false};
    bool m_abandoned{false};

    //! The choice, then the progress: one of the two is shown.
    QWidget* m_choice_page;
    QWidget* m_running_page;
    QRadioButton* m_selected_choice;
    QRadioButton* m_all_choice;
    QLabel* m_refusal;
    QPushButton* m_export_button;
    QLabel* m_progress_text;
    QProgressBar* m_progress;
    QPushButton* m_stop_button;
};

#endif // BITCOIN_QT_FEXT_FEXTMESSAGEEXPORT_H
