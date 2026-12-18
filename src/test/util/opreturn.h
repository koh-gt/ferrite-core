// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_TEST_UTIL_OPRETURN_H
#define BITCOIN_TEST_UTIL_OPRETURN_H

#include <interfaces/opreturn.h>
#include <opreturn/options.h>
#include <primitives/transaction.h>
#include <span.h>
#include <sync.h>
#include <uint256.h>

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace opreturn {
namespace test {

//! OP_RETURN and one push of `data`, with the smallest push opcode that holds it.
std::vector<unsigned char> OneDataPush(Span<const unsigned char> data);

/**
 * An OP_RETURN script of exactly `size` bytes (at least 1): one push of the smallest kind that gives that size,
 * whose data is the byte `fill` repeated, or bytes made from `seed` when `fill` is negative. A script of one byte is
 * OP_RETURN alone, and one of two bytes OP_RETURN OP_0.
 */
std::vector<unsigned char> MakeScript(size_t size, int fill, uint32_t seed = 0);

//! A transaction whose outputs have the given scripts and the value 0: a coinbase, or a transaction with one input.
CMutableTransaction MakeOpReturnTx(const std::vector<std::vector<unsigned char>>& scripts, bool coinbase = false);

//! A sample of bytes that anyone can write into an OP_RETURN output.
struct HostileSample {
    std::string name;
    std::vector<unsigned char> bytes;
    bool utf8; //!< whether the bytes are well-formed UTF-8
};

/**
 * Bytes that must never reach a log line or an error message: markup, a link, terminal escape sequences, direction
 * controls, invisible characters, a NUL, line breaks with a forged log line, format directives, and malformed
 * UTF-8. Each sample holds HOSTILE_MARKER, so that a test can search for it.
 */
std::vector<HostileSample> HostileCorpus();

//! The text every hostile sample holds.
extern const std::string HOSTILE_MARKER;

//! Collects every line written to the debug log while it exists.
class LogLines
{
    mutable Mutex m_mutex;
    std::vector<std::string> m_lines GUARDED_BY(m_mutex);
    std::list<std::function<void(const std::string&)>>::iterator m_callback;

public:
    LogLines();
    ~LogLines();
    LogLines(const LogLines&) = delete;
    LogLines& operator=(const LogLines&) = delete;

    std::vector<std::string> Lines() const;
    //! The lines that contain `text`.
    std::vector<std::string> Containing(const std::string& text) const;
};

//! How long a set of calls of FakeRecord (to listeners, or to `done`) may take before the test program ends with a
//! message: far longer than any callback that only posts takes, short against a harness's time-out.
static constexpr std::chrono::seconds CALLS_DEADLINE{30};

/**
 * A record for the tests of its readers (the queries of src/fext, the FEXT tab, the OP_RETURN rpc calls): every
 * member of interfaces::OpReturnRecord, kept in memory, in every state the record can be in. Rows, blocks and
 * transactions are added by the test and shown through a snapshot the test publishes; the state, the status fields
 * that no snapshot gives, the list of unconfirmed outputs and its snapshots are set by the test too.
 *
 * It does only what a test tells it, one step at a time, in the order the record keeps. It carries out no switch by
 * itself and sends no notification by itself (Notify, PublishMempool, SetMempool and AnswerRequests are the only
 * calls that reach a listener or a request's `done`), so a reader that relies on an effect arriving inside its own
 * call fails its test, as it would with the record. Those four make their calls on a thread of the fake's own, as
 * the record's threads do, and return when the calls have ended; with BeforeCalls a test can release a handle or
 * destroy a page while a call is on its way.
 * opreturn_fake_tests.cpp makes every state of the record with these calls, one test case for each, in the order
 * the record takes its steps, and checks that a reader then sees what the record promises: read it for the calls
 * that make a state.
 *
 * What it derives, as the record does: the gaps of each snapshot (from its coverage, floor and tip, with the
 * reasons of SetGapReason), the state BACKFILLING while a gap is PENDING, the status fields a snapshot gives, the
 * tip hash of a snapshot (from SetBlock), the cuts of readTransaction and of an answered request, and `own`, the
 * sequence numbers and the order of the entries of the list. Block hashes and times are facts of the chain:
 * EraseRows keeps them. Rows added with AddRow have txpos 0; AddView gives a row its own. While the state set is
 * OFF or STOPPED, reads find nothing, and a move to either raises the removal counter and publishes an empty
 * snapshot that carries it; a move to FAILED publishes the current snapshot again with the counter's value. Each
 * switch is listed in Requests() with whether the record would have ignored it. waitForTip returns false at once.
 *
 * It refuses, with std::invalid_argument or std::logic_error from the call that the test makes, a value the record
 * never publishes: a coverage that is not canonical or holds more than MAX_COVERAGE_RANGES ranges, a gap list
 * longer than MAX_GAP_RANGES, a list of more than MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN entries or a
 * snapshot of it with more than MEMPOOL_REMOVALS_KEPT removals (ForgetRemovals first), an entry without outputs, with a script head
 * longer than SCRIPT_HEAD_SIZE or confirming without its block, a fail reason with a state other than FAILED, a
 * removal whose block hash does not fit its reason, a confirming entry that leaves for a reason other than
 * CONFIRMED, MINED or FULL, a CONFIRMED removal while the current snapshot does not show the transaction in that
 * block and a MINED one while it does, and a change of the list while the list is off. It does not check the order
 * of the record's own steps (RaiseRemovals before a batch that removes rows, and so on): the tests of readers
 * publish snapshots that change in any way on purpose. Nor does it refuse a snapshot of the list with more than
 * MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS outputs, so that a test can check how a reader handles one past
 * that bound. The members of interfaces::OpReturnRecord never throw.
 *
 * Any thread may call any member. One mutex guards its state; it is never held while the fake calls a listener,
 * the `done` of a request, the code given to BeforeRead, BeforeGetRemovals, BeforeCalls or EditStatus, so these
 * may call the fake again. Listeners and `done` are called on a thread the fake starts for each set of calls and
 * joins before the member that started it returns; what the calls captured is destroyed on that thread. A set of
 * calls that has not ended after CALLS_DEADLINE ends the test program with a message that names the member: a
 * callback that waits for the test's thread would otherwise hang the run without a word.
 */
class FakeRecord final : public interfaces::OpReturnRecord
{
public:
    FakeRecord();

    //! Adds a row with its whole script. Its flags, sizes and script head are made from the script, as the record
    //! makes them.
    void AddRow(const RowKey& key, const std::vector<unsigned char>& script, const TxBrief& tx = {});
    //! Adds a row as a record gave it, with its whole script, which replaces the row's script head.
    void AddView(RowView row, const std::vector<unsigned char>& script);
    //! Publishes a new snapshot that covers these heights (canonical ranges), with this floor and tip (-1: the
    //! highest height covered). Its removal count is the counter's value now.
    void Show(std::vector<HeightRange> coverage, int32_t floor = -1, int32_t live_tip = -1);
    //! Raises the removal counter, as the record does before it writes a batch that removes rows.
    void RaiseRemovals();
    //! readRows fails when it comes to this row, and readRow and readScript of this row fail.
    void FailRow(const RowKey& key);
    //! readScript of this row fails.
    void FailScript(const RowKey& key);
    //! Called before each read with the snapshot the read uses (the one given, or the current one).
    void BeforeRead(std::function<void(const VisibilityRef&)> fn);
    //! Called at the start of each getRemovals, which a call makes after its reads and before its second hold of
    //! cs_main: a test changes the chain there between the two holds, also for a call that reads nothing.
    void BeforeGetRemovals(std::function<void()> fn);

    //! The snapshots of the reads made, in order, and how many of them failed.
    std::vector<VisibilityRef> ReadSnapshots() const;
    uint64_t ReadErrors() const;
    //! The max_spent_script of each readTransaction and requestMempoolTransaction made, in order: the bytes of long
    //! spent-coin scripts a call allowed itself to read.
    std::vector<size_t> SpentScriptLimits() const;

    // ---- the record's rows, blocks and transactions ----

    //! Removes the rows of these heights, as the batch does that follows RaiseRemovals.
    void EraseRows(HeightRange heights);
    //! The hash and time of the block at a height, for readBlock, findHeightForTime and the tip hash of the
    //! snapshots made after this call. A height never set has the hash BlockHash(height) and the time 0.
    void SetBlock(int32_t height, const uint256& hash, uint32_t time);
    //! The hash a block has when SetBlock never named its height: made from the height, never null.
    static uint256 BlockHash(int32_t height);
    //! readTransaction of `tx.key` gives this view while its height is visible; its scripts are cut to the limits
    //! of the call as the record cuts them.
    void AddTransaction(const TxView& tx);
    //! The reason that Show gives the uncovered heights of `range` from now on; PENDING for every other height.
    void SetGapReason(HeightRange range, GapReason reason);

    // readBlock answers for a visible height that has rows: the hash and time of SetBlock, the number of rows,
    // and the number of different transactions among them. findTransaction finds a txid among the rows'
    // TxBrief::txid (the first row's height, and its `txpos`), from the keys kept for each transaction: a look-up
    // costs no walk over every row, so that a test can hold many rows beside a list of unconfirmed transactions.
    // findHeightForTime keeps the contract of the interface over the visible heights that have rows, with the
    // times of SetBlock.

    // ---- reads that fail ----

    //! A read of the record's files.
    enum class Read : uint8_t { ROWS, ROW, SCRIPT, TRANSACTION, BLOCK, FIND_TRANSACTION, HEIGHT_FOR_TIME };
    //! The next `count` calls of this read fail (FAILED, or a batch with `failed` and no rows) and are counted as
    //! failed reads; the calls after them work again, as after a failure that the worker's own read did not
    //! confirm.
    void FailNext(Read read, size_t count = 1);
    //! Undoes FailRow and FailScript for this row.
    void Repair(const RowKey& key);

    // ---- the status ----

    //! The state and the fail reason that getStatus() reports. While the state set is RUNNING or BACKFILLING, the
    //! fake reports BACKFILLING exactly while the current snapshot has a gap with the reason PENDING, as the
    //! record does; any other state is reported as set. The fake starts RUNNING. While the state set is OFF or
    //! STOPPED every read finds nothing (NOT_FOUND, or an empty batch with `end`), whatever snapshot it is given; a
    //! move to either from a state with the files open raises the removal counter and publishes an empty snapshot
    //! that carries it, as the record does when it closes its files. A move to FAILED publishes a snapshot that
    //! shows what the current one shows and carries the counter, as the record does when it fails.
    void SetState(State state, FailReason reason = FailReason::NONE);
    //! Changes what getStatus() reports and no snapshot gives: pruned, explicit_options, the node's facts, txs,
    //! blocks, size_bytes, cap_bytes, disk_needed_bytes. The fields a snapshot gives (live_tip, live_tip_hash,
    //! floor, coverage, backfill_height, oldest_visible and its time, generation) and rows and read_errors are
    //! always the fake's own, whatever `edit` writes to them.
    void EditStatus(const std::function<void(RecordStatus&)>& edit);

    // ---- what the reader asked for ----

    //! A call of a switch, of markOwn or of setStartOptions.
    struct Request {
        enum class Kind : uint8_t { START_OPTIONS, RECORD_ENABLED, MEMPOOL_ENABLED, MAX_SIZE, REBUILD, MARK_OWN };
        Kind kind{Kind::REBUILD};
        bool enabled{false};     //!< RECORD_ENABLED, MEMPOOL_ENABLED
        uint64_t bytes{0};       //!< MAX_SIZE
        uint256 txid;            //!< MARK_OWN
        Options options;         //!< START_OPTIONS
        //! The record would have done nothing: node_known was false, the record had stopped, or (RECORD_ENABLED) it
        //! had failed. For START_OPTIONS: node_known was already true (init had loaded the record) or it had
        //! stopped; for MAX_SIZE: setMaxSize returned false. MARK_OWN is never ignored.
        bool ignored{false};
    };
    //! Every such call, in order. The fake carries none of them out (but for markOwn, which it remembers, and
    //! setMaxSize, which returns what the record would): the test makes the effect with the calls of this class,
    //! as a thread of the record would later.
    std::vector<Request> Requests() const;

    // ---- notifications ----

    //! Calls every listener of handleChanged with `change`, its generation set to the current snapshot's, on a
    //! thread of the fake's own, as the record's worker does, and returns when the calls have ended: the test stays
    //! sequential.
    void Notify(RecordChange change);
    //! The number of listeners of handleChanged and of handleMempoolChanged whose handles are not released.
    size_t Listeners() const;
    //! Called once by the next Notify, PublishMempool, SetMempool or AnswerRequests, on the test's thread, after
    //! it has taken the functions it is going to call and before it calls them. What the test does in it (it
    //! releases a handle, destroys the page) happens while those calls have begun: they are still made, as
    //! the record makes a call that had begun when its handle was released.
    void BeforeCalls(std::function<void()> hook);

    // ---- the list of unconfirmed outputs ----

    //! Switches the list on (an empty list, a new epoch, sequence 0) or off (getMempoolSnapshot is null), and
    //! calls every listener of handleMempoolChanged on a thread of the fake's own; returns when the calls have ended.
    void SetMempool(bool on);
    //! Adds a transaction to the list, or replaces the entry with the same tx.txid (the new entry keeps the earlier
    //! first_seen of the two, as the list does), and gives it the next sequence number. `own` is set when markOwn
    //! named the txid. Readers see it after PublishMempool.
    void PutUnconfirmed(MempoolEntry entry);
    //! Takes the transaction out of the list and remembers the removal with the next sequence number. Readers see
    //! it after PublishMempool. The hand-over is checked here, when the removal is made, not when it is published:
    //! CONFIRMED only while the current snapshot shows the transaction's rows in that block, MINED only while it
    //! does not. A `confirming` entry leaves only as CONFIRMED, MINED or FULL.
    void RemoveUnconfirmed(const uint256& txid, MempoolRemovalReason reason, const uint256& block_hash = uint256());
    //! Forgets the removals up to this sequence number, as the record does beyond MEMPOOL_REMOVALS_KEPT.
    void ForgetRemovals(uint64_t up_to);
    //! Sets MempoolSnapshot::dropped of the snapshots made from now on.
    void SetDropped(uint64_t dropped);
    //! Publishes a snapshot of the list as it stands (entries that did not change are the same objects as in the
    //! snapshot before) and calls every listener of handleMempoolChanged on a thread of the fake's own; returns
    //! when the calls have ended.
    void PublishMempool();
    //! requestMempoolTransaction of this txid will be answered with `view`, cut to the limits of the request; a
    //! txid never set is answered as not found.
    void SetMempoolTransaction(const uint256& txid, const TxView& view);
    //! Answers the requests that wait and were not withdrawn, on a thread of the fake's own, as the record's thread
    //! for unconfirmed outputs does, and returns when the answers have been given; returns how many it answered.
    //! Until it is called, a request waits.
    size_t AnswerRequests();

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
    MempoolSnapshotRef getMempoolSnapshot() override;
    std::unique_ptr<interfaces::Handler> requestMempoolTransaction(
        const uint256& txid, size_t max_row_script, size_t max_spent_script,
        std::function<void(bool found, TxView view)> done) override;
    void markOwn(const uint256& txid) override;
    void setStartOptions(const Options& options) override;
    void setRecordEnabled(bool enabled) override;
    void setMempoolEnabled(bool enabled) override;
    bool setMaxSize(uint64_t max_size_bytes) override;
    void requestRebuild() override;
    std::unique_ptr<interfaces::Handler> handleChanged(std::function<void(const RecordChange&)> fn) override;
    std::unique_ptr<interfaces::Handler> handleMempoolChanged(std::function<void()> fn) override;

private:
    struct Entry {
        RowView row;                       //!< with the whole script as its head
        std::vector<unsigned char> script; //!< the whole script
    };
    //! The block facts SetBlock gave.
    struct Block {
        uint256 hash;
        uint32_t time{0};
    };
    //! The listeners of both kinds. Shared with their handles, so that a handle released after the fake is gone
    //! does nothing.
    struct ListenerSet;
    //! A request of requestMempoolTransaction, shared with its handle, which withdraws it.
    struct TxRequest;

    //! The snapshot a read uses, after the test's code for it has run.
    VisibilityRef Use(const VisibilityRef& given);
    //! The row as a read gives it, with at most `max_script` bytes of its script.
    static RowView View(const Entry& entry, size_t max_script);
    //! The hash and time of the block at a height: SetBlock's, or BlockHash(height) and 0.
    Block BlockAt(int32_t height) const EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    //! The gaps of a snapshot with this coverage, floor and tip, with the reasons SetGapReason gave.
    std::vector<GapRange> MakeGaps(const HeightSet& coverage, int32_t floor, int32_t live_tip) const
        EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    //! The state getStatus() reports.
    State ReportedState() const EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    //! Whether reads find nothing: the state set is OFF or STOPPED.
    bool Closed() const EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    //! Takes one of the failures FailNext asked for this read and counts it; false when none is left.
    bool TakeFailure(Read read) EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    //! Lists a call of a switch, of markOwn or of setStartOptions, with whether the record would ignore it now.
    void List(Request request) EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    //! Whether the current snapshot shows a row of this transaction at a height whose block has this hash.
    bool ShowsInBlock(const uint256& txid, const uint256& block_hash) const EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    //! Takes a row's key out of its transaction's keys in m_tx_rows.
    void ForgetTxRow(const uint256& txid, const RowKey& key) EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    //! A snapshot of the list as it stands.
    MempoolSnapshotRef MakeMempoolSnapshot() const EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    //! One call of a set: a listener's or a request's `done`, and whether its handle still wants it.
    struct Call {
        std::function<bool()> wanted; //!< false once the handle is released (or the request withdrawn)
        std::function<void()> make;
    };
    //! Runs the hook of BeforeCalls on this thread, then makes the calls on a thread of the fake's own and returns
    //! when that thread has ended. A call whose handle the hook released is still made, since it had begun; one
    //! released by an earlier call of the set is not, as with the record's signal. `member` names the caller for
    //! the message that ends the program when the calls have not ended after CALLS_DEADLINE.
    void MakeCalls(const char* member, std::vector<Call> calls);
    //! The calls of every listener of handleMempoolChanged whose handle is not released.
    std::vector<Call> MempoolListenerCalls();
    //! Whether the listener with this id is still registered; false once the fake is gone.
    static bool StillRegistered(const std::weak_ptr<ListenerSet>& weak, uint64_t id);

    mutable Mutex m_mutex;
    std::map<RowKey, Entry> m_rows GUARDED_BY(m_mutex);
    //! The keys of the rows of each transaction (TxBrief::txid), kept with m_rows, so that findTransaction and the
    //! hand-over check look one transaction up without walking every row.
    std::map<uint256, std::set<RowKey>> m_tx_rows GUARDED_BY(m_mutex);
    std::set<std::pair<int32_t, uint32_t>> m_fail_rows GUARDED_BY(m_mutex);
    std::set<std::pair<int32_t, uint32_t>> m_fail_scripts GUARDED_BY(m_mutex);
    VisibilityRef m_visibility GUARDED_BY(m_mutex);
    uint64_t m_removals GUARDED_BY(m_mutex){0};
    uint64_t m_generation GUARDED_BY(m_mutex){0};
    uint64_t m_read_errors GUARDED_BY(m_mutex){0};
    std::vector<VisibilityRef> m_read_snapshots GUARDED_BY(m_mutex);
    std::function<void(const VisibilityRef&)> m_before_read GUARDED_BY(m_mutex);
    std::function<void()> m_before_get_removals GUARDED_BY(m_mutex);
    std::vector<size_t> m_spent_script_limits GUARDED_BY(m_mutex);
    //! FailNext's failures still to come, by read.
    std::map<Read, size_t> m_fail_next GUARDED_BY(m_mutex);
    //! BeforeCalls's hook, run once.
    std::function<void()> m_before_calls GUARDED_BY(m_mutex);

    //! SetBlock's facts, by height.
    std::map<int32_t, Block> m_blocks GUARDED_BY(m_mutex);
    //! AddTransaction's views, by height and position in the block.
    std::map<std::pair<int32_t, uint32_t>, TxView> m_txs GUARDED_BY(m_mutex);
    //! The ranges SetGapReason gave a reason other than PENDING, by their lowest height; they do not overlap.
    std::map<int32_t, GapRange> m_gap_reasons GUARDED_BY(m_mutex);

    State m_state GUARDED_BY(m_mutex){State::RUNNING};
    FailReason m_reason GUARDED_BY(m_mutex){FailReason::NONE};
    //! What EditStatus set; getStatus() replaces the fields that are the fake's own.
    RecordStatus m_status GUARDED_BY(m_mutex);
    std::vector<Request> m_requests GUARDED_BY(m_mutex);
    //! The txids markOwn named, oldest first, at most MEMPOOL_MAX_OWN.
    std::deque<uint256> m_own GUARDED_BY(m_mutex);

    // The list of unconfirmed outputs.
    bool m_mempool_on GUARDED_BY(m_mutex){false};
    uint64_t m_epochs GUARDED_BY(m_mutex){0}; //!< how often the list was switched on
    uint64_t m_epoch GUARDED_BY(m_mutex){0};
    uint64_t m_sequence GUARDED_BY(m_mutex){0};
    uint64_t m_forgotten_up_to GUARDED_BY(m_mutex){0};
    uint64_t m_dropped GUARDED_BY(m_mutex){0};
    //! The entries, in the order the list first saw them.
    std::vector<std::shared_ptr<const MempoolEntry>> m_entries GUARDED_BY(m_mutex);
    //! The removals not forgotten, oldest first.
    std::vector<MempoolRemoval> m_list_removals GUARDED_BY(m_mutex);
    MempoolSnapshotRef m_mempool_snapshot GUARDED_BY(m_mutex);
    //! SetMempoolTransaction's views: the node's mempool, as requests find it.
    std::map<uint256, TxView> m_mempool_txs GUARDED_BY(m_mutex);
    std::vector<std::shared_ptr<TxRequest>> m_tx_requests GUARDED_BY(m_mutex);

    const std::shared_ptr<ListenerSet> m_listeners;
};

} // namespace test
} // namespace opreturn

#endif // BITCOIN_TEST_UTIL_OPRETURN_H
