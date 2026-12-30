// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTLOADER_H
#define BITCOIN_QT_FEXT_FEXTLOADER_H

#include <amount.h>
#include <fext/query.h>
#include <interfaces/opreturn.h>
#include <opreturn/coverage.h>
#include <opreturn/format.h>
#include <qt/fext/displaytext.h>
#include <sync.h>
#include <threadsafety.h>
#include <uint256.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include <QMetaType>
#include <QString>

QT_BEGIN_NAMESPACE
class QObject;
QT_END_NAMESPACE

/**
 * The FEXT tab's loader: the one thread that reads the OP_RETURN index for the tab, and the messages it exchanges
 * with the page.
 *
 * Threads. The GUI thread never reads the index: a read may wait for the disk, and the GUI must never wait. So the
 * page's model (fextmessagemodel.h) describes what it needs as an FextJob and hands it to submit(); the loader
 * thread ("fext-loader") runs the jobs one at a time, most urgent first, and hands each FextJobResult back through
 * an FextRelay, which posts it to the page as a queued call on the GUI thread. The loader calls only the reader
 * interface of the index (interfaces::OpReturnRecord) and fext::Scan, which take no node lock.
 *
 *   GUI thread                          loader thread                    the index
 *   model --submit(job)--> queue ------> one job at a time ---------------> getVisibility, readRows, readRow, ...
 *   page <--onLoaderResult(result)-- relay <--post(result)--
 *
 * Consistent reads. Every job is one operation: it takes one snapshot of what the index shows (getVisibility),
 * makes every read with it, and after its last read compares the index's removal counter with the snapshot's. If
 * rows were removed meanwhile, it throws everything it read away and starts again with a new snapshot; after
 * STALE_TRIES such tries in a row it gives up (FextJobResult::gave_up), and the model asks again at the index's
 * next notification. The model makes the same comparison again when the result arrives, because the index may
 * have removed rows while the result was on its way. A read that fails is not an error of the program: the job
 * reports it (FextRowData::Read::FAILED for a row, `failed` for a job), the index counts it and reads the same key
 * again itself.
 *
 * The newest end. After every notification of the index or of its unconfirmed list the model asks for one REFRESH
 * job, which brings the whole window up to the index's current snapshot and builds the newest end of the list
 * from one look at the two lists: it takes the snapshot of the unconfirmed list first and the snapshot of the
 * index second; reads again the heights the index removed and the heights of the window's gap rows that the index
 * shows now; reads the rows after the window's newest one; and shows an unconfirmed transaction only while the
 * index does not hold it (findTransaction). The index lets a transaction leave the unconfirmed list only after it
 * shows its block, so a message mined meanwhile is in the confirmed rows, in the unconfirmed list, or in both; the
 * look-up keeps it from showing twice.
 *
 * Slices. A job that grows the window (OLDER, NEWER, and a REFRESH that reads a new window) reads for one slice of
 * fext::SCAN_SLICE at most, and then returns what it found and where it stopped, also when it found nothing: a
 * search for a rare text goes through the history slice by slice, the model asks for the next slice while the
 * screen needs more rows, and the cells of the screen (ROWS jobs, more urgent) are read between two slices. A new
 * search starts a new epoch, which stops the job of the old one at its next read (setEpoch). Every job and every
 * slice is one operation of the index (below). A CHECK decides again, for one slice, rows the list shows, when its
 * filter has come to hide more (a hide, a mute, a stricter rule): the rows it hides now leave the list where they are,
 * without the list being read anew.
 *
 * Lifetime. The page owns the loader (this handle), and the loader thread owns what it works with (the queue, the
 * relay, the record) through a shared state of its own. stop() withdraws the queued jobs, asks the running one to
 * stop at its next read, lets go of the loader's reference to the index and leaves the thread to end by itself:
 * the GUI thread never waits for it. The thread holds the index by a shared pointer of its own while a job runs,
 * so a read in flight never outlives the index; after that job it ends. The page clears the relay before it stops
 * the loader, so a result made after that reaches nobody.
 */

//! What the loader made of one row for the list: the facts the list shows, and the message as display text.
struct FextRowData {
    enum class Read : uint8_t {
        LOADED,    //!< the row was read
        NOT_FOUND, //!< the snapshot the job read with no longer shows the row: it was removed
        FAILED,    //!< a read of the index's files failed
    };
    Read read{Read::LOADED};
    int32_t height{-1};  //!< the block's height; -1 for an unconfirmed message
    int64_t time{0};     //!< the block's time, or when this node first saw the transaction; seconds since 1970
    uint256 txid;
    uint32_t vout{0};
    uint16_t flags{0};      //!< opreturn::RowFlag bits of the whole script
    uint32_t data_size{0};  //!< the bytes of the message
    CAmount value{0};       //!< the value of the OP_RETURN output, burned with it
    CAmount fee{-1};        //!< the transaction's fee; -1 while not known
    uint32_t vsize{0};      //!< the transaction's virtual size
    opreturn::PaidByKind paid_by_kind{opreturn::PaidByKind::PENDING};
    //! The address of the coin the transaction's first input spends, for PaidByKind::SCRIPT; empty when that
    //! script has no address.
    QString paid_by_address;
    uint32_t inputs{0};     //!< the transaction's inputs
    bool confirming{false}; //!< an unconfirmed transaction that a block holds, which the index has not written yet
    //! The message on one line, at most PREVIEW_CODE_POINTS code points, cut at a cluster boundary.
    fext::DisplayText preview;
    //! The message holds more than the preview: it was cut, or only the head of a long script was read.
    bool preview_cut{false};
    //! The message shows nothing a reader can see (fext::IsBlank); `spaces` is the number of its white spaces.
    bool blank{false};
    size_t spaces{0};
    //! Only the head of a longer script was read, and it shows nothing a reader can see; `head_bytes` is the
    //! message's bytes in it. Nothing is said of the rest.
    bool blank_head{false};
    uint32_t head_bytes{0};
    //! The hash the message's text is hidden by (fext::TextHash of the data in the script's head, under the key of
    //! the filter's lists); none for a text with nothing visible, or without lists.
    bool has_text_hash{false};
    uint64_t text_hash{0};
    //! The payer's script, when it has an address (at most fext::MAX_MUTED_SCRIPT_BYTES): what muting the payer
    //! keeps. Empty otherwise.
    CScript payer_script;
};

//! What the model asks the loader to do.
struct FextJob {
    enum class Kind : uint8_t {
        ROWS,    //!< read the rows of `keys` for the cells of the list
        REFRESH, //!< bring the window up to the index's current snapshot, and read its newest end
        OLDER,   //!< read the keys of older rows, before `older_pos`
        NEWER,   //!< read the keys of newer rows, after `newer_pos`, in a window that does not reach the newest end
        FIND,    //!< find where a jump of the search goes: a transaction, a block or a date (`find`)
        CHECK,   //!< decide again, under the filter, rows of `keys` that the list shows: the filter hides more now
    };
    Kind kind{Kind::ROWS};
    //! The model's number for the request, returned with the result.
    uint64_t ticket{0};
    //! The model's window epoch: a job of an earlier epoch is answered at once, without reading, and a job that runs
    //! when the model starts a new epoch stops at its next read (FextLoader::setEpoch).
    uint64_t epoch{0};
    //! The model's count of the index's ROWS_UPDATED notifications when it asked (FextJobResult::rows may be older).
    uint64_t update_count{0};
    //! Which rows the list shows: the same for every job of one epoch (a search or a change of the rules starts a
    //! new epoch).
    fext::RowFilter filter;

    //! FIND: what to find.
    struct Find {
        enum class What : uint8_t {
            TRANSACTION, //!< the first row of the transaction `txid` that the list shows, or its unconfirmed rows
            HEIGHT,      //!< the position before the rows of block `height`
            TIME,        //!< the first block with messages whose time is at least `time` (seconds since 1970)
        };
        What what{What::TRANSACTION};
        uint256 txid;
        int32_t height{0};
        int64_t time{0};
    };
    Find find;

    //! ROWS: the keys, at most ROWS_PER_JOB. CHECK: the keys to decide, in the order to decide them, at most
    //! fext::CHECK_KEYS.
    std::vector<opreturn::RowKey> keys;

    //! REFRESH: the window is new, so the newest rows are read newest first from the index's newest row; nothing
    //! else of this block applies.
    bool from_newest{false};
    //! REFRESH: the window reaches the newest end: the rows after `newer_pos` are read, and the unconfirmed rows.
    bool read_newest{false};
    //! REFRESH, NEWER: the window's newest read position, after which the newest end continues.
    opreturn::RowKey newer_pos;
    //! REFRESH: the index's removal counter the window last dropped its keys for.
    uint64_t handled_removals{0};
    //! REFRESH: heights to drop and read again (those the index removed rows of, and those of rows to read again),
    //! cut to the window's heights.
    std::vector<opreturn::HeightRange> removed;
    //! REFRESH: the heights of the window's gap rows: those the snapshot shows now are read.
    std::vector<opreturn::HeightRange> gap_rows;
    //! REFRESH: the window's newest heights with rows and the hashes of their blocks, newest first (at most
    //! BLOCK_HASHES): when the removal counter is new, they say from where the window must be read again.
    std::vector<std::pair<int32_t, uint256>> block_hashes;

    //! OLDER: the window's oldest read position, before which the older rows are read. REFRESH: the same, or
    //! ROW_KEY_BEFORE_ALL when the window reaches the oldest end: from where the whole window is read again.
    opreturn::RowKey older_pos;
};

//! What a job found. Immutable once posted; the page and the model only read it.
struct FextJobResult {
    FextJob::Kind kind{FextJob::Kind::ROWS};
    uint64_t ticket{0};
    uint64_t epoch{0};
    uint64_t update_count{0};
    //! The job was of an earlier window epoch and read nothing.
    bool skipped{false};
    //! The table of texts met for "Hide repeated texts" was full and left a text untracked since it was last cleared
    //! (fext::MetTexts::Untracked): copies of such texts show. The loader's state after the job, whatever its kind.
    bool repeats_untracked{false};
    //! The snapshot every read of the job used.
    opreturn::VisibilityRef visibility;
    //! Rows were removed while each of STALE_TRIES tries read: nothing below counts.
    bool gave_up{false};
    //! A read of rows failed where the job could not step past it, or the job was cancelled. A REFRESH that
    //! failed brings no keys (its removals and dropped keys are applied); an OLDER or NEWER holds the keys read
    //! before the failure.
    bool failed{false};
    //! REFRESH, OLDER, NEWER: heights whose rows could not be read; the job read on past each. The list shows a
    //! row for each that says so.
    std::vector<int32_t> failed_heights;
    //! REFRESH: the snapshot of the unconfirmed list the job took (0 and 0 while the list is off): with the
    //! snapshot's generation, the order in which results are applied.
    uint64_t mempool_epoch{0};
    uint64_t mempool_sequence{0};
    //! REFRESH: the removal counter was new: every key of the window after `reread_from` is replaced by the
    //! keys the job found there.
    bool reread{false};
    opreturn::RowKey reread_from;
    //! REFRESH, NEWER: the hashes of the blocks of the newest heights with rows among those the job read (whatever the
    //! filter shows), newest first.
    std::vector<std::pair<int32_t, uint256>> block_hashes;

    //! The job's own inputs, so that the model applies the result to what it asked for.
    bool from_newest{false};
    bool read_newest{false};
    std::vector<opreturn::HeightRange> removed;
    //! OLDER: older_pos; NEWER: newer_pos; REFRESH: the position the newest end was read from.
    opreturn::RowKey from;

    //! ROWS: the keys asked for. REFRESH, OLDER, NEWER: the keys of the rows the list shows that the job found, in chain
    //! order (oldest first). CHECK: the keys of the rows the filter hides now, in the order decided.
    std::vector<opreturn::RowKey> keys;
    //! CHECK: how many of the job's keys it decided, in their order: the slice may end before the last.
    size_t checked{0};
    //! Where the next read continues, and whether no visible row is left in that direction: the older direction
    //! for OLDER and for a REFRESH read newest first, the newer direction for NEWER and any other REFRESH.
    opreturn::RowKey next;
    bool end{false};
    //! OLDER, NEWER and a REFRESH read newest first: the block time of the row at `next` (0 when the job decided
    //! none), for the search's progress.
    int64_t next_time{0};
    //! REFRESH, OLDER, NEWER and CHECK: partial and failed script reads, including rechecks of earlier rows.
    uint64_t searched_in_part{0};
    uint64_t unreadable{0};

    //! FIND: what the job found. `anchor` is the position the list jumps to: the row of the transaction, or the
    //! first position of the block.
    enum class Found : uint8_t {
        NONE,        //!< no visible block or transaction matches
        ROW,         //!< `anchor` is a row of the transaction that the list shows
        POSITION,    //!< `anchor` is the first position of a block the snapshot shows
        UNCONFIRMED, //!< the transaction is in the list of unconfirmed outputs, and the list shows a row of it
        HIDDEN,      //!< the transaction's messages are there, but the list's rules hide every one of them
        BEYOND_TIP,  //!< the block is above the newest block the index shows
    };
    Found found{Found::NONE};
    opreturn::RowKey anchor;
    //! FIND of a block or a date: the height found.
    int32_t found_height{-1};
    //! ROWS: each key's row. REFRESH: the rows of the newest keys it read (at most NEWEST_ROWS_READ).
    std::vector<std::pair<opreturn::RowKey, FextRowData>> rows;
    //! REFRESH: the job read up to the newest row, so `unconfirmed` is the list of unconfirmed rows to show (empty
    //! while the unconfirmed list is off).
    bool reached_newest{false};
    std::vector<FextRowData> unconfirmed;
    bool unconfirmed_partial{false}; //!< The filter had only the head of a long unconfirmed script to check.
};

using FextJobResultPtr = std::shared_ptr<const FextJobResult>;
Q_DECLARE_METATYPE(FextJobResultPtr)
Q_DECLARE_METATYPE(opreturn::RecordChange)

namespace fext {
//! The rows a ROWS job reads at most: a page of the list.
static constexpr size_t ROWS_PER_JOB{256};
//! The keys a CHECK job is given at most; one slice of fext::SCAN_SLICE decides them, or as many as it reaches.
static constexpr size_t CHECK_KEYS{4096};
//! The keys a job that grows the list at one of its ends finds at most (fext::Scan's own limit; one slice of a
//! scan).
static constexpr size_t GROW_KEYS{SCAN_MAX_FOUND};
//! The newest rows whose cells a REFRESH job reads with their keys, so that new messages at the bottom show at
//! once, without a placeholder: about four screens.
static constexpr size_t NEWEST_ROWS_READ{256};
//! The newest heights with rows of the window's range (whatever the filter shows) whose block hashes the model keeps,
//! to find the newest block that still stands after a removal without a range: a removal deeper than this many
//! heights with messages makes the whole window be read again.
static constexpr size_t BLOCK_HASHES{128};
//! The heights a job reads, one at a time, to find the height whose rows could not be read.
static constexpr int FAILED_PROBES{64};
//! The heights whose rows could not be read that one job steps past; at one more it stops as failed.
static constexpr int FAILED_HEIGHTS_PER_JOB{16};
//! The tries of one job while rows are removed under it, before it waits for the index's next notification.
static constexpr int STALE_TRIES{3};
//! The code points of a message the list shows on its line (longer ones are cut and marked).
static constexpr size_t PREVIEW_CODE_POINTS{200};

//! Registers the types that cross from the loader and the index to the GUI thread. Any thread; may run often.
void RegisterLoaderMetaTypes();

// What the loader's jobs are made of, for the other thread that reads the list's rows (fextsortedlist.h). Any thread.

/**
 * The row the list shows of what a read returned. It encodes the payer's address with the node's chain parameters,
 * so a loader that was stopped must not call it any more (the program may be ending): every read is followed by a
 * test of the stop flag before its row is made.
 */
FextRowData RowData(const opreturn::RowView& row, const RowFilter& filter);

//! The rows an unconfirmed transaction shows.
struct UnconfirmedMatches {
    std::vector<FextRowData> shown;
    bool partial{false}; //!< The snapshot holds less than the search would need to check every output in full.
};
/**
 * The rows an unconfirmed transaction shows: those of its outputs that pass the filter, in output order. The list
 * keeps the head of each script (at most SCRIPT_HEAD_SIZE bytes), and that is what the rules that read a message's
 * text read: a longer message is searched in part. A search that is cancelled counts as no match; the job is then
 * stopping. `met`: the texts met, for repeated texts.
 */
UnconfirmedMatches UnconfirmedRows(const opreturn::MempoolEntry& entry, const RowFilter& filter, const std::atomic<bool>& cancel, MetTexts* met);

//! What FindFailedHeight found.
enum class Probe : uint8_t { FOUND, TRANSIENT, UNKNOWN };
/**
 * A read of rows failed somewhere after `from` (before it, for an older read). Finds the height whose rows could
 * not be read by reading the heights that read meets first, one height at a time, at most FAILED_PROBES heights:
 * FOUND with the height when a read fails again; TRANSIENT when rows read fine where the read had failed (the index
 * has read them again itself, or the failure is gone); UNKNOWN otherwise. Costs at most FAILED_PROBES reads of a
 * height's rows.
 */
Probe FindFailedHeight(interfaces::OpReturnRecord& record, const opreturn::VisibilityRef& visibility, opreturn::RowKey from, bool older,
                       opreturn::HeightRange heights, const std::atomic<bool>& cancel, int32_t& failed);
} // namespace fext

/**
 * Posts calls from other threads to the page, until the page clears it. The index's notifications and the loader's
 * results come on threads of their own and must never touch a widget, and the page can go at any time; the relay
 * is the one object they hold (by shared pointer), and it reaches the page only while the page lives.
 *
 * Any thread may post; clear() is the page's, on the GUI thread, before it goes. A post holds the relay's mutex
 * only while Qt queues the call, which never waits for the GUI thread.
 */
class FextRelay
{
public:
    explicit FextRelay(QObject* target) : m_target(target) {}

    //! After it returns, no call reaches the target. GUI thread.
    void clear();

    //! Queues target->onRecordChanged(change) on the GUI thread; false once cleared. Any thread.
    bool postRecordChange(const opreturn::RecordChange& change);
    //! Queues target->onMempoolChanged(); false once cleared. Any thread.
    bool postMempoolChange();
    //! Queues target->onLoaderResult(result); false once cleared. Any thread.
    bool postResult(const FextJobResultPtr& result);

private:
    Mutex m_mutex;
    QObject* m_target GUARDED_BY(m_mutex);
};

/**
 * The handle of the loader thread. See the top of this file.
 *
 * submit(), setEpoch() and stop() are for the GUI thread. The queue holds at most the few jobs the model keeps
 * asked at a time: a ROWS job per page of rows it misses, one job that changes the window (REFRESH, OLDER or
 * NEWER), a FIND and a CHECK.
 */
class FextLoader
{
public:
    //! Starts the thread, which holds `record` until stop() (and, while a job runs, a little longer).
    FextLoader(std::shared_ptr<interfaces::OpReturnRecord> record, std::shared_ptr<FextRelay> relay);
    //! stop().
    ~FextLoader();
    FextLoader(const FextLoader&) = delete;
    FextLoader& operator=(const FextLoader&) = delete;

    //! Queues a job. Its result is posted through the relay, unless the loader stops first. GUI thread.
    void submit(FextJob job);
    //! Jobs of an earlier epoch are answered at once, as skipped, without reading; a job of an earlier epoch that
    //! runs stops at its next read, or within CANCEL_INTERVAL code points of a text search. GUI thread.
    void setEpoch(uint64_t epoch);
    //! Withdraws the queued jobs, asks the running one to stop at its next read and lets the thread end by itself,
    //! without waiting for it. Idempotent. GUI thread.
    void stop();

    //! The loader threads of the process that have not ended yet.
    static size_t RunningThreads();
    /**
     * Waits until no loader thread runs, at most `limit`; whether none runs. For the end of the program, after the
     * GUI has gone (main.cpp): never while the GUI is live, which never waits for the loader.
     */
    static bool WaitForThreads(std::chrono::milliseconds limit);
    //! The rows every loader of the process has made of what it read. For tests (a stopped loader makes none).
    static uint64_t RowsMade();

    struct Shared;

private:
    std::shared_ptr<Shared> m_shared;
};

#endif // BITCOIN_QT_FEXT_FEXTLOADER_H
