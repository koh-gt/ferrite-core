// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_OPRETURN_MEMPOOLVIEW_H
#define BITCOIN_OPRETURN_MEMPOOLVIEW_H

#include <amount.h>
#include <interfaces/opreturn.h>
#include <optional.h>
#include <primitives/transaction.h>
#include <script/script.h>
#include <sync.h>
#include <threadsafety.h>
#include <uint256.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <set>
#include <thread>
#include <utility>
#include <vector>

class CBlock;
class CTxMemPool;
enum class MemPoolRemovalReason;

namespace interfaces {
class Handler;
} // namespace interfaces

/**
 * The OP_RETURN record's list of unconfirmed outputs: the OP_RETURN outputs of the transactions in the node's
 * mempool, kept in memory only, for the record's readers (OpReturnRecord::getMempoolSnapshot and the members after
 * it, whose comments in interfaces/opreturn.h are the contract this file keeps). The record (opreturn/record.h)
 * owns one MempoolView, starts and stops it with itself, and tells it which blocks with rows it has written.
 *
 * Two classes. MempoolList is the list itself: its entries, the rules that admit, change and remove them, and the
 * snapshots it makes. It has no thread and no lock and touches no object of the node, so that its rules can be
 * tested one step at a time. MempoolView keeps a MempoolList under its mutex, feeds it from the node, and runs the
 * list's thread, opret-mempool.
 *
 * Where the list's changes come from:
 * - The node's validation callbacks, on the scheduler thread, in the order validation made them: a transaction the
 *   mempool took (it joins the list when it has an OP_RETURN output), one it let go (it leaves, with the mempool's
 *   reason), a block connected (the list's transactions it holds become confirming in it) and a block disconnected
 *   (those confirming in it are unconfirmed again). A callback only looks at the transaction or the block and copies
 *   what the list keeps; it takes no node lock.
 * - The list's thread: switching the list on (it registers for the callbacks first and reads the mempool second, so
 *   that no transaction is missed: every change is a set operation, applied in the order validation made it) and
 *   off; one look-up round each MEMPOOL_INTERVAL for the transactions that arrived, which finds the coins they spend
 *   (who paid, the fee); the asks whether the record holds the block of a confirming transaction (at the first
 *   step after it became confirming, and after MEMPOOL_CONFIRM_WAIT); the check that unconfirmed transactions are
 *   still in the mempool (MEMPOOL_GONE_CHECK_INTERVAL); the requests for whole transactions; and every snapshot and
 *   listener call.
 * - The record's worker, after it has published a snapshot of the record that shows a block with rows: the
 *   transactions confirming in that block leave as CONFIRMED. This order is the hand-over of interfaces/opreturn.h
 *   ("The two lists as one"): their outputs are in the record's snapshot before they leave the list's.
 *
 * Threads and locks. The list's mutex guards everything of a MempoolView but its signal of listeners. No thread
 * holds it while it takes another lock, waits for anything, calls the record, a listener or the `done` of a request:
 * so the cheap members of the interface never wait for long (interfaces/opreturn.h). The order of locks is cs_main,
 * then the mempool's lock (mempool.cs), then the list's mutex: the list's thread holds the mempool's lock while it
 * reads the mempool at a switch on, and takes the list's mutex inside to add what it read; it takes cs_main and the
 * mempool's lock for a look-up without the list's mutex. The list and the record call each other only while they
 * hold neither of their mutexes.
 *
 * Costs, all bounded by constants (each named where it is declared):
 * - Memory: at most MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN entries, MEMPOOL_MAX_OUTPUTS +
 *   MEMPOOL_MAX_NEW_OUTPUTS outputs and MEMPOOL_MAX_BYTES + MEMPOOL_MAX_NEW_BYTES bytes of scripts; MEMPOOL_MAX_LATER +
 *   MEMPOOL_MAX_OWN txids kept for later; MEMPOOL_REMOVALS_KEPT removals; MEMPOOL_MAX_OWN txids named by markOwn. A
 *   snapshot copies one pointer per entry and shares the entries. Each change of an entry copies it with its script
 *   heads (entries are immutable), and the old copy stays as long as a snapshot holds it: a reader that keeps an old
 *   snapshot keeps up to the whole list's memory again.
 * - Work per arriving transaction, on the scheduler thread: one pass over its outputs; for one with OP_RETURN
 *   outputs, while MEMPOOL_MAX_NEW wait, only its txid is kept; otherwise its facts are made (one pass over its
 *   inputs and outputs and its sizes, no script copied) with its script heads (at most SCRIPT_HEAD_SIZE bytes each),
 *   then a short hold of the list's mutex.
 * - The node's locks: a look-up holds cs_main and mempool.cs for at most MEMPOOL_LOOKUP_OUTPOINTS coins, and for at
 *   most MEMPOOL_LOOKUP_SLICE plus the reads of MEMPOOL_LOOKUP_INPUTS coins, and makes no other coin; after a hold
 *   longer than MEMPOOL_LOOKUP_SLICE the next one waits twice as long. One look-up round each
 *   MEMPOOL_INTERVAL at most. A switch on holds mempool.cs for one pass over the mempool (the node's -maxmempool
 *   bounds it) that copies at most MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN references and MEMPOOL_MAX_LATER txids; the
 *   arrivals are made after it, and added holding mempool.cs again for one look-up each (as after a round for the
 *   transactions kept for later). The check of MEMPOOL_GONE_CHECK_INTERVAL holds mempool.cs for one look-up of each
 *   unconfirmed entry. Requests for whole transactions are bounded by their callers only (the tab asks for one at a
 *   time): a queue of them makes one look-up after another, each of at most MEMPOOL_LOOKUP_OUTPOINTS coins, so cs_main
 *   is free between them only for the wait after a long one.
 * - Snapshots and listener calls: at most one each MEMPOOL_INTERVAL, besides one at each switch.
 */
namespace opreturn {

//! A transaction with more inputs than this is looked up by the coin of its first input only: who paid is then
//! known and its fee is not, and it is among the first to leave a full list.
static constexpr size_t MEMPOOL_LOOKUP_INPUTS{64};
//! The most coins one look-up finds while it holds cs_main and the mempool's lock: a round of the transactions that
//! arrived, or one piece of a request for a whole transaction (it stops sooner by the rule of MEMPOOL_LOOKUP_SLICE).
//! A transaction's coins are never split in a round.
//! Relayed transactions spend coins of standard scripts, of at most about 200 bytes, so the coins one look-up makes
//! take at most about 1.7 MB; after it, a transaction's coins are padded to one per input (those not looked up are not
//! available) one transaction at a time.
static constexpr size_t MEMPOOL_LOOKUP_OUTPOINTS{5000};
//! A look-up that has held the node's locks this long stops before the next transaction of a round, or the next
//! MEMPOOL_LOOKUP_INPUTS coins of a request, and what it did not look up waits for the next hold: with a coins cache
//! that misses, each coin is a read of the disk, and a count alone does not bound the time. The first of these steps
//! always runs, so that each hold makes progress; a hold lasts at most this plus the reads of MEMPOOL_LOOKUP_INPUTS
//! coins. A look-up that held the node's locks longer than this makes the next one wait twice as long (the record's
//! worker keeps the same rule, record.h).
static constexpr std::chrono::milliseconds MEMPOOL_LOOKUP_SLICE{20};
//! How often the list looks whether the mempool still holds its unconfirmed transactions. One missing at two
//! checks in a row leaves as GONE: a single check could fall between the disconnection of a block and the
//! connection of another that holds the transaction too.
static constexpr std::chrono::seconds MEMPOOL_GONE_CHECK_INTERVAL{60};
//! How often an idle list's thread looks whether it alone still holds its view (MempoolView, made with
//! std::make_shared): it then ends, as the record's worker does when the record's owners let go of it.
static constexpr std::chrono::seconds MEMPOOL_OWNER_CHECK_INTERVAL{1};
//! What a transaction counts, until its look-up, for the script of the coin its first input spends, which its
//! look-up adds to its entry: the longest script a coin that can be spent has (MAX_SCRIPT_SIZE). So the look-up never
//! makes the list pass MEMPOOL_MAX_BYTES + MEMPOOL_MAX_NEW_BYTES.
static constexpr size_t MEMPOOL_PAID_BY_RESERVE{MAX_SCRIPT_SIZE};

/**
 * The list itself. Not thread-safe: MempoolView calls it under its mutex. Every call is bounded by the list's size:
 * at most MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN entries (a map lookup is about ten steps) and
 * MEMPOOL_MAX_LATER + MEMPOOL_MAX_OWN txids kept for later, and Evict sorts the entries once.
 *
 * Its rules (interfaces/opreturn.h states them for readers):
 * - A transaction is "new" until its look-up round has run. A new one is not chosen to leave a full list, since its
 *   fee rate is not known yet. At most MEMPOOL_MAX_NEW are new at a time, and MEMPOOL_MAX_OWN more that markOwn
 *   named; one that arrives while that many wait is kept by its txid, up to MEMPOOL_MAX_LATER of them (up to
 *   MEMPOOL_MAX_LATER + MEMPOOL_MAX_OWN for markOwn's), and taken when a round has made room (TakeLater), while the
 *   mempool still holds it. A transaction is not taken while the list with it would hold more than
 *   MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS outputs or MEMPOOL_MAX_BYTES + MEMPOOL_MAX_NEW_BYTES bytes
 *   (markOwn's is kept for later then). One not kept is counted in `dropped`.
 * - After each round the entries that were looked up are within MEMPOOL_MAX_TXS, MEMPOOL_MAX_OUTPUTS and
 *   MEMPOOL_MAX_BYTES, or the list makes them so: the one with the lowest fee rate leaves first (FULL; an unknown fee
 *   rate is the lowest), the oldest first among equals; one marked as the user's own never leaves this way, and one
 *   that is confirming only when no other can.
 * - Every change has the next sequence number: a new entry, a changed entry (it is made again: entries are
 *   immutable and shared with the snapshots), a removal (remembered, the oldest forgotten beyond
 *   MEMPOOL_REMOVALS_KEPT).
 */
class MempoolList
{
public:
    using Clock = std::chrono::steady_clock;

    //! What the list takes of a transaction that arrives: its entry before its look-up, and how many coins its
    //! look-up finds.
    struct Arrival {
        MempoolEntry entry;
        uint32_t lookups{0};
    };
    //! The arrival of `tx`, first seen at `first_seen` (seconds since 1970); nothing when it has no OP_RETURN output.
    //! Its entry holds the facts a row of the record holds (opreturn::ReadTxRows), its outputs' script heads, and
    //! no block time. Cost: one pass over the inputs and outputs and the transaction's sizes (no copy of an input or
    //! output script), and a copy of the script heads of its OP_RETURN outputs.
    static Optional<Arrival> Look(const CTransaction& tx, int64_t first_seen);

    //! Switches the list on, empty, in a new epoch (never 0), with the sequence at 0 and nothing dropped.
    void SwitchOn(uint64_t epoch);
    //! Switches the list off and forgets every entry and removal. What markOwn named stays.
    void SwitchOff();
    bool On() const { return m_on; }

    //! What became of an arrival.
    enum class Taken : uint8_t {
        TAKEN,    //!< it is in the list, new
        LATER,    //!< it is kept by its txid, to be taken when there is room (TakeLater)
        HELD,     //!< the list held the transaction, or kept it for later, already: nothing changed
        DROPPED,  //!< the list could not keep it, and counts it in `dropped`
        OFF,      //!< the list is off
    };
    //! A transaction the mempool took: taken, kept for later or not kept, by the rules above.
    Taken Add(Arrival arrival);
    //! Whether the list would take this transaction now by the count of new ones (fewer than MEMPOOL_MAX_NEW are
    //! new, or fewer than MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN for one markOwn named): a cheap test before an arrival
    //! is made.
    bool TakesNew(const uint256& txid) const;
    //! Keeps a transaction that arrived, first seen at `first_seen`, by its txid for later; counts it in `dropped`
    //! when MEMPOOL_MAX_LATER are kept already (MEMPOOL_MAX_LATER + MEMPOOL_MAX_OWN for one markOwn named).
    Taken Defer(const uint256& txid, int64_t first_seen);
    //! Counts `n` transactions that the list did not keep in `dropped`.
    void NotKept(uint64_t n);
    //! A transaction kept for later.
    struct Later {
        uint256 txid;
        int64_t first_seen{0};
    };
    //! Keeps the transactions that the read at a switch on found past those it took (`read`, oldest first), as Defer
    //! does, but before those that callbacks kept meanwhile, which the mempool took later.
    void DeferRead(const std::vector<Later>& read);
    //! The transactions kept for later that Add would take now (by the count of new ones), in the order they wait
    //! (markOwn's do not wait for the room of the others, as in Add); they are no longer kept. The caller makes the
    //! arrivals of those the mempool still holds and adds them in that order.
    std::vector<Later> TakeLater();
    //! Whether the list holds the transaction.
    bool Holds(const uint256& txid) const;
    //! Whether the transaction is kept for later.
    bool IsLater(const uint256& txid) const { return m_later_index.count(txid) > 0; }
    size_t LaterCount() const { return m_later_index.size(); }
    //! The txids markOwn remembers.
    std::set<uint256> OwnTxids() const { return {m_own.begin(), m_own.end()}; }
    //! The mempool let the transaction go, for this reason: it leaves (one kept for later is forgotten). A confirming
    //! transaction stays, since a block holds it and the mempool did not (the mempool sends no such event, but the
    //! list does not rely on that).
    void RemovedFromMempool(const uint256& txid, MempoolRemovalReason reason);
    //! A block of the active chain at `height`, with this hash, holds these transactions (sorted): those of the list
    //! become confirming in it, from `now` on; those kept for later are forgotten.
    void BlockConnected(const std::vector<uint256>& sorted_txids, int32_t height, const uint256& hash, Clock::time_point now);
    //! The block with this hash left the active chain: the transactions confirming in it are unconfirmed again.
    void BlockDisconnected(const uint256& hash);
    //! The record has written these blocks (height, hash) and published a snapshot that shows their rows: the
    //! transactions confirming in them leave as CONFIRMED.
    void BlocksWritten(const std::vector<std::pair<int32_t, uint256>>& blocks);

    //! The new transactions that the next look-up round looks up: in the order the list took them, while their
    //! coins come to at most MEMPOOL_LOOKUP_OUTPOINTS, each with the number of its coins.
    std::vector<std::pair<uint256, uint32_t>> NextRound() const;
    //! The round has looked the transaction up: `brief` holds its facts with the coins it spends, or is nothing when
    //! the mempool no longer held it (its removal follows). Either way it is no longer new. `mempool_time` is when the
    //! mempool took it (seconds since 1970; 0: not known): its entry keeps the earlier of that and its first_seen.
    void LookedUp(const uint256& txid, const Optional<TxBrief>& brief, int64_t mempool_time = 0);
    //! The entries that the rule above chooses leave (FULL) until the entries looked up fit the caps.
    void Evict();
    //! Whether a look-up round has work: new transactions wait for it, or transactions kept for later can be taken.
    bool Waiting() const { return m_new_txs > 0 || !m_later.empty(); }

    //! A confirming transaction whose block the record is asked about: once at the first step after the transaction
    //! became confirming in it (the record may have written the block before the list heard of it), and again when it
    //! has been confirming in it for MEMPOOL_CONFIRM_WAIT (`last`).
    struct Due {
        uint256 txid;
        int32_t height{-1};
        uint256 hash;
        bool last{false};
    };
    //! Every confirming transaction that is due at `now`: not asked about its block yet, or confirming in it for
    //! MEMPOOL_CONFIRM_WAIT.
    std::vector<Due> DueConfirming(Clock::time_point now) const;
    //! When the next transaction will be due, if one is confirming.
    Optional<Clock::time_point> NextDue() const;
    //! The record answered for a transaction that was due: it leaves CONFIRMED when the record holds the block; when
    //! it does not, it leaves MINED at the last ask and stays at the first. Nothing happens when it is no longer
    //! confirming in that block.
    void Settle(const Due& due, bool recorded);
    //! The transactions that are not confirming, for the check of MEMPOOL_GONE_CHECK_INTERVAL.
    std::vector<uint256> Unconfirmed() const;
    //! The check found each of `txids` in the mempool or not (`present`, in the same order). One missing at this
    //! check and at the one before leaves as GONE; one found, or confirming meanwhile, starts again.
    void Checked(const std::vector<uint256>& txids, const std::vector<bool>& present);

    //! The program is about to publish this transaction: its entry is the user's own, now or when it arrives, and
    //! never chosen to leave a full list. The last MEMPOOL_MAX_OWN txids named are remembered, whether the list is on
    //! or off; an entry whose txid is forgotten is not the user's own any more.
    void MarkOwn(const uint256& txid);

    //! Whether anything changed since the last snapshot.
    bool Changed() const { return m_changed; }
    //! A snapshot of the list as it stands; null while it is off. Shares the entries and, when no removal came since
    //! the last snapshot, the removals with it.
    MempoolSnapshotRef Snapshot();

    // What the list holds, for tests and the log.
    size_t Transactions() const { return m_held.size(); }
    size_t Outputs() const { return m_outputs; }
    //! The bytes it counts: the script heads of its outputs, and for each transaction the script of the coin its first
    //! input spends, or MEMPOOL_PAID_BY_RESERVE while it is new.
    size_t Bytes() const { return m_bytes; }
    size_t NewTransactions() const { return m_new_txs; }
    uint64_t Dropped() const { return m_dropped; }

private:
    //! What the list keeps of a transaction besides its entry.
    struct Held {
        std::shared_ptr<const MempoolEntry> entry;
        bool is_new{true};
        uint32_t lookups{0};
        size_t bytes{0};           //!< what it counts in Bytes()
        CAmount fee_rate{-1};      //!< per 1000 virtual bytes; -1 while not known
        Clock::time_point since{}; //!< when it became confirming
        bool asked{false};         //!< the record was asked about its block once (the first ask of Due)
        bool missed{false};        //!< the last check of the mempool did not find it
    };
    //! The entries by when the list took them (the sequence number of their arrival), so that a snapshot lists them
    //! in that order.
    using HeldMap = std::map<uint64_t, Held>;

    HeldMap::iterator Find(const uint256& txid);
    //! Makes the entry again with what `change` does to a copy, and gives it the next sequence number.
    void Remake(Held& held, const std::function<void(MempoolEntry&)>& change);
    //! Takes the entry out, and remembers the removal with the next sequence number.
    void Erase(HeldMap::iterator it, MempoolRemovalReason reason, const uint256& block_hash = uint256());
    //! Counts or uncounts an entry in the totals.
    void Count(const Held& held, int sign);
    //! The size of the script heads of an entry's outputs.
    static size_t HeadBytes(const MempoolEntry& entry);
    bool IsOwn(const uint256& txid) const;
    //! Forgets a transaction kept for later; nothing when it is not kept.
    void ForgetLater(const uint256& txid);

    bool m_on{false};
    uint64_t m_epoch{0};
    uint64_t m_sequence{0};
    uint64_t m_forgotten_up_to{0};
    uint64_t m_dropped{0};
    HeldMap m_held;
    std::map<uint256, uint64_t> m_by_txid;
    //! The transactions kept for later, oldest first, and where each is.
    std::list<Later> m_later;
    std::map<uint256, std::list<Later>::iterator> m_later_index;
    std::deque<MempoolRemoval> m_removals;
    //! The removals as the last snapshot shared them; null when a removal came since.
    std::shared_ptr<const std::vector<MempoolRemoval>> m_shared_removals;
    //! The totals of every entry, and of the new ones.
    size_t m_outputs{0};
    size_t m_bytes{0};
    size_t m_new_txs{0};
    size_t m_new_outputs{0};
    size_t m_new_bytes{0};
    size_t m_confirming{0};
    std::deque<uint256> m_own;
    bool m_changed{false};
};

//! What a test can change in a MempoolView. Only the record's test constructor passes it on (RecordTestHooks).
struct MempoolViewTestHooks {
    //! The time the list's rules count with (MEMPOOL_INTERVAL, MEMPOOL_CONFIRM_WAIT, MEMPOOL_GONE_CHECK_INTERVAL, and
    //! the stop of a look-up after MEMPOOL_LOOKUP_SLICE); null: the steady clock. While it is set the list's thread
    //! looks at it every 10 ms.
    std::function<std::chrono::steady_clock::time_point()> now;
    //! Called by the list's thread while it holds cs_main and the mempool's lock, before a look-up of at most this
    //! many coins; its time counts as part of the hold.
    std::function<void(size_t coins)> looking_up;
    //! Called when the record's worker reports the blocks with rows it has written, before the list acts on it.
    std::function<void(const std::vector<std::pair<int32_t, uint256>>& blocks)> blocks_written;
    //! Called by the list's thread, holding no lock, after it made the arrivals of transactions it read from the
    //! mempool (at a switch on, or kept for later) and before it adds those the mempool still holds.
    std::function<void()> arrivals_made;
};

/**
 * The list of unconfirmed outputs as the record runs it: a MempoolList under a mutex, fed by the node's validation
 * callbacks and by the record's worker, and the list's thread. The record forwards the members of
 * interfaces::OpReturnRecord that concern the list, and init's calls (Load, Start, Stop).
 *
 * Made with std::make_shared. The list's thread is started when it is first needed (a switch on, a request) and holds
 * the view while it runs; Stop() leaves it running without touching the node any more, so that it can still answer
 * requests, and End(), which the record calls as it goes, ends it. Should the view's owners let go of it without
 * End(), the thread ends within MEMPOOL_OWNER_CHECK_INTERVAL, and the view goes with it.
 */
class MempoolView : public std::enable_shared_from_this<MempoolView>
{
public:
    //! Whether the record holds the block with this hash at this height: its current snapshot shows the height, and
    //! its tip block's ancestor there has the hash. Called by the list's thread, holding no lock.
    using HoldsBlock = std::function<bool(int32_t height, const uint256& hash)>;

    MempoolView(HoldsBlock holds_block, MempoolViewTestHooks hooks);
    //! Touches no node object and takes no node lock. Joins the list's thread, or detaches it when it runs on it.
    ~MempoolView();

    MempoolView(const MempoolView&) = delete;
    MempoolView& operator=(const MempoolView&) = delete;

    // init's calls, through the record.

    //! init has loaded the record: from now on a switch counts, and `enabled` is the switch at start.
    void Load(bool enabled);
    //! init has started the record: the switch is made (the list is switched on when it is asked to be and there
    //! is a mempool), and later switches are made at once.
    void Start(CTxMemPool* mempool);
    //! The node shuts down (the record's flush(), the first thing Shutdown() does), or the record stops: the list is
    //! switched off for good, the requests that wait are answered (found false), and from the return on the list
    //! touches no node object, so Shutdown() may reset the coins views it read. Waits for the list's thread to finish
    //! what it does; a call on that thread (a listener's) does nothing. A second call does nothing.
    void Stop();
    //! The record goes: the list's thread ends. Touches no node object. Waits for the thread, unless it runs on it.
    void End();
    //! Whether the caller runs on the list's thread.
    bool OnThread() const;

    // The members of interfaces::OpReturnRecord, with their contracts.
    MempoolSnapshotRef getMempoolSnapshot();
    std::unique_ptr<interfaces::Handler> requestMempoolTransaction(const uint256& txid, size_t max_row_script,
                                                                  size_t max_spent_script,
                                                                  std::function<void(bool found, TxView view)> done);
    void markOwn(const uint256& txid);
    void setMempoolEnabled(bool enabled);
    std::unique_ptr<interfaces::Handler> handleMempoolChanged(std::function<void()> fn);

    //! Called by the record's worker after it published a snapshot that shows these blocks (height, hash) with their
    //! rows. Holds the list's mutex for one pass over the list's entries at most, and only while one is confirming.
    void BlocksWritten(const std::vector<std::pair<int32_t, uint256>>& blocks);

    // The node's validation callbacks, through the registered object of the switch `registration` (callbacks of an
    // earlier switch are ignored). Called on the scheduler thread; they take no node lock and never throw.
    void TransactionAdded(const CTransactionRef& tx, uint64_t registration);
    void TransactionRemoved(const CTransactionRef& tx, MemPoolRemovalReason reason, uint64_t registration);
    void BlockConnected(const CBlock& block, int32_t height, const uint256& hash, uint64_t registration);
    void BlockDisconnected(const uint256& hash, uint64_t registration);

    //! A request for a whole transaction (requestMempoolTransaction), shared with its handle.
    struct Request;
    //! What the view registers for the validation callbacks.
    struct Callbacks;
    //! The view's link to its callbacks, which outlives it.
    struct Link;

private:
    using Clock = std::chrono::steady_clock;

    Clock::time_point Now() const;
    //! Starts the list's thread when it does not run yet.
    void EnsureThread() EXCLUSIVE_LOCKS_REQUIRED(m_mutex);
    void ThreadMain(const std::shared_ptr<MempoolView>& self);
    //! The list's thread's work, one step at a time, until End() or until `self` is the last reference to the view.
    void Run(const std::shared_ptr<MempoolView>& self);
    void SwitchOn();
    void SwitchOff(bool for_good);
    //! A transaction read from the mempool, whose arrival is made outside the mempool's lock.
    struct Pending {
        CTransactionRef tx;
        int64_t first_seen{0};
    };
    //! Makes the arrivals of `pending` holding no lock, and adds those the mempool still holds, holding its lock.
    void AddArrivals(CTxMemPool& mempool, const std::vector<Pending>& pending);
    //! One look-up round: the coins of the new transactions (at most MEMPOOL_LOOKUP_OUTPOINTS), the facts made
    //! with them, the eviction; then the transactions kept for later that there is room for now.
    void Round();
    void Timers();
    void Publish();
    void AnswerRequest();
    //! Answers every request that waits with found false.
    void AnswerAll();
    //! Runs `f(begun)` holding cs_main and the mempool's lock, for a look-up of at most `coins` coins, and keeps the
    //! rule of MEMPOOL_LOOKUP_SLICE; `begun` is when the hold began, for GoesOn. False, without calling `f`, once
    //! Shutdown() has reset the coins views: there is nothing to look up in then (Stop() at the node's flush comes
    //! first; this is the second guard).
    template <typename F>
    bool WithNodeLocks(CTxMemPool& mempool, size_t coins, F f);
    //! Inside a hold that began at `begun`: whether the look-up goes on with its next step (a transaction of a round,
    //! MEMPOOL_LOOKUP_INPUTS coins of a request). The first step always does; a later one only while
    //! MEMPOOL_LOOKUP_SLICE has not passed.
    bool GoesOn(Clock::time_point begun, bool first) const;
    //! Waits on the list's thread until the node's locks may be taken again (MEMPOOL_LOOKUP_SLICE); false when the
    //! list stops or ends meanwhile, or the request is withdrawn.
    bool WaitForNextHold(const Request& request);
    //! Calls the listeners, holding no lock.
    void Notify();

    const HoldsBlock m_holds_block;
    const MempoolViewTestHooks m_hooks;

    mutable Mutex m_mutex;
    std::condition_variable m_cv;
    MempoolList m_list GUARDED_BY(m_mutex);
    std::thread m_thread GUARDED_BY(m_mutex);
    CTxMemPool* m_mempool GUARDED_BY(m_mutex){nullptr};
    bool m_loaded GUARDED_BY(m_mutex){false};
    bool m_started GUARDED_BY(m_mutex){false};
    bool m_want_on GUARDED_BY(m_mutex){false};
    bool m_stopping GUARDED_BY(m_mutex){false};
    bool m_stopped GUARDED_BY(m_mutex){false};
    bool m_ending GUARDED_BY(m_mutex){false};
    //! Counts the switches on: callbacks of an earlier registration carry an older count and are ignored.
    uint64_t m_registration GUARDED_BY(m_mutex){0};
    //! What is registered for the validation callbacks; null while nothing is.
    std::shared_ptr<Callbacks> m_callbacks GUARDED_BY(m_mutex);
    MempoolSnapshotRef m_snapshot GUARDED_BY(m_mutex);
    Clock::time_point m_last_publish GUARDED_BY(m_mutex){};
    Clock::time_point m_next_round GUARDED_BY(m_mutex){};
    Clock::time_point m_next_hold GUARDED_BY(m_mutex){};
    Clock::time_point m_next_check GUARDED_BY(m_mutex){};
    std::deque<std::shared_ptr<Request>> m_requests GUARDED_BY(m_mutex);

    std::shared_ptr<Link> m_link;
    struct Signals;
    std::unique_ptr<Signals> m_signals;
};

} // namespace opreturn

#endif // BITCOIN_OPRETURN_MEMPOOLVIEW_H
