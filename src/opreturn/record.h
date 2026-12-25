// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_OPRETURN_RECORD_H
#define BITCOIN_OPRETURN_RECORD_H

#include <fs.h>
#include <interfaces/opreturn.h>
#include <merkleblock.h>
#include <opreturn/coverage.h>
#include <opreturn/format.h>
#include <opreturn/mempoolview.h>
#include <opreturn/options.h>
#include <sync.h>
#include <threadsafety.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

class CBlock;
class CBlockIndex;
class CDBWrapper;
class CTransaction;
class CTxMemPool;
class CValidationInterface;
enum class SynchronizationState;

namespace opreturn {

//! The queue of the record's worker holds at most MAX_QUEUE_BYTES of blocks' rows and at most MAX_QUEUE_ITEMS
//! items (blocks with rows, blocks without, blocks that left the chain, notes of blocks left out: about 60 bytes
//! each, 6 MB in all). A block that would pass either bound is left out and becomes a hole: a note stands for it,
//! and the last queued note stands for every later block left out (the newest one), so the queue never holds more
//! than the bounds and one note, also while the worker writes nothing (PAUSED_LOW_DISK). QUEUE_NOTE_BYTES is what an
//! item without rows counts towards the bytes.
static constexpr size_t MAX_QUEUE_BYTES{64 << 20};
static constexpr size_t MAX_QUEUE_ITEMS{100000};
static constexpr size_t QUEUE_NOTE_BYTES{64};
//! The cache of the record's database.
static constexpr size_t DB_CACHE_BYTES{8 << 20};
//! How long stop() lets the worker write queued blocks; what is left after that becomes holes.
static constexpr std::chrono::seconds STOP_DEADLINE{5};
//! How long flush() waits for the worker to finish the step it is in.
static constexpr std::chrono::seconds FLUSH_WAIT{1};
//! A hold of cs_main by the worker longer than this is logged, and the worker then waits twice as long before
//! its next one.
static constexpr std::chrono::milliseconds CS_MAIN_SLICE{20};
//! The most queued blocks without rows the worker writes in one batch.
static constexpr size_t MAX_JOINED_ITEMS{1000};
//! At most one batch in this time is written with sync, besides the last one.
static constexpr std::chrono::seconds SYNC_INTERVAL{60};
//! The scripts of spent coins that transaction records do not hold are written in batches of about this many bytes.
static constexpr size_t SPENT_BATCH_BYTES{8 << 20};
//! How often an idle worker looks whether it alone still holds its record.
static constexpr std::chrono::seconds OWNER_CHECK_INTERVAL{1};
//! A read newest first takes rows in ranges of at most READ_RANGE_ROWS. A read finds the blocks with rows by reading
//! at most READ_BLOCK_ENTRIES block entries at a time; newest first, over spans of heights that start at
//! READ_FIRST_SPAN.
static constexpr size_t READ_RANGE_ROWS{64};
static constexpr size_t READ_BLOCK_ENTRIES{256};
static constexpr int32_t READ_FIRST_SPAN{64};

// The reading of older blocks (the backfill). One step of the worker reads at most BACKFILL_STEP_BLOCKS blocks, for
// at most BACKFILL_STEP_TIME, holding at most BACKFILL_STEP_BYTES of what it read (one larger block alone), and only
// one block whose transactions need the coins they spend, with that block's undo data. A step that finds heights
// whose blocks the node no longer has looks at the status of at most BACKFILL_WALK_HEIGHTS of them in one hold of
// cs_main. The first three are the budgets of a worker step (BACKFILL_STEP_TIME is CS_MAIN_SLICE, so that the step
// is as short as the hold the worker allows itself); the walk's bound keeps a hold to about a millisecond.
static constexpr size_t BACKFILL_STEP_BLOCKS{64};
static constexpr std::chrono::milliseconds BACKFILL_STEP_TIME{CS_MAIN_SLICE};
static constexpr size_t BACKFILL_STEP_BYTES{8 << 20};
static constexpr int32_t BACKFILL_WALK_HEIGHTS{10000};
//! While older blocks are being read, a line in the log says how far the record has come at most this often.
static constexpr std::chrono::seconds BACKFILL_PROGRESS_INTERVAL{30};
//! On a node that prunes, a batch with rows of older blocks is synced at most once in this time (a block that is
//! deleted within it and lost in a power cut shows as a gap); the next write after it is synced.
static constexpr std::chrono::seconds PRUNED_SYNC_INTERVAL{1};
//! Undo data that the node has and that could not be read is tried once more in the same run after this long; when
//! it fails again, the coins of its block's transactions are taken as not available (as for undo data the node
//! deleted), and its rows are final.
static constexpr std::chrono::minutes UNDO_RETRY_DELAY{5};

// The size of the record's files, and the free space of the disk. The worker measures both every MEASURE_INTERVAL
// and after every MEASURE_AFTER_BYTES it wrote, and while it is paused for lack of disk space every
// PAUSED_CHECK_INTERVAL.
static constexpr std::chrono::seconds MEASURE_INTERVAL{60};
static constexpr uint64_t MEASURE_AFTER_BYTES{64 << 20};
static constexpr std::chrono::seconds PAUSED_CHECK_INTERVAL{10};
//! The free space the node itself keeps on the volume of its data directory (CheckDiskSpace in util/system.cpp).
static constexpr uint64_t NODE_MIN_FREE_BYTES{50 << 20};
//! What the record leaves free beyond what the node needs: it stops writing this long before the node would stop.
static constexpr uint64_t DISK_MARGIN_BYTES{uint64_t{1} << 30};
//! What the node's next flush of its coins cache may write, per coin in the cache (FlushStateToDisk in
//! validation.cpp: about 48 bytes a coin, written twice, with a safety factor of 2).
static constexpr uint64_t FLUSH_BYTES_PER_COIN{48 * 2 * 2};

// The size limit (record.cpp, "The size limit"). When the files pass it, the worker removes the oldest heights until
// the record's own count of its bytes (Stats::logical_bytes) is at most TRIM_TARGET_PERCENT of the limit, scaled by
// how much larger the files are than that count: it finds the floor that leaves that much, writes it in one batch
// (the removal counter rises once), erases the heights below it in slices of at most BACKFILL_STEP_TIME and
// TRIM_SLICE_BYTES, and then compacts the database in pieces of at most COMPACT_PIECE_BYTES as the database
// estimates them (or of one height, or of the transactions' keys under one two-byte txid prefix).
static constexpr uint64_t TRIM_TARGET_PERCENT{90};
static constexpr size_t TRIM_SLICE_BYTES{8 << 20};
static constexpr uint64_t COMPACT_PIECE_BYTES{16 << 20};
//! The most estimates of the database one step of the compaction's plan makes. An estimate walks every table file of
//! the database (LevelDB's ApproximateOffsetOf), so its cost grows with the index's size, and the number of estimates
//! a prefix needs grows with it too; the bound keeps a step's cost to that of this many walks.
static constexpr size_t PLAN_ESTIMATES_A_STEP{16};

/**
 * What the record stores of one block with rows: the block's facts and proof, its rows (each with the script head,
 * and the brief in each transaction's first row) and the records of the transactions with rows.
 */
struct BlockRows {
    uint256 hash;
    uint32_t time{0};
    uint32_t ntx{0};
    CPartialMerkleTree proof;
    std::vector<Row> rows;
    //! The whole script of each row whose script is longer than its head; empty for the others.
    std::vector<std::vector<unsigned char>> long_scripts;
    //! The transactions with rows: their positions in the block and their records.
    std::vector<std::pair<uint32_t, TxRecord>> txs;
    //! Whether a coin that a transaction spends is still to be looked up.
    bool pending{false};
    //! About the memory it takes, for the queue bound.
    size_t bytes{0};
};

/**
 * The rows of a block: every output whose script is an OP_RETURN script, except the coinbase output that consensus
 * reads as the witness commitment, numbered in the order of transactions and outputs. Null when the block has none.
 * The coins that the transactions spend are not known yet, except that a coinbase spends none.
 */
std::shared_ptr<BlockRows> ReadBlockRows(const CBlock& block, const uint256& hash);

//! What the record keeps of one transaction with OP_RETURN outputs.
struct TxRows {
    //! The transaction's record, every coin it spends still to be looked up (a coinbase spends none).
    TxRecord record;
    //! Its rows, in the order of its outputs; the first holds the transaction's brief, with no block time.
    std::vector<Row> rows;
};

/**
 * The rows of one transaction, as ReadBlockRows makes them for each transaction of a block and the list of
 * unconfirmed outputs for a transaction of the mempool: every output whose script is an OP_RETURN script, but the
 * output `commitment` (the witness commitment of a coinbase; -1 for none), at position `pos` of its block, numbered
 * from `first_row`. False, changing nothing, when it has none. Cost: one pass over the outputs, and for a
 * transaction with OP_RETURN outputs a copy of its inputs, its outputs and its rows' script heads; without
 * `whole`, `out.record` holds the transaction's facts but no input or output (TxRecord::vin, vout stay empty), so
 * only the rows' script heads are copied.
 */
bool ReadTxRows(const CTransaction& tx, uint32_t pos, int commitment, uint32_t first_row, TxRows& out, bool whole = true);

/**
 * Fills in what is known of the coins a transaction record spends, from `coins` (one per input, as the block's
 * undo data lists them) or, when it is null, as not available, and with them its brief: what paid for it, its fee
 * and the outputs to scripts it does not spend.
 */
void ResolveSpentCoins(TxRecord& tx, TxBrief& brief, const std::vector<Coin>* coins);

/**
 * The pieces in which the record compacts the keys of a range of heights: consecutive ranges, in height order, that
 * together are `heights`, each of at most `max_bytes` as `estimate` gives its size (the database's estimate), or of
 * a single height. Bisects the range; one call of `estimate` for each range it looks at.
 */
std::vector<HeightRange> CompactionPieces(HeightRange heights, uint64_t max_bytes, const std::function<uint64_t(HeightRange)>& estimate);
/**
 * The same, a part at a time: looks at the ranges `left` still holds (the lowest last), adds the pieces it finds to
 * `pieces` and the halves of a range too large to `left`, and stops after `max_estimates` calls of `estimate`.
 * Returns the calls it made.
 */
size_t CompactionPiecesStep(std::vector<HeightRange>& left, uint64_t max_bytes, const std::function<uint64_t(HeightRange)>& estimate,
                            size_t max_estimates, std::vector<HeightRange>& pieces);

//! What a batch of the worker does, for tests.
struct BatchInfo {
    enum class Kind : uint8_t {
        FIRST,    //!< the first batch of a new or opened record: what the record stores about itself
        ITEMS,    //!< blocks the node connected or disconnected
        PENDING,  //!< the coins of a block's transactions
        LAST,     //!< the last batch before the record stops
        BACKFILL, //!< older blocks the record read
        TRIM,     //!< the oldest heights, removed for the size limit
        STALE,     //!< rows of heights the record does not cover, erased
        SYNC,      //!< nothing but the tip locator, written to sync what was written before
        TRIM_DONE, //!< a trim's compaction has ended: the mark that it was owed is taken away
    };
    Kind kind{Kind::ITEMS};
    bool erases{false};        //!< it erases rows that the published snapshot shows
    bool erases_hidden{false}; //!< it erases rows that the published snapshot does not show (below the floor, or
                               //!< at a height it does not cover)
    bool uncovers{false};      //!< it takes covered heights out of coverage, or raises the floor
    uint64_t removals{0}; //!< the removal counter as it is written
    HeightSet coverage;   //!< the coverage it writes
    int32_t floor{-1};
    const CBlockIndex* tip{nullptr}; //!< the record's tip block after it
    size_t bytes{0};                 //!< about the bytes it writes
    bool sync{false};                //!< it is written with sync
    bool older_rows{false};          //!< it writes rows of older blocks (on a node that prunes, they are synced
                                     //!< within PRUNED_SYNC_INTERVAL; a batch of older blocks without rows is not)
    uint64_t logical_bytes{0};       //!< the record's count of its bytes after it (Stats::logical_bytes)
};

//! Thrown by a test's hook before or after a write: the worker stops as if the process had ended there, and the
//! record writes nothing more.
struct TestCrash {
};

//! Lets a test hold the record's worker before its next step.
class WorkerHold
{
    Mutex m_mutex;
    std::condition_variable m_cv;
    bool m_closed GUARDED_BY(m_mutex){false};
    bool m_waiting GUARDED_BY(m_mutex){false};
    uint64_t m_passes GUARDED_BY(m_mutex){0};

public:
    //! The worker stops before its next step.
    void Close();
    //! The worker goes on.
    void Open();
    //! Waits until the worker waits at the hold; false after `timeout`.
    bool WaitUntilHeld(std::chrono::milliseconds timeout);
    //! How many times the worker came to the hold, held or not: each time begins a round of its work (the node's
    //! blocks, then the upkeep).
    uint64_t Passes();
    //! Waits until the worker has come to the hold `count` times in all; false after `timeout`.
    bool WaitUntilPasses(uint64_t count, std::chrono::milliseconds timeout);
    //! Called by the worker.
    void Pass();
};

//! What a test can change in a record; a record made without them has these defaults. The node gives its record
//! the hooks of two regtest options (node.cpp); the tests give their own.
struct RecordTestHooks {
    size_t queue_bound{MAX_QUEUE_BYTES};
    size_t queue_items{MAX_QUEUE_ITEMS};
    //! Called in Push after an item was queued (or joined to the last note), with the items and bytes queued.
    std::function<void(size_t items, size_t bytes)> queued;
    //! The longest a step of the backfill reads; a test lengthens it, so that the step's other bounds end it.
    std::chrono::milliseconds backfill_step_time{BACKFILL_STEP_TIME};
    //! A hold of cs_main by the worker longer than this is logged, and the worker then backs off (WithCsMain). A test
    //! that times the holds sets it far above any delay in scheduling a thread, so that only the holds it makes long
    //! count, however busy the machine.
    std::chrono::milliseconds cs_main_slice{CS_MAIN_SLICE};
    std::shared_ptr<WorkerHold> hold;
    //! Called before each batch is written; may throw dbwrapper_error (a failed write) or TestCrash.
    std::function<void(const BatchInfo&)> before_write;
    //! Called after each batch is written and its visibility published, and before the worker tells the list of
    //! unconfirmed outputs which blocks with rows the batch wrote; may throw TestCrash.
    std::function<void(const BatchInfo&)> after_write;
    //! Called before each stored value is read, with its key's first byte and whether the worker reads it; may
    //! throw dbwrapper_error (a failed read).
    std::function<void(uint8_t prefix, bool worker)> on_read;
    //! Called in BlockConnected before it looks at the block.
    std::function<void()> in_block_connected;
    //! Called by the worker while it holds cs_main to read a block's undo data, after the read.
    std::function<void()> in_cs_main;
    //! Called by the backfill while it reads an older block's file, with whether it holds cs_main (it does exactly
    //! on a node that prunes).
    std::function<void(bool holds_cs_main)> reading_block;
    //! How often a line says how far the backfill has come.
    std::chrono::milliseconds backfill_progress_interval{BACKFILL_PROGRESS_INTERVAL};
    //! After this many bytes written the files are measured again.
    uint64_t measure_after_bytes{MEASURE_AFTER_BYTES};
    //! The most bytes of a piece the database compacts after a trim (as its estimate gives them).
    uint64_t compact_piece_bytes{COMPACT_PIECE_BYTES};
    //! Called after each step of the compaction's plan, with the estimates it made.
    std::function<void(size_t estimates)> planned;
    //! Whether the backfill may read this height now; null: always. A height it may not read waits, as during the
    //! node's initial block download.
    std::function<bool(int32_t height)> backfill_gate;
    //! Asked instead of the node whether its initial block download goes on, when the worker asks again (see
    //! Maintain); null: the node is asked.
    std::function<bool()> initial_download;
    //! Called by the backfill after it read a block, holding no lock, before the block is written.
    std::function<void(int32_t height)> backfill_read;
    //! How long unreadable undo data waits for its second try.
    std::chrono::milliseconds undo_retry_delay{UNDO_RETRY_DELAY};
    //! The free bytes of the data directory's volume; null: the volume's own.
    std::function<uint64_t()> free_space;
    //! The size of the record's files; null: measured.
    std::function<uint64_t()> file_size;
    //! Called after each snapshot is published, with it, holding no lock.
    std::function<void(const VisibilityRef&)> published;
    //! What the record's list of unconfirmed outputs gets.
    MempoolViewTestHooks mempool;
    //! Called before a piece of the database is compacted, with its first key, the key after its last and the size
    //! the database estimates for it.
    std::function<void(const std::vector<unsigned char>&, const std::vector<unsigned char>&, uint64_t)> compacting;
};

/**
 * The OP_RETURN record: every OP_RETURN output of the active chain, kept in a database of its own.
 *
 * The node's validation callbacks queue every block that is connected or disconnected. One worker thread writes
 * them in order, one batch per block with rows (blocks without rows are joined), and is the only writer; it then
 * looks up the coins that the transactions of the newest block still lacking them spend. After each batch it
 * publishes what readers may see (Visibility). The record's tip block is the block of the last item it applied, or
 * the node's tip when it started; every covered height at or below it holds exactly the rows of the tip block's
 * ancestor at that height. A failure stops the record alone, never the node.
 *
 * Between the node's blocks the worker does the upkeep, one bounded step at a time: it reads the blocks below its
 * tip that it does not hold, newest first (the backfill), and gives every height it cannot read a reason; it keeps
 * its files under the size limit by removing its oldest heights (the floor rises) and compacting what it removed;
 * it writes nothing while the disk has less free space than the node needs plus DISK_MARGIN_BYTES
 * (PAUSED_LOW_DISK); and once a run it erases rows left at heights it does not cover. A step takes about
 * BACKFILL_STEP_TIME and holds cs_main for at most one block at a time; record.cpp says where and how long.
 *
 * The record also keeps the list of unconfirmed outputs (opreturn/mempoolview.h), which has a thread of its own and
 * works whatever the record's state: after each batch that writes blocks with rows, and once it has published the
 * snapshot that shows them, the worker tells the list, whose transactions confirming in them then leave it. The record
 * forwards to the list the members of the interface that concern it.
 *
 * Made with std::make_shared. The record registers for the validation callbacks an object that holds it weakly: a
 * callback that runs keeps the record alive, and the registration never keeps alive a record that its owners have let
 * go of. The worker holds its record while it runs, so the record is never destroyed under it: when its owners let go
 * of the record without stop(), the worker ends within OWNER_CHECK_INTERVAL, writing nothing more, and the record goes
 * with it.
 */
class Record final : public interfaces::OpReturnRecord, public std::enable_shared_from_this<Record>
{
public:
    Record(fs::path path, const Options& options);
    //! With hooks (RecordTestHooks): the node's two regtest options, or a test's.
    Record(fs::path path, const Options& options, RecordTestHooks hooks);
    ~Record() override;

    Record(const Record&) = delete;
    Record& operator=(const Record&) = delete;

    /**
     * Opens the database, registers for the validation callbacks, reads the node's active chain and starts the
     * worker; with the record switched off it only listens to the node's state. Writes nothing: the worker's first
     * batch writes what a new record, or a coverage cut at start, needs. Never throws; an error turns the record to
     * FAILED. From here on the switch of the list of unconfirmed outputs counts.
     */
    void load();
    //! Reads the node's state once; later the node's notifications keep it. Whether the node's initial block download
    //! goes on is read only when the node has loaded `mempool` (or none is given); else the worker asks once it has,
    //! because a question before the node has imported its blocks would end the download (ImportOver in record.cpp).
    //! Then switches the list of unconfirmed outputs on when it is asked to be, reading `mempool` (none: the list
    //! stays off).
    void start(CTxMemPool* mempool = nullptr);
    //! The first step of the node's shutdown: from now on the worker reads no undo data, and the list of unconfirmed
    //! outputs is stopped (it would read the coins views that Shutdown() resets before it calls stop()).
    void flush();
    //! Writes what is queued, for at most STOP_DEADLINE, then a last batch, and closes the database once the reads in
    //! progress have ended. Later reads find nothing. Does nothing when a listener on the worker thread calls it.
    void stop();

    // interfaces::OpReturnRecord
    RecordStatus getStatus() override;
    VisibilityRef getVisibility() override;
    uint64_t getRemovals() override;
    RowBatch readRows(const RowRequest& request) override;
    ReadResult readRow(const RowKey& key, RowView& out, const VisibilityRef& visibility) override;
    ReadResult readScript(const RowKey& key, size_t offset, size_t max_bytes, std::vector<unsigned char>& out,
                          const VisibilityRef& visibility) override;
    ReadResult readTransaction(const TxKey& key, size_t max_row_script, size_t max_spent_script, TxView& out,
                               const VisibilityRef& visibility) override;
    ReadResult readBlock(int32_t height, BlockView& out, const VisibilityRef& visibility) override;
    ReadResult findTransaction(const uint256& txid, TxKey& out, const VisibilityRef& visibility) override;
    ReadResult findHeightForTime(int64_t time, int32_t& out, const VisibilityRef& visibility) override;
    bool waitForTip(int timeout_ms) override;
    void setStartOptions(const Options& options) override;
    void setRecordEnabled(bool enabled) override;
    bool setMaxSize(uint64_t max_size_bytes) override;
    void requestRebuild() override;
    std::unique_ptr<interfaces::Handler> handleChanged(std::function<void(const RecordChange&)> fn) override;
    MempoolSnapshotRef getMempoolSnapshot() override;
    std::unique_ptr<interfaces::Handler> requestMempoolTransaction(const uint256& txid, size_t max_row_script,
                                                                  size_t max_spent_script,
                                                                  std::function<void(bool found, TxView view)> done) override;
    void markOwn(const uint256& txid) override;
    void setMempoolEnabled(bool enabled) override;
    std::unique_ptr<interfaces::Handler> handleMempoolChanged(std::function<void()> fn) override;

    //! Whether the record holds the block with this hash at this height: its current snapshot shows the height and its
    //! tip block's ancestor there has the hash. For the list of unconfirmed outputs; any thread, no node lock.
    bool HoldsBlock(int32_t height, const uint256& hash);

    //! Whether setStartOptions has given the record its options. For the chain client of the GUI host, which works
    //! them out itself at verify() when the GUI did not. Any thread.
    bool HasStartOptions() const;

    // The validation callbacks, called on the scheduler thread through the registered object (or by a test). They
    // copy what the record needs from the block and queue it; they never touch the disk, take no node lock and never
    // throw.
    void BlockConnected(const std::shared_ptr<const CBlock>& block, const CBlockIndex* pindex);
    void BlockDisconnected(const std::shared_ptr<const CBlock>& block, const CBlockIndex* pindex);

    struct Item;
    struct BackfillRead;
    struct WorkerState;
    struct Signals;
    class Batch;
    class Reader;

    //! A read of a reader's that failed: the call and its arguments, which the worker makes again, with the snapshot
    //! that is current when it does.
    struct FailedRead {
        enum class Call : uint8_t { ROWS, ROW, SCRIPT, TRANSACTION, BLOCK, FIND, HEIGHT_FOR_TIME };
        Call call{Call::ROW};
        RowRequest rows;      //!< ROWS, without its snapshot
        RowKey key;           //!< ROW, SCRIPT
        size_t offset{0};     //!< SCRIPT
        size_t max_bytes{0};  //!< SCRIPT; TRANSACTION: the script bytes of each row
        size_t max_spent{0};  //!< TRANSACTION: the bytes of spent scripts with keys of their own
        TxKey tx;             //!< TRANSACTION
        int32_t height{-1};   //!< BLOCK
        uint256 txid;         //!< FIND
        int64_t time{0};      //!< HEIGHT_FOR_TIME
    };

private:
    enum class Job : uint8_t { OPEN, REBUILD };
    //! A switch asked while the worker ends its run.
    enum class Pending : uint8_t { NONE, ON, OFF };

    void OnBlockTip(SynchronizationState state, const CBlockIndex* index);
    void OnHeaderTip(SynchronizationState state, const CBlockIndex* index);
    void ConnectNodeState();
    void DisconnectNodeState();

    bool Open(bool wipe);
    void StartWorker(Job job) EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    void WorkerMain(Job job, const std::shared_ptr<Record>& self);
    void Loop(const std::shared_ptr<Record>& self);
    bool Finish(bool sync);
    void CloseDatabase();
    void Fail(FailReason reason);
    void SetState(State state) EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    //! Writes the lines of the state changes to the debug log; never under m_mutex.
    void LogStates() LOCKS_EXCLUDED(m_mutex, m_log_mutex);
    void Register();
    void Unregister();
    void Push(std::unique_ptr<Item> item);
    void Publish(Batch* batch);
    //! Tells the list of unconfirmed outputs which blocks with rows a batch wrote, after their snapshot is published.
    void ReportWritten(const std::vector<std::pair<int32_t, uint256>>& written);
    void SendChanges(bool now);

    // The worker's steps.
    bool WriteFirstBatch();
    bool ApplyItems(std::deque<std::unique_ptr<Item>>& items);
    bool ResolvePending();
    bool ResolveHeight(int32_t height, const CBlockUndo* undo);
    bool UndoUnreadable(int32_t height);
    bool WriteBatch(Batch& batch);
    void WriteBlockRows(Batch& batch, int32_t height, const BlockRows& rows);
    //! For a height covered as it is (it holds these rows already): writes again the location of each transaction
    //! with rows that is gone or names another place.
    void KeepLocations(Batch& batch, int32_t height, const BlockRows& rows);
    void MoveTip(Batch& batch, const CBlockIndex* to);
    void EraseHeight(Batch& batch, int32_t height, const BlockMeta& meta);
    void Uncover(Batch& batch, HeightRange range);
    void Cover(Batch& batch, int32_t height);
    bool Maintain(bool idle);

    // The backfill: reading the blocks below the record's tip that it does not hold. Only the worker calls these.
    bool BackfillAllowed(int32_t height);
    Optional<int32_t> HighestPending(HeightRange within, const HeightSet& taken) const;
    Optional<int32_t> NextPending(const HeightSet& taken) const;
    HeightRange RunAround(int32_t height) const;
    void ResetRun(int32_t height);
    void SkipRun(int32_t height);
    void ClassifyUnreadable(int32_t height);
    bool WalkMissing(int32_t height);
    bool ReadOlderBlocks();
    bool WriteOlderBlocks();
    void LogBackfill();

    // The size limit, the disk guard and the other upkeep (record.cpp, "The size limit"). Only the worker calls
    // these. A step returns true when it did work (the worker then looks for more before it waits), false when it
    // had nothing to do; a step that writes fails the record itself when the write fails.
    bool Measure(bool now);
    void StartTrim(uint64_t size, uint64_t cap);
    bool TrimStep();
    bool EraseBelowFloorStep();
    bool PlanCompactionStep();
    bool CompactStep();
    bool EraseStaleStep();
    bool SyncIfOwed();
    void Pause(bool paused);

    // Reads. Each read is made by one function for the readers' calls and for the worker, which makes again a read
    // that failed; the function throws on a failure.
    std::shared_ptr<CDBWrapper> BeginRead();
    void EndRead();
    void ReadFailed(const FailedRead& failed);
    void Confirm(const FailedRead& failed);
    void ReadRows(Reader& reader, const RowRequest& request, RowBatch& out);
    ReadResult ReadRow(Reader& reader, const Visibility& v, const RowKey& key, RowView& out);
    ReadResult ReadScript(Reader& reader, const Visibility& v, const RowKey& key, size_t offset, size_t max_bytes,
                          std::vector<unsigned char>& out);
    ReadResult ReadTransaction(Reader& reader, const Visibility& v, const TxKey& key, size_t max_row_script,
                               size_t max_spent_script, TxView& out);
    ReadResult ReadBlock(Reader& reader, const Visibility& v, int32_t height, BlockView& out);
    ReadResult FindTransaction(Reader& reader, const Visibility& v, const uint256& txid, TxKey& out);
    ReadResult FindHeightForTime(Reader& reader, const Visibility& v, int64_t time, int32_t& out);
    VisibilityRef UseVisibility(const VisibilityRef& given);
    bool CaughtUp(const CBlockIndex* target) const EXCLUSIVE_LOCKS_REQUIRED(m_mutex);

    const fs::path m_path;
    //! The options it starts with: those it was made with, or those setStartOptions gave it, until load() fixes them.
    Options m_options GUARDED_BY(m_mutex);
    const RecordTestHooks m_hooks;
    const bool m_pruned;

    mutable Mutex m_mutex;
    std::condition_variable m_work_cv;  //!< wakes the worker
    std::condition_variable m_tip_cv;   //!< wakes waitForTip
    std::condition_variable m_state_cv; //!< wakes flush(), stop() and whoever waits for the readers to end

    State m_state GUARDED_BY(m_mutex){State::OFF};
    FailReason m_reason GUARDED_BY(m_mutex){FailReason::NONE};
    //! Whether the callbacks queue blocks.
    bool m_accepting GUARDED_BY(m_mutex){false};
    //! What is registered for the validation callbacks; null while nothing is.
    std::shared_ptr<CValidationInterface> m_callbacks GUARDED_BY(m_mutex);
    std::deque<std::unique_ptr<Item>> m_queue GUARDED_BY(m_mutex);
    size_t m_queue_bytes GUARDED_BY(m_mutex){0};

    // What the worker is asked to do.
    bool m_draining GUARDED_BY(m_mutex){false};
    bool m_drain_seen GUARDED_BY(m_mutex){false};
    bool m_stopping GUARDED_BY(m_mutex){false};
    //! After it, a stopping worker writes no further queued block; unset (zero) while nothing stops.
    std::chrono::steady_clock::time_point m_deadline GUARDED_BY(m_mutex);
    bool m_off_requested GUARDED_BY(m_mutex){false};
    bool m_rebuild_requested GUARDED_BY(m_mutex){false};
    //! The worker has begun to end its run (a switch off, a rebuild or a stop): what is asked meanwhile waits for the
    //! end.
    bool m_ending GUARDED_BY(m_mutex){false};
    //! A switch asked while the worker ends its run, made once the run has ended. A rebuild asked meanwhile stays in
    //! m_rebuild_requested, which the end of the run acts on.
    Pending m_switch_pending GUARDED_BY(m_mutex){Pending::NONE};
    bool m_worker_running GUARDED_BY(m_mutex){false};
    //! load() has run: a switch or a rebuild asked before it does nothing.
    bool m_loaded GUARDED_BY(m_mutex){false};
    //! load() has begun: setStartOptions does nothing (nor does it once m_stopping is set).
    bool m_options_fixed GUARDED_BY(m_mutex){false};
    //! setStartOptions has given the options.
    bool m_start_options_given GUARDED_BY(m_mutex){false};
    bool m_crashed GUARDED_BY(m_mutex){false};
    std::thread m_worker GUARDED_BY(m_mutex);
    //! Reads that readers saw fail, for the worker to make again.
    std::deque<FailedRead> m_confirms GUARDED_BY(m_mutex);

    // The database and its readers.
    std::shared_ptr<CDBWrapper> m_db GUARDED_BY(m_mutex);
    int m_readers GUARDED_BY(m_mutex){0};

    // What readers see.
    VisibilityRef m_visibility GUARDED_BY(m_mutex);
    const CBlockIndex* m_tip_index GUARDED_BY(m_mutex){nullptr};
    RecordStatus m_status GUARDED_BY(m_mutex);
    std::atomic<uint64_t> m_removals{0};
    std::atomic<uint64_t> m_read_errors{0};
    uint64_t m_generation GUARDED_BY(m_mutex){0};

    // The node's state, from its notifications.
    bool m_node_known GUARDED_BY(m_mutex){false};
    //! The node's best block. stop() clears it, and nothing reads it once the record has stopped.
    const CBlockIndex* m_node_tip GUARDED_BY(m_mutex){nullptr};
    //! What getStatus() reports of it, copied when the node tells it, so that no entry is read after stop().
    int32_t m_node_tip_height GUARDED_BY(m_mutex){-1};
    int64_t m_node_tip_time GUARDED_BY(m_mutex){0};
    uint256 m_node_tip_hash GUARDED_BY(m_mutex);
    bool m_initial_download GUARDED_BY(m_mutex){true};
    //! The node's mempool as start() was given it; null for none, and after stop(). The record asks it one thing:
    //! whether it is loaded, which tells that the node's import of blocks is over (ImportOver in record.cpp).
    const CTxMemPool* m_node_mempool GUARDED_BY(m_mutex){nullptr};
    int32_t m_header_tip GUARDED_BY(m_mutex){-1};
    int64_t m_header_tip_time GUARDED_BY(m_mutex){0};
    //! A wait for the tip ran out: later waits return at once until a call finds the record caught up.
    bool m_stalled GUARDED_BY(m_mutex){false};

    //! The size limit in bytes, 0 for none: the start options' until setMaxSize changes it.
    uint64_t m_cap GUARDED_BY(m_mutex){0};
    //! setMaxSize changed the limit: the worker measures the files at once.
    bool m_cap_changed GUARDED_BY(m_mutex){false};

    //! The state changes not yet written to the debug log, each with the fail reason at the change.
    std::vector<std::pair<State, FailReason>> m_state_lines GUARDED_BY(m_mutex);
    //! Held while LogStates writes the lines, so that they reach the log in order; taken before m_mutex.
    Mutex m_log_mutex;

    // Changes not yet sent to the listeners.
    RecordChange m_change GUARDED_BY(m_mutex);
    std::chrono::steady_clock::time_point m_last_notify GUARDED_BY(m_mutex);

    //! Only the worker (and load() before it starts the worker) uses it.
    std::unique_ptr<WorkerState> m_w;
    std::unique_ptr<Signals> m_signals;
    //! The list of unconfirmed outputs. Last, so that it goes first: its thread may ask HoldsBlock until it ends.
    const std::shared_ptr<MempoolView> m_list;
};

} // namespace opreturn

#endif // BITCOIN_OPRETURN_RECORD_H
