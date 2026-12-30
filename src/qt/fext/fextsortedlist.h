// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTSORTEDLIST_H
#define BITCOIN_QT_FEXT_FEXTSORTEDLIST_H

#include <fext/query.h>
#include <interfaces/opreturn.h>
#include <opreturn/format.h>
#include <qt/fext/fextloader.h>
#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fextworker.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include <QAbstractTableModel>
#include <QMetaType>
#include <QString>

namespace fext {

//! What a sorted list is sorted by.
enum class SortKey : uint8_t {
    CHAIN,    //!< not sorted: the list of fextmessagemodel.h, oldest at the top, which follows new messages
    NEWEST,   //!< the newest message at the top
    PAID_BY,  //!< the payer's address
    SIZE,     //!< the bytes of the message
    FEE_RATE, //!< the fee rate of the message's transaction
    BURNED,   //!< the value of the message's output
};

//! An order of the list. Messages that are equal in it, and those whose payer or fee is not known (always after the
//! others), stand newest first.
struct SortOrder {
    SortKey key{SortKey::CHAIN};
    //! The largest first, or Z to A; CHAIN and NEWEST have one direction only, and it is false for them.
    bool descending{false};

    friend bool operator==(const SortOrder& a, const SortOrder& b) { return a.key == b.key && a.descending == b.descending; }
    friend bool operator!=(const SortOrder& a, const SortOrder& b) { return !(a == b); }
};

//! The most rows a sorted list holds: the first ones in its order. About 1 KiB each.
static constexpr size_t SORTED_ROWS{10000};
//! How often a read tells how far it is.
static constexpr std::chrono::milliseconds SORT_PROGRESS{200};

//! What a sorted list asks its thread to read.
struct SortRequest {
    uint64_t ticket{0};
    SortOrder order;
    RowFilter filter;
    size_t max_rows{SORTED_ROWS};
};

//! How far the read of a sorted list is.
struct SortProgress {
    uint64_t ticket{0};
    uint64_t read{0}; //!< the messages of the index decided so far
};

//! A row of a sorted list.
struct SortedRow {
    bool unconfirmed{false};
    opreturn::RowKey key; //!< a confirmed message's
    FextRowData data;
};

//! What the read of a sorted list made.
struct SortResult {
    SortRequest request;
    //! Rows were removed or could not be read again and again, so nothing below counts.
    bool failed{false};
    //! The rows, in the order asked for.
    std::vector<SortedRow> rows;
    //! The messages that pass the filter, among those the read decided.
    uint64_t found{0};
    //! The read decided every message the index shows; false for NEWEST, which ends with its last row.
    bool read_all{true};
    //! The index lacks a part of the history (not read yet, pruned, removed for the size limit).
    bool history_missing{false};
    //! As FextMessageModel::Progress says of a search, and the blocks whose rows could not be read.
    uint64_t searched_in_part{0};
    uint64_t unreadable{0};
    bool unconfirmed_partial{false};
    uint64_t failed_blocks{0};
    //! What the read saw first: the snapshot of the index (Visibility) and of the unconfirmed list.
    uint64_t generation{0};
    uint64_t removals{0};
    uint64_t mempool_epoch{0};
    uint64_t mempool_sequence{0};
};
using SortResultPtr = std::shared_ptr<const SortResult>;

/**
 * Reads a sorted list. It decides every message the index shows, newest first, and the unconfirmed ones before them,
 * as a search does (DecideRow), and keeps the first `max_rows` in the order asked for; then it reads those again for
 * their cells. It costs a read of the whole record without its scripts (with their first 4 KiB, or as much as a search
 * reads of them, while a rule looks at the text), and memory for the rows it keeps, never for the others. NEWEST ends
 * as soon as it has its rows.
 *
 * Consistent reads. It takes the snapshot of the unconfirmed list first and that of the index second, as the
 * loader does, and shows an unconfirmed message only while the index does not show its transaction. When rows
 * are removed while it reads (a block replaced, the oldest heights trimmed), it goes on from where it is with a new
 * snapshot: reading a long history again from the start could never end on a node that trims its record. So a row it
 * keeps may be gone at the end: the last read, with one snapshot of its own, takes each row only if its key still
 * names the same output, and is made again if rows were removed meanwhile.
 *
 * `cancel` is looked at between the reads and in the text search; once it is set the result is null. `progress` is
 * called about every SORT_PROGRESS with the messages decided so far. Runs on the list's own thread.
 */
SortResultPtr ReadSorted(interfaces::OpReturnRecord& record, const SortRequest& request, const std::atomic<bool>& cancel,
                         const std::function<void(uint64_t read)>& progress);

} // namespace fext

Q_DECLARE_METATYPE(fext::SortProgress)
Q_DECLARE_METATYPE(fext::SortResultPtr)

/**
 * The messages in an order the user chose, for the table of the FEXT tab: by size, fee rate, amount burned or payer,
 * or the newest first. The table shows this model in place of FextMessageModel while such an order is on.
 *
 * A sorted list stands still. It is one read of the history (ReadSorted) with the filter the list in chain order has,
 * and new messages do not move into it: a row under the pointer or under a screen reader stays where it is.
 * The model only notes that messages came or went since, and the line above the list says so and offers to read
 * again (fextsortbar.h). What the user hides goes at once, all the same, and what an Undo shows again comes back in its
 * place (setFilter).
 *
 * It holds at most SORTED_ROWS rows, all read: about 10 MiB. Its cells are drawn by FextMessageModel::cellOf, so
 * they look as they do in chain order; there are no gap rows and no failed rows.
 *
 * Threads. The model lives on the GUI thread. Its reads run on a worker of its own (fextworker.h), started
 * with the first one, so that a read of a long history holds up neither the list, nor the windows of a message,
 * nor an export. One read runs at a time: a new one, cancel() and stop() end the one before it at its next read.
 */
class FextSortedModel : public QAbstractTableModel, public FextRowSource
{
    Q_OBJECT

public:
    //! `cells` draws the cells and gives the headers; it must outlive the model.
    explicit FextSortedModel(const FextMessageModel* cells, QObject* parent = nullptr);
    ~FextSortedModel();

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    int columnCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex& index) const override;

    // FextRowSource
    int rowsShown() const override { return int(m_shown.size()); }
    const FextRowData* rowDataAt(int row) const override;
    FextItemKey itemKeyAt(int row) const override;
    std::vector<FextItemKey> messageItems(int first, int last, size_t limit, size_t& total, bool newest = false) const override;
    bool hidingRows() const override { return m_hiding_rows; }
    int rowAfterHidden(int row) const override;

    //! The index to read, from now on; the page keeps it until stop().
    void start(std::shared_ptr<interfaces::OpReturnRecord> record);
    //! Ends the read that is out, lets go of the index and empties the list.
    void stop();

    //! Reads the list in this order (not CHAIN) with this filter. The rows held stay until the new ones come.
    void sort(const fext::SortOrder& order, const fext::RowFilter& filter);
    //! Reads again, in the same order and with the same filter.
    void refresh();
    //! Ends the read that is out: the list stays as it is, in the order it has. Without rows that go with the filter it
    //! has now (a first read, a search that began), it is empty and in chain order again.
    void cancel();
    //! Empties the list and ends the read that is out: the list is in chain order again.
    void clear();
    /**
     * Shows the rows `filter` passes, in the order the list has. Rows it hides by their message, payer, text or fee rate
     * go at once, and those it shows again come back, where that needs no read: when it passes no message that the
     * filter the rows were read with hides. Otherwise the list is read again. Nothing in chain order.
     */
    void setFilter(const fext::RowFilter& filter);

    //! The order asked for: that of the read that is out, else that of the rows; CHAIN: the list is not sorted.
    fext::SortOrder order() const { return m_order; }
    //! The rows held, and the order they are in (CHAIN while none were read).
    fext::SortOrder shownOrder() const { return m_result ? m_result->request.order : fext::SortOrder{}; }

    //! Whether the rows' keys still name the messages they were read for: the index removed nothing since.
    bool keysHold() const { return m_result && m_record && m_record->getRemovals() == m_result->removals; }

    //! What the line above the list says.
    struct State {
        fext::SortOrder order;    //!< order()
        bool ready{false};        //!< rows were read: `shown` and what follows it describe them
        bool reading{false};      //!< a read is out
        uint64_t read{0};         //!< ... which has decided this many messages
        bool failed{false};       //!< the last read failed; without rows, it is made again with the index's next change
        uint64_t shown{0};        //!< the rows of the list
        uint64_t found{0};        //!< the messages of which these are the first
        bool read_all{true};      //!< SortResult::read_all
        bool history_missing{false};
        uint64_t searched_in_part{0};
        uint64_t unreadable{0};
        bool unconfirmed_partial{false};
        uint64_t failed_blocks{0};
        bool new_messages{false}; //!< messages arrived since the read
        bool changed{false};      //!< messages went, or got a payer or a fee, since the read
    };
    State state() const;

    //! A notification of the index, and of its unconfirmed list.
    void applyRecordChange(const opreturn::RecordChange& change);
    void applyMempoolChange();
    //! What the cells look like changed (the display unit, the font, the colours, the width of Paid by).
    void refreshCells();

    //! The most rows of the reads from now on (0: SORTED_ROWS). For tests.
    void setMaxRowsForTest(size_t rows) { m_max_rows = rows; }

Q_SIGNALS:
    //! What state() returns changed.
    void stateChanged();
    //! A read ended, and the list holds what it made (or failed, and holds what it held).
    void readFinished();

private Q_SLOTS:
    void onProgress(const fext::SortProgress& progress);
    void onResult(const fext::SortResultPtr& result);

private:
    //! Tells the read that is out to stop, and forgets it.
    void endRead();
    //! Shows the rows of `rows` (places in the result, sorted) in place of those shown, in one layout change.
    void showRows(std::vector<uint32_t> rows);
    //! Whether `filter` can be decided from what the rows hold (see setFilter).
    bool decidedFromRows(const fext::RowFilter& filter) const;
    std::vector<uint32_t> rowsPassing(const fext::RowFilter& filter) const;

    const FextMessageModel* const m_cells;
    std::shared_ptr<interfaces::OpReturnRecord> m_record;
    std::unique_ptr<FextWorker> m_worker;
    std::shared_ptr<FextReply> m_reply;

    fext::SortOrder m_order;
    fext::RowFilter m_filter;
    size_t m_max_rows{0};

    //! The read that is out: its number and its flag; no flag: none is out.
    uint64_t m_ticket{0};
    std::shared_ptr<std::atomic<bool>> m_cancel;
    uint64_t m_read{0};
    bool m_failed{false};

    //! What the last read made, and the places in it of the rows shown.
    fext::SortResultPtr m_result;
    std::vector<uint32_t> m_shown;
    //! While rows go (showRows): the places shown before, and which of them stay.
    bool m_hiding_rows{false};
    std::vector<bool> m_staying;

    //! The newest snapshots the index named when messages came, and when messages went, or older ones came. Kept
    //! while a read is out too: a read that began before such a snapshot lacks them (SortResult::generation).
    uint64_t m_added_generation{0};
    uint64_t m_changed_generation{0};
    //! What the unconfirmed list and the removal counter said since the read of `m_result`.
    bool m_new_unconfirmed{false};
    bool m_changed{false};
};

#endif // BITCOIN_QT_FEXT_FEXTSORTEDLIST_H
