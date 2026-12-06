// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_INTERFACES_OPRETURN_H
#define BITCOIN_INTERFACES_OPRETURN_H

#include <amount.h>
#include <coins.h>
#include <merkleblock.h>
#include <opreturn/coverage.h>
#include <opreturn/format.h>
#include <primitives/transaction.h>
#include <script/script.h>
#include <uint256.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <vector>

namespace interfaces {
class Handler;
} // namespace interfaces

namespace opreturn {
struct Options;
} // namespace opreturn

/**
 * What the OP_RETURN record offers its readers: its state, the snapshot of what a reader may see, and reads of its
 * rows, scripts, transactions and blocks. The value types are plain structures.
 */
namespace opreturn {

//! Listeners hear of changes at most this often; a change of the state that ends a run (to OFF, STOPPING, FAILED
//! or STOPPED) is sent at once.
static constexpr std::chrono::milliseconds NOTIFY_INTERVAL{250};

/**
 * The most ranges Visibility::gaps holds. A run of uncovered heights lies between two covered ranges, below the
 * lowest or above the highest (at most MAX_COVERAGE_RANGES + 1 runs); it is one range unless the reason changes
 * inside it, which it does only around a remembered range of unreadable heights (two more ranges each), at the
 * height the record has read down to (one more) and where the record gave up on a run (one more).
 */
static constexpr size_t MAX_GAP_RANGES{MAX_COVERAGE_RANGES + 2 * MAX_UNREADABLE_RANGES + 3};

enum class State : uint8_t {
    OFF = 0,             //!< not kept. Reads find nothing
    OPENING = 1,         //!< being opened
    RUNNING = 2,         //!< nothing is left to read in this run: every height from its floor to its tip is
                         //!< covered, or lies in a gap whose reason is PRUNED, UNREADABLE or SKIPPED
    BACKFILLING = 3,     //!< heights at or below its tip are still to be read: a gap has the reason PENDING
    PAUSED_LOW_DISK = 4, //!< writes nothing until the disk has RecordStatus::disk_needed_bytes free; what it
                         //!< wrote stays readable, and its tip stays behind the node's
    STOPPING = 5,        //!< writing what is queued before it stops
    STOPPED = 6,         //!< stopped with the node; reads find nothing
    FAILED = 7,          //!< stopped by an error; what it had written stays readable
};

//! Why the record failed.
enum class FailReason : uint8_t {
    NONE = 0,
    OPEN_FAILED = 1,  //!< its database could not be opened, or what it stores about itself could not be read
    NEWER_FORMAT = 2, //!< its database was made by a newer version
    OTHER_CHAIN = 3,  //!< its database belongs to another chain
    WRITE_FAILED = 4, //!< a write failed, or a value could not be stored
    READ_FAILED = 5,  //!< a read failed, and failed again when the record's worker read the same key
    INTERNAL = 6,     //!< an unexpected error
};

//! The number of states and of fail reasons; every value below it is one.
static constexpr uint8_t STATE_COUNT{8};
static constexpr uint8_t FAIL_REASON_COUNT{7};

/**
 * What a reader may see. Immutable: the record publishes a new one after the batch it describes is written, so a
 * reader never sees a height covered before its rows are written. A row at height h is visible when h is covered,
 * not below the floor and not above live_tip; every covered height up to live_tip holds exactly the rows of the
 * block that is the ancestor of the record's tip block at that height.
 */
struct Visibility {
    //! The covered heights, as canonical ranges (IsCanonical), at most MAX_COVERAGE_RANGES. Never null in a
    //! snapshot that a record gave.
    std::shared_ptr<const std::vector<HeightRange>> coverage;
    //! Every height from the floor (or from 0) up to live_tip that is not covered, as ranges in height order, each
    //! with its reason; two neighbours differ in their reason or have a covered height between them. At most
    //! MAX_GAP_RANGES. The record's worker sets the reasons; a reader never works one out. Heights below the floor
    //! are in no gap: they were removed for the size limit. Never null in a snapshot that a record gave.
    std::shared_ptr<const std::vector<GapRange>> gaps;
    int32_t floor{-1};     //!< heights below it were removed to keep the record under its size limit; -1: none
    int32_t live_tip{-1};  //!< the height of the record's tip block; -1 while it has none
    uint256 live_tip_hash; //!< the hash of the record's tip block; null while live_tip is -1
    //! The removal counter when this snapshot was published (OpReturnRecord::getRemovals).
    uint64_t removals{0};
    uint64_t generation{0}; //!< grows with every published snapshot; starts again when the program restarts

    //! Whether the rows of a height are visible. A binary search of `coverage`.
    bool IsVisible(int32_t height) const
    {
        if (!coverage || height < 0 || height < floor || height > live_tip) return false;
        const auto it = std::lower_bound(coverage->begin(), coverage->end(), height,
                                         [](const HeightRange& range, int32_t h) { return range.hi < h; });
        return it != coverage->end() && it->lo <= height;
    }

    //! The number of heights in the gaps with this reason. One pass over `gaps`.
    uint64_t GapHeights(GapReason reason) const
    {
        uint64_t heights{0};
        if (!gaps) return heights;
        for (const GapRange& gap : *gaps) {
            if (gap.reason == reason) heights += uint64_t(gap.hi - gap.lo) + 1;
        }
        return heights;
    }
};

using VisibilityRef = std::shared_ptr<const Visibility>;

/**
 * The record's state for its readers. A copy of values the record keeps for this purpose: making it takes no node
 * lock, reads no file and waits for nothing. Heights are -1 and hashes null while there is none; times are block
 * times in seconds since 1970, and 0 while there is none; sizes are in bytes.
 */
struct RecordStatus {
    State state{State::OFF};
    FailReason reason{FailReason::NONE}; //!< why, while state is FAILED; NONE otherwise
    bool pruned{false};                  //!< the node prunes blocks
    uint8_t explicit_options{0};         //!< ExplicitOption bits: the options set at start, under either name

    //! The node's state, from its notifications. node_known is false until init has loaded the record and the
    //! node has told it its best block; the six fields after it mean something only while it is true. While it
    //! is false, the switches of OpReturnRecord may still be ignored.
    bool node_known{false};
    bool initial_download{false}; //!< the node is in its initial block download
    int32_t node_tip{-1};         //!< the node's best block
    int64_t node_tip_time{0};
    uint256 node_tip_hash;
    int32_t header_tip{-1};       //!< the best header the node knows
    int64_t header_tip_time{0};

    //! What the current snapshot shows (Visibility): the record's tip block, its floor and its coverage.
    int32_t live_tip{-1};
    uint256 live_tip_hash;
    int32_t floor{-1};
    std::shared_ptr<const std::vector<HeightRange>> coverage; //!< never null in a status that a record gave
    //! The highest height the record still has to read (the highest height in a gap with the reason PENDING);
    //! -1 when there is none. The record reads downwards from it; Visibility::GapHeights(GapReason::PENDING)
    //! tells how many heights are left.
    int32_t backfill_height{-1};
    //! The lowest visible height and the time of its block; -1 and 0 when no height is visible.
    int32_t oldest_visible{-1};
    int64_t oldest_visible_time{0};

    uint64_t rows{0};   //!< the OP_RETURN outputs the record holds
    uint64_t txs{0};    //!< the transactions they belong to
    uint64_t blocks{0}; //!< the blocks they belong to
    //! The size of the record's files as last measured: once a minute and after every 64 MiB written, so it
    //! lags; 0 before the first measurement. It is what the size limit is compared with.
    uint64_t size_bytes{0};
    //! The size limit; 0: none. When the files pass it, the record removes its oldest heights and the floor
    //! rises. With the default of a pruned node it can be above the largest value setMaxSize takes.
    uint64_t cap_bytes{0};
    //! The free space the volume of the data directory must have for the record to write; 0 before the record
    //! first looked. While state is PAUSED_LOW_DISK the volume has less, and the record looks again every ten
    //! seconds.
    uint64_t disk_needed_bytes{0};
    uint64_t read_errors{0}; //!< reads by readers that failed since the record was made
    uint64_t generation{0};  //!< of the snapshot of visibility this status describes
};

//! A row as readers get it: the facts of the output, at most the first SCRIPT_HEAD_SIZE bytes of its script, and its
//! transaction's brief.
struct RowView {
    RowKey key;
    uint32_t txpos{0};
    uint32_t vout{0};
    uint16_t flags{0};
    CAmount value{0};
    uint32_t script_size{0};                  //!< of the whole script
    uint32_t data_size{0};                    //!< of the data of the whole script
    std::vector<unsigned char> script_prefix; //!< at most SCRIPT_HEAD_SIZE bytes; the rest comes from readScript
    TxBrief tx;
};

//! The position before every row, for a read in chain order, and the position after every row, for a read newest
//! first. A position (h, n) with n the largest uint32_t stands after every row of height h.
static constexpr RowKey ROW_KEY_BEFORE_ALL{-1, std::numeric_limits<uint32_t>::max()};
static constexpr RowKey ROW_KEY_AFTER_ALL{std::numeric_limits<int32_t>::max(), std::numeric_limits<uint32_t>::max()};

struct RowRequest {
    RowKey from{ROW_KEY_BEFORE_ALL}; //!< exclusive
    bool older{false};               //!< true: newest first, the rows before `from`; false: the rows after it
    HeightRange heights{0, std::numeric_limits<int32_t>::max()}; //!< no row outside these heights is read
    size_t max_rows{512};
    size_t max_script{SCRIPT_HEAD_SIZE}; //!< script bytes per row; more than SCRIPT_HEAD_SIZE has no effect
    size_t max_bytes{4 << 20};           //!< script bytes in all, each row's paying script included; a batch
                                         //!< holds at least one row
    VisibilityRef visibility;            //!< null: the current snapshot
};

struct RowBatch {
    std::vector<RowView> rows;
    RowKey next;            //!< where to continue: the last row returned, or `from` when none was
    bool end{false};        //!< no further visible row in this direction and within the heights asked for
    bool failed{false};     //!< a read of the record's files failed; `rows` holds what was read before
    uint64_t generation{0}; //!< of the snapshot the batch was read with
};

enum class ReadResult : uint8_t {
    FOUND = 0,
    NOT_FOUND = 1, //!< not visible in the snapshot, or not in the record
    FAILED = 2,    //!< a read of the record's files failed; the record's count of failed reads grew
};

struct TxInView {
    COutPoint prevout;
    CScript script_sig;
    uint32_t sequence{0};
    SpentState spent_state{SpentState::PENDING};
    Coin spent; //!< for SpentState::KNOWN; its script is left out when it is longer than the read was allowed
    uint32_t spent_script_size{0}; //!< for SpentState::KNOWN: the size of the coin's whole script
};

struct TxOutView {
    CAmount value{0};
    bool is_row{false};
    uint32_t row_n{0};       //!< the row's number in the block, for a row
    CScript script;          //!< the whole script, or for a row as much of it as was asked for
    uint32_t script_size{0}; //!< of the whole script
};

//! A transaction with rows, without its witnesses and its MWEB part.
struct TxView {
    TxKey key;
    uint256 txid;
    int32_t version{0};
    uint32_t locktime{0};
    uint32_t size{0};
    uint32_t weight{0};
    uint32_t vsize{0};
    uint32_t tx_flags{0}; //!< TxFlag bits
    std::vector<TxInView> vin;
    std::vector<TxOutView> vout;
    uint32_t n_pegin{0};
    uint32_t n_pegout{0};
    uint32_t n_kernel{0};
    CAmount fee{-1}; //!< -1: not known
    uint256 block_hash;
    uint32_t block_time{0};

    //! The scriptSig of a coinbase, which is the scriptSig of its one input.
    const CScript& CoinbaseScriptSig() const
    {
        static const CScript EMPTY;
        return vin.empty() ? EMPTY : vin[0].script_sig;
    }

    //! The transaction as it hashes to its txid: without witnesses and without an MWEB part. False when the script
    //! of an output was not read whole.
    bool ToMutableTransaction(CMutableTransaction& out) const
    {
        out = CMutableTransaction();
        out.nVersion = version;
        out.nLockTime = locktime;
        for (const TxInView& in : vin) out.vin.emplace_back(in.prevout, in.script_sig, in.sequence);
        for (const TxOutView& o : vout) {
            if (o.script.size() != o.script_size) return false;
            out.vout.emplace_back(o.value, o.script);
        }
        return true;
    }
};

struct BlockView {
    int32_t height{0};
    uint256 hash;
    uint32_t time{0};
    uint32_t ntx{0};
    uint32_t nrows{0};
    CPartialMerkleTree proof; //!< proves the transactions with rows against the block's merkle root
};

/**
 * What changed, for the record's listeners (OpReturnRecord::handleChanged). Changes are joined: a listener hears
 * at most one notification each NOTIFY_INTERVAL, except that a change of the state that ends a run (to OFF,
 * STOPPING, FAILED or STOPPED) is sent at once. Each range is the smallest that holds every height the joined
 * changes touched, so it can hold heights that did not change: a range says where to look, and the current snapshot
 * (getVisibility) says what is there now. When the record is switched off, stopped or built again, every row stops
 * being visible and no range says so: the snapshot is then empty and its removal counter has grown.
 */
struct RecordChange {
    enum Kind : uint8_t {
        STATUS = 1,       //!< what getStatus() returns changed
        ROWS_ADDED = 2,   //!< rows became visible: blocks the node connected, or older blocks the record read
        ROWS_REMOVED = 4, //!< rows stopped being visible while the record runs: a block left the chain, a height
                          //!< was written again, or old heights were removed for the size limit
        ROWS_UPDATED = 8, //!< rows got the coins their transactions spend (who paid, the fee)
    };
    uint8_t kinds{0};
    HeightRange added{0, -1};   //!< for ROWS_ADDED (lo above hi: none)
    HeightRange removed{0, -1}; //!< for ROWS_REMOVED; also the heights whose rows were written again
    HeightRange updated{0, -1}; //!< for ROWS_UPDATED
    uint32_t new_rows{0};       //!< the rows of the blocks the node connected since the last notification; rows
                                //!< of older blocks the record read are not counted
    uint64_t generation{0};     //!< of the snapshot that was current when the notification was sent
};

} // namespace opreturn

namespace interfaces {

/**
 * The OP_RETURN record, as its readers use it: the FEXT tab and the OP_RETURN rpc calls. A reader takes it with
 * opreturn::GetRecord() and holds it through the shared pointer for as long as it reads; init starts and stops
 * it, a reader never does.
 *
 * Its members are of three kinds.
 *
 * - The cheap members: getStatus, getVisibility, getRemovals, the switches (setStartOptions, setRecordEnabled,
 *   setMaxSize, requestRebuild) and handleChanged. Any thread may call them, the GUI thread included. Each takes
 *   at most a mutex of the record's own that no thread holds while it waits for anything: they take no node lock
 *   (not cs_main, not the mempool's, not a wallet's), read no file and wait for no other thread. What a switch
 *   asks for is done later by a thread of the record, and listeners hear of the result.
 * - The read methods, readRows to findHeightForTime, read the record's files. Any thread that may wait for the
 *   disk and holds no node lock may call them, any number at once; the GUI thread never does. They take no node
 *   lock.
 * - waitForTip waits for the record's worker: never the GUI thread, never a validation callback.
 *
 * Reading consistently. Each read uses the snapshot it is given, or the current one when it is given none, and
 * returns only what that snapshot shows. A reader makes every read of one operation with one snapshot. What it
 * read is the state that snapshot describes when getRemovals() still equals the snapshot's `removals` after its
 * last read; otherwise rows may have been removed meanwhile, and it reads again with a new snapshot.
 *
 * Failures. A read that fails, also one that finds the record's keys disagreeing with each other, returns FAILED
 * (or a batch with `failed`) and counts the failure. The record's worker then makes the same read itself, and the
 * record fails only when that read fails too. No member throws. Every member is safe in every state and after the
 * record has stopped: reads then find nothing and the switches do nothing.
 */
class OpReturnRecord
{
public:
    virtual ~OpReturnRecord() {}

    //! Cheap; any thread. The record's state, the node's state as the record last heard it, sizes and counts.
    virtual opreturn::RecordStatus getStatus() = 0;
    //! Cheap; any thread. The snapshot the next read would use. Never null.
    virtual opreturn::VisibilityRef getVisibility() = 0;
    //! Cheap; any thread. The removal counter: the record raises it before it writes a batch that erases rows a
    //! snapshot with the current counter value shows, or takes a height out of what such a snapshot shows, and before
    //! it closes its files. When the record fails, its current snapshot carries the counter's value. A reader that
    //! made its reads with a snapshot whose `removals` still equals it afterwards read the state that snapshot
    //! describes.
    virtual uint64_t getRemovals() = 0;

    /**
     * The visible rows after `request.from` in chain order, or before it newest first (`request.older`), within
     * `request.heights`: until `max_rows` rows, `max_bytes` of script (each row's script head and paying script;
     * a batch holds at least one row) or the last such row. `next` is where to go on, `end` says that no further
     * visible row lies in this direction within the heights, and `failed` that a read failed, with `rows` holding
     * what was read before it. Heights the snapshot does not show are jumped, not read through, and it reads at
     * most 63 rows more than it returns, and one more for each range of 64 rows it takes, whatever lies around them.
     */
    virtual opreturn::RowBatch readRows(const opreturn::RowRequest& request) = 0;
    //! The row at `key`, with at most SCRIPT_HEAD_SIZE bytes of its script. NOT_FOUND when the snapshot does not
    //! show the key's height, or the block at that height has no such row.
    virtual opreturn::ReadResult readRow(const opreturn::RowKey& key, opreturn::RowView& out,
                                         const opreturn::VisibilityRef& visibility) = 0;
    //! Bytes [offset, offset + max_bytes) of a row's script, cut at its end. A script longer than its head is
    //! stored in pieces of SCRIPT_PIECE_SIZE bytes, and only the pieces that hold the bytes asked for are read.
    virtual opreturn::ReadResult readScript(const opreturn::RowKey& key, size_t offset, size_t max_bytes,
                                            std::vector<unsigned char>& out,
                                            const opreturn::VisibilityRef& visibility) = 0;
    /**
     * A transaction with rows; the script of each of its rows is read up to max_row_script bytes. The script of a
     * spent coin longer than SPENT_SCRIPT_INLINE_SIZE is read only while such scripts, in input order, come to at
     * most max_spent_script bytes in all; the rest are left out (TxInView::spent_script_size tells their sizes).
     * The number of rows and the scripts of outputs that are not rows are not limited: the caller limits what it
     * shows.
     */
    virtual opreturn::ReadResult readTransaction(const opreturn::TxKey& key, size_t max_row_script,
                                                 size_t max_spent_script, opreturn::TxView& out,
                                                 const opreturn::VisibilityRef& visibility) = 0;
    //! A block with rows: its hash, its time, the numbers of its transactions and rows, and the proof of its
    //! transactions with rows. NOT_FOUND when the snapshot does not show the height or its block has no rows.
    virtual opreturn::ReadResult readBlock(int32_t height, opreturn::BlockView& out,
                                           const opreturn::VisibilityRef& visibility) = 0;
    //! Where the record holds the transaction with this txid. NOT_FOUND when it holds none at a height the
    //! snapshot shows. One read of one key.
    virtual opreturn::ReadResult findTransaction(const uint256& txid, opreturn::TxKey& out,
                                                 const opreturn::VisibilityRef& visibility) = 0;
    /**
     * A visible height with rows whose block time is at least `time`, such that the visible height with rows below
     * it, if there is one, has a block time below `time`. While the block times rise with the heights, that is the
     * lowest visible height with rows whose block time is at least `time`. Block times may also go back a little,
     * and then it is one of the heights where the times pass `time`, near the lowest. NOT_FOUND only when no visible
     * height has rows or the highest visible height with rows has a block time below `time`. A binary search over
     * the record's block entries: two seeks for each halving of the visible heights, and two more for each range of
     * the coverage without rows that a halving passes, so a coverage of many ranges makes it slower (with the most
     * ranges a coverage holds, tens of milliseconds).
     */
    virtual opreturn::ReadResult findHeightForTime(int64_t time, int32_t& out, const opreturn::VisibilityRef& visibility) = 0;

    /**
     * Waits at most timeout_ms until the node's best block as it was when the call began (or, once the node has left
     * that block, its best block then) is the record's tip block or an ancestor of it, and the record's tip block is
     * the node's current best block or an ancestor of it. Returns whether both hold, and false as soon as the record
     * leaves RUNNING and BACKFILLING. Returns false at once while the record is neither RUNNING nor BACKFILLING, or the
     * node has not told the record its best block; and, when the record has not caught up as the call begins, while
     * the node is in its initial block download, after a wait that ran out until a call finds the record caught up,
     * and for a timeout_ms of zero or less, which only looks and so notes no stall. Any thread that holds no node
     * lock; never the GUI thread, never a validation callback.
     */
    virtual bool waitForTip(int timeout_ms) = 0;

    /**
     * For the program that shows the record in a GUI (opreturn::SetGuiHost): the options the record starts with, which
     * the GUI works out from the node's arguments and the choices its tab stored (opreturn::ResolveOptions). Called
     * after the node's base initialization has made the record and before init calls its chain client's verify(),
     * which otherwise works them out from the arguments alone. A second call replaces them; from the start of init's
     * load() on, and once the record stops, a call does nothing. Another program must not call it (nothing there
     * does). Any thread; never waits.
     */
    virtual void setStartOptions(const opreturn::Options& options) = 0;

    //! For a program that shows the record in a GUI. Any thread; never waits: the record's worker does the work.
    //! Switching off stops the record and keeps its files; switching on opens them again and reads the blocks it
    //! missed. Asked while the worker ends its run, a switch is made once the run has ended (the last one asked
    //! counts). Before init has loaded the record (its chain client's load()), a switch does nothing. A record
    //! that has failed is not switched in either direction: requestRebuild builds it again.
    virtual void setRecordEnabled(bool enabled) = 0;
    /**
     * Sets the size limit, in bytes: 0 for none, or from MIN_MAX_SIZE_MIB to MAX_MAX_SIZE_MIB mebibytes
     * (opreturn/options.h). For a program that shows the record in a GUI. Any thread; never waits. Returns false,
     * changing nothing, for any other value and before init has loaded the record; otherwise true, and
     * RecordStatus::cap_bytes is the new limit from then on. The record's worker applies it: a limit below the
     * size of the record's files removes the oldest heights at once (the floor rises, and listeners hear
     * ROWS_REMOVED); a higher limit, or none, removes nothing and brings nothing back. While the record is off or
     * has failed, the limit is kept and applies when the record runs again. It lasts until the program ends: a
     * program that wants it at the next start stores it and gives it at that start (setStartOptions).
     */
    virtual bool setMaxSize(uint64_t max_size_bytes) = 0;
    //! Deletes the record and starts a new one at the node's tip; asked while the worker ends its run, or after the
    //! record failed, once the run has ended. Before init has loaded the record, it does nothing. The new record
    //! then reads the older blocks that are still on disk, newest first; on a node that prunes, the outputs of
    //! deleted blocks are lost. The size limit stays.
    virtual void requestRebuild() = 0;

    /**
     * `fn` is called on the record's worker, or on a thread that starts, stops or fails the record (a validation
     * callback's thread too), never under the record's lock. It must not block, and it may call setRecordEnabled
     * and requestRebuild. An exception it throws is dropped. It must not call the record's stop(), which does nothing
     * there, and must not let go of the last reference to the record: the record would then end as if the process
     * had ended, writing nothing more.
     *
     * A change of the state is always sent. Other changes are sent only while the record's worker runs (OPENING,
     * RUNNING, BACKFILLING, PAUSED_LOW_DISK, STOPPING): while the record is off or has failed, the node's facts in
     * RecordStatus (its tips, its initial block download) change without a notification, and a listener that
     * shows them asks getStatus() on a timer of its own. Releasing the handle does not wait for a call of `fn`
     * that has begun: `fn` must stay safe to call until the release has returned and that call has ended. After a
     * release, `fn` and what it captured may be destroyed on the thread that was calling it.
     */
    virtual std::unique_ptr<Handler> handleChanged(std::function<void(const opreturn::RecordChange&)> fn) = 0;
};

} // namespace interfaces

#endif // BITCOIN_INTERFACES_OPRETURN_H
