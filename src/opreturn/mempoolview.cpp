// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <opreturn/mempoolview.h>

#include <coins.h>
#include <interfaces/handler.h>
#include <opreturn/log.h>
#include <opreturn/names.h>
#include <opreturn/record.h>
#include <opreturn/script.h>
#include <primitives/block.h>
#include <random.h>
#include <txmempool.h>
#include <util/threadnames.h>
#include <util/time.h>
#include <validation.h>
#include <validationinterface.h>

#include <boost/signals2/signal.hpp>

#include <algorithm>
#include <atomic>
#include <exception>
#include <limits>
#include <set>
#include <string>

namespace opreturn {
namespace {

//! The list's reason for a removal that the mempool reports; none for BLOCK, which the mempool never reports (a
//! block's transactions become confirming instead, from the block's callback).
Optional<MempoolRemovalReason> ReasonOf(MemPoolRemovalReason reason)
{
    switch (reason) {
    case MemPoolRemovalReason::EXPIRY:
        return MempoolRemovalReason::EXPIRED;
    case MemPoolRemovalReason::SIZELIMIT:
        return MempoolRemovalReason::SIZE_LIMIT;
    case MemPoolRemovalReason::REORG:
        return MempoolRemovalReason::REORG;
    case MemPoolRemovalReason::CONFLICT:
        return MempoolRemovalReason::CONFLICT;
    case MemPoolRemovalReason::REPLACED:
        return MempoolRemovalReason::REPLACED;
    case MemPoolRemovalReason::BLOCK:
        break;
    }
    return nullopt;
}

//! The fee rate of a transaction in satoshis per 1000 virtual bytes, or -1 while its fee is not known. A known fee is
//! at most MAX_MONEY (ResolveSpentCoins), so the product cannot overflow.
CAmount FeeRateOf(const TxBrief& brief)
{
    if (brief.fee < 0 || brief.vsize == 0) return -1;
    return brief.fee * 1000 / CAmount(brief.vsize);
}

//! Whether a transaction has an OP_RETURN output: a look at the first byte of each output script, nothing more.
bool HasOpReturnOutput(const CTransaction& tx)
{
    return std::any_of(tx.vout.begin(), tx.vout.end(), [](const CTxOut& out) { return IsOpReturn(out.scriptPubKey); });
}

//! A new epoch: random, so that a reader notices a restart, and never 0, which means "no list".
uint64_t NewEpoch()
{
    uint64_t epoch{0};
    while (epoch == 0) epoch = GetRand(std::numeric_limits<uint64_t>::max());
    return epoch;
}

/**
 * The transaction view that requestMempoolTransaction answers with, cut as Record::ReadTransaction cuts a view of the
 * record: each row's script to max_row_script bytes; the scripts of spent coins longer than SPENT_SCRIPT_INLINE_SIZE
 * in input order while they come to at most max_spent_script bytes, and from the first that does not fit on none.
 * `rows` holds the transaction's record with the coins it spends filled in (ResolveSpentCoins), and `coins` those
 * coins with their whole scripts. A row's number is its number among the transaction's rows, as in a block holding it
 * alone.
 */
TxView UnconfirmedView(const CTransaction& tx, const TxRows& rows, const std::vector<Coin>& coins, size_t max_row_script,
                       size_t max_spent_script)
{
    const TxRecord& record = rows.record;
    TxView view;
    view.key = TxKey{-1, 0};
    view.txid = record.txid;
    view.version = record.version;
    view.locktime = record.locktime;
    view.size = record.size;
    view.weight = record.weight;
    view.vsize = record.vsize;
    view.tx_flags = record.tx_flags;
    view.n_pegin = record.n_pegin;
    view.n_pegout = record.n_pegout;
    view.n_kernel = record.n_kernel;
    view.fee = rows.rows.front().brief.fee;
    size_t spent_bytes = 0;
    bool spent_cut = false;
    for (size_t i = 0; i < record.vin.size(); ++i) {
        const TxInRecord& in = record.vin[i];
        TxInView in_view;
        in_view.prevout = in.prevout;
        in_view.script_sig = in.script_sig;
        in_view.sequence = in.sequence;
        in_view.spent_state = in.spent_state;
        in_view.spent = in.coin;
        if (in.spent_state == SpentState::KNOWN) {
            in_view.spent_script_size = in.script_apart > 0 ? in.script_apart : uint32_t(in.coin.out.scriptPubKey.size());
        }
        if (in.script_apart > 0 && !spent_cut) {
            if (in.script_apart > max_spent_script - spent_bytes) {
                spent_cut = true;
            } else {
                spent_bytes += in.script_apart;
                in_view.spent.out.scriptPubKey = coins[i].out.scriptPubKey;
            }
        }
        view.vin.push_back(std::move(in_view));
    }
    for (size_t i = 0; i < tx.vout.size(); ++i) {
        const CScript& script = tx.vout[i].scriptPubKey;
        TxOutView out_view;
        out_view.value = tx.vout[i].nValue;
        out_view.script_size = uint32_t(script.size());
        out_view.is_row = record.vout[i].kind == TxOutRecord::Kind::ROW;
        if (out_view.is_row) {
            out_view.row_n = record.vout[i].row_n;
            out_view.script = CScript(script.begin(), script.begin() + std::min<size_t>(max_row_script, script.size()));
        } else {
            out_view.script = script;
        }
        view.vout.push_back(std::move(out_view));
    }
    return view;
}

//! How many transactions may wait for their look-up when one arrives, and how many may be kept for later: one that
//! markOwn named may pass the bound for the others by MEMPOOL_MAX_OWN and no further, so that both bounds stay
//! constants (interfaces/opreturn.h).
size_t MostNew(bool own) { return MEMPOOL_MAX_NEW + (own ? MEMPOOL_MAX_OWN : 0); }
size_t MostLater(bool own) { return MEMPOOL_MAX_LATER + (own ? MEMPOOL_MAX_OWN : 0); }

} // namespace

// ---- MempoolList ----

Optional<MempoolList::Arrival> MempoolList::Look(const CTransaction& tx, int64_t first_seen)
{
    TxRows rows;
    if (!ReadTxRows(tx, /*pos=*/0, /*commitment=*/-1, /*first_row=*/0, rows, /*whole=*/false)) return nullopt;
    Arrival arrival;
    arrival.entry.tx = rows.rows.front().brief;
    arrival.entry.first_seen = std::max<int64_t>(first_seen, 1);
    for (Row& row : rows.rows) {
        MempoolOutput output;
        output.vout = row.vout;
        output.flags = row.flags;
        output.value = row.value;
        output.script_size = row.script_size;
        output.data_size = row.data_size;
        output.script_prefix = std::move(row.head);
        arrival.entry.outputs.push_back(std::move(output));
    }
    arrival.lookups = tx.vin.size() > MEMPOOL_LOOKUP_INPUTS ? 1U : uint32_t(tx.vin.size());
    return arrival;
}

void MempoolList::SwitchOn(uint64_t epoch)
{
    SwitchOff();
    m_on = true;
    m_epoch = epoch;
}

void MempoolList::SwitchOff()
{
    m_on = false;
    m_epoch = 0;
    m_sequence = 0;
    m_forgotten_up_to = 0;
    m_dropped = 0;
    m_held.clear();
    m_by_txid.clear();
    m_later.clear();
    m_later_index.clear();
    m_removals.clear();
    m_shared_removals.reset();
    m_outputs = m_bytes = m_new_outputs = m_new_bytes = m_new_txs = m_confirming = 0;
    m_changed = true;
}

size_t MempoolList::HeadBytes(const MempoolEntry& entry)
{
    size_t bytes = 0;
    for (const MempoolOutput& output : entry.outputs) bytes += output.script_prefix.size();
    return bytes;
}

void MempoolList::Count(const Held& held, int sign)
{
    const auto add = [sign](size_t& total, size_t value) { total = sign > 0 ? total + value : total - value; };
    add(m_outputs, held.entry->outputs.size());
    add(m_bytes, held.bytes);
    if (held.is_new) {
        add(m_new_txs, 1);
        add(m_new_outputs, held.entry->outputs.size());
        add(m_new_bytes, held.bytes);
    }
    if (held.entry->confirming) add(m_confirming, 1);
}

MempoolList::HeldMap::iterator MempoolList::Find(const uint256& txid)
{
    const auto it = m_by_txid.find(txid);
    return it == m_by_txid.end() ? m_held.end() : m_held.find(it->second);
}

bool MempoolList::Holds(const uint256& txid) const
{
    return m_by_txid.count(txid) > 0;
}

bool MempoolList::IsOwn(const uint256& txid) const
{
    return std::find(m_own.begin(), m_own.end(), txid) != m_own.end();
}

bool MempoolList::TakesNew(const uint256& txid) const
{
    return m_on && m_new_txs < MostNew(IsOwn(txid));
}

void MempoolList::NotKept(uint64_t n)
{
    if (!m_on || n == 0) return;
    m_dropped += n;
    m_changed = true;
}

MempoolList::Taken MempoolList::Defer(const uint256& txid, int64_t first_seen)
{
    if (!m_on) return Taken::OFF;
    if (Holds(txid) || IsLater(txid)) return Taken::HELD;
    if (m_later_index.size() >= MostLater(IsOwn(txid))) {
        NotKept(1);
        return Taken::DROPPED;
    }
    m_later.push_back(Later{txid, first_seen});
    m_later_index.emplace(txid, std::prev(m_later.end()));
    return Taken::LATER;
}

void MempoolList::DeferRead(const std::vector<Later>& read)
{
    // Each one Defer keeps goes from the back of the queue to just before the first one kept until now, so that they
    // come in their own order and before the others.
    const auto first_kept_before = m_later.begin();
    for (const Later& l : read) {
        if (Defer(l.txid, l.first_seen) == Taken::LATER) m_later.splice(first_kept_before, m_later, std::prev(m_later.end()));
    }
}

void MempoolList::ForgetLater(const uint256& txid)
{
    const auto it = m_later_index.find(txid);
    if (it == m_later_index.end()) return;
    m_later.erase(it->second);
    m_later_index.erase(it);
}

std::vector<MempoolList::Later> MempoolList::TakeLater()
{
    std::vector<Later> taken;
    if (!m_on) return taken;
    // Those that Add takes now, in the order they wait: each one taken counts as new for the ones after it, so that
    // none is taken only to be kept for later again (and put behind the others).
    size_t new_txs = m_new_txs;
    for (auto it = m_later.begin(); it != m_later.end() && new_txs < MostNew(/*own=*/true);) {
        if (new_txs >= MostNew(IsOwn(it->txid))) {
            ++it;
            continue;
        }
        ++new_txs;
        taken.push_back(*it);
        m_later_index.erase(it->txid);
        it = m_later.erase(it);
    }
    return taken;
}

MempoolList::Taken MempoolList::Add(Arrival arrival)
{
    if (!m_on) return Taken::OFF;
    MempoolEntry& entry = arrival.entry;
    const uint256 txid = entry.tx.txid;
    if (Holds(txid)) return Taken::HELD;
    // Until its look-up the transaction cannot leave, so the list may stand above its caps by what such
    // transactions hold, and by no more (interfaces/opreturn.h, MEMPOOL_MAX_NEW and the bounds after it). One that
    // arrives while MEMPOOL_MAX_NEW wait is kept for later; markOwn's is taken all the same while fewer than
    // MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN wait.
    const bool own = IsOwn(txid);
    if (m_new_txs >= MostNew(own)) return Defer(txid, entry.first_seen);
    const size_t bytes = HeadBytes(entry) + MEMPOOL_PAID_BY_RESERVE;
    if (m_outputs + entry.outputs.size() > MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS ||
        m_bytes + bytes > MEMPOOL_MAX_BYTES + MEMPOOL_MAX_NEW_BYTES) {
        if (own) return Defer(txid, entry.first_seen);
        ForgetLater(txid);
        NotKept(1);
        return Taken::DROPPED;
    }
    ForgetLater(txid);
    entry.sequence = ++m_sequence;
    entry.own = own;
    entry.confirming = false;
    entry.confirming_height = -1;
    entry.confirming_hash.SetNull();
    entry.tx.block_time = 0;
    Held held;
    held.lookups = arrival.lookups;
    held.bytes = bytes;
    held.entry = std::make_shared<const MempoolEntry>(std::move(entry));
    Count(held, +1);
    m_by_txid.emplace(txid, held.entry->sequence);
    m_held.emplace(held.entry->sequence, std::move(held));
    m_changed = true;
    return Taken::TAKEN;
}

void MempoolList::Remake(Held& held, const std::function<void(MempoolEntry&)>& change)
{
    Count(held, -1);
    MempoolEntry entry = *held.entry;
    change(entry);
    entry.sequence = ++m_sequence;
    held.entry = std::make_shared<const MempoolEntry>(std::move(entry));
    Count(held, +1);
    m_changed = true;
}

void MempoolList::Erase(HeldMap::iterator it, MempoolRemovalReason reason, const uint256& block_hash)
{
    Count(it->second, -1);
    const uint256 txid = it->second.entry->tx.txid;
    m_by_txid.erase(txid);
    m_held.erase(it);
    m_removals.push_back(MempoolRemoval{++m_sequence, txid, reason, block_hash});
    if (m_removals.size() > MEMPOOL_REMOVALS_KEPT) {
        m_forgotten_up_to = m_removals.front().sequence;
        m_removals.pop_front();
    }
    m_shared_removals.reset();
    m_changed = true;
}

void MempoolList::RemovedFromMempool(const uint256& txid, MempoolRemovalReason reason)
{
    ForgetLater(txid);
    const auto it = Find(txid);
    if (it == m_held.end()) return;
    // A block holds a confirming transaction, and the mempool let it go without an event; an event for it describes
    // a time before the block, which the list has already passed.
    if (it->second.entry->confirming) return;
    Erase(it, reason);
}

void MempoolList::BlockConnected(const std::vector<uint256>& sorted_txids, int32_t height, const uint256& hash,
                                 Clock::time_point now)
{
    for (auto it = m_later.begin(); it != m_later.end();) {
        if (std::binary_search(sorted_txids.begin(), sorted_txids.end(), it->txid)) {
            m_later_index.erase(it->txid);
            it = m_later.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& held : m_held) {
        const MempoolEntry& entry = *held.second.entry;
        if (!std::binary_search(sorted_txids.begin(), sorted_txids.end(), entry.tx.txid)) continue;
        if (entry.confirming && entry.confirming_hash == hash) continue;
        held.second.since = now;
        held.second.asked = false;
        held.second.missed = false;
        Remake(held.second, [&](MempoolEntry& e) {
            e.confirming = true;
            e.confirming_height = height;
            e.confirming_hash = hash;
        });
    }
}

void MempoolList::BlockDisconnected(const uint256& hash)
{
    if (m_confirming == 0) return;
    for (auto& held : m_held) {
        const MempoolEntry& entry = *held.second.entry;
        if (!entry.confirming || entry.confirming_hash != hash) continue;
        Remake(held.second, [](MempoolEntry& e) {
            e.confirming = false;
            e.confirming_height = -1;
            e.confirming_hash.SetNull();
        });
    }
}

void MempoolList::BlocksWritten(const std::vector<std::pair<int32_t, uint256>>& blocks)
{
    if (m_confirming == 0) return;
    std::set<uint256> hashes;
    for (const auto& block : blocks) hashes.insert(block.second);
    for (auto it = m_held.begin(); it != m_held.end();) {
        const MempoolEntry& entry = *it->second.entry;
        if (entry.confirming && hashes.count(entry.confirming_hash)) {
            const uint256 hash = entry.confirming_hash;
            Erase(it++, MempoolRemovalReason::CONFIRMED, hash);
        } else {
            ++it;
        }
    }
}

std::vector<std::pair<uint256, uint32_t>> MempoolList::NextRound() const
{
    std::vector<std::pair<uint256, uint32_t>> round;
    size_t coins = 0;
    for (const auto& held : m_held) {
        if (!held.second.is_new) continue;
        // A transaction's coins are never split; the first always fits, having at most MEMPOOL_LOOKUP_INPUTS.
        if (!round.empty() && coins + held.second.lookups > MEMPOOL_LOOKUP_OUTPOINTS) break;
        coins += held.second.lookups;
        round.emplace_back(held.second.entry->tx.txid, held.second.lookups);
    }
    return round;
}

void MempoolList::LookedUp(const uint256& txid, const Optional<TxBrief>& brief, int64_t mempool_time)
{
    const auto it = Find(txid);
    if (it == m_held.end() || !it->second.is_new) return;
    Held& held = it->second;
    Count(held, -1);
    held.is_new = false;
    held.bytes = HeadBytes(*held.entry);
    Count(held, +1);
    if (!brief) return; // left the mempool meanwhile: its fee rate stays unknown, and its removal follows
    held.fee_rate = FeeRateOf(*brief);
    Remake(held, [&](MempoolEntry& entry) {
        entry.tx = *brief;
        entry.tx.block_time = 0;
        // The earlier of the two: a transaction that the mempool loaded at a start (mempool.dat) reached the list by
        // its callback, with the time of the call, and its look-up finds when the mempool took it before the restart.
        if (mempool_time > 0) entry.first_seen = std::min(entry.first_seen, mempool_time);
    });
    // The script of the coin its first input spends replaces what it counted for it until now.
    Count(held, -1);
    held.bytes = HeadBytes(*held.entry) + held.entry->tx.paid_by.size();
    Count(held, +1);
}

void MempoolList::Evict()
{
    // The totals of the entries that were looked up: the new ones cannot leave, and stand above the caps by at most
    // what Add let them.
    const auto over = [&]() {
        return m_held.size() - m_new_txs > MEMPOOL_MAX_TXS || m_outputs - m_new_outputs > MEMPOOL_MAX_OUTPUTS ||
               m_bytes - m_new_bytes > MEMPOOL_MAX_BYTES;
    };
    if (!over()) return;
    std::vector<HeldMap::iterator> candidates;
    for (auto it = m_held.begin(); it != m_held.end(); ++it) {
        if (!it->second.is_new && !it->second.entry->own) candidates.push_back(it);
    }
    // First those not confirming, then the lowest fee rate (an unknown one, -1, is the lowest), then the oldest: the
    // map's key is the sequence number of the arrival.
    std::sort(candidates.begin(), candidates.end(), [](const HeldMap::iterator& a, const HeldMap::iterator& b) {
        const bool a_confirming = a->second.entry->confirming;
        const bool b_confirming = b->second.entry->confirming;
        if (a_confirming != b_confirming) return b_confirming;
        if (a->second.fee_rate != b->second.fee_rate) return a->second.fee_rate < b->second.fee_rate;
        return a->first < b->first;
    });
    for (const HeldMap::iterator& it : candidates) {
        if (!over()) break;
        // Also a confirming transaction leaves for FULL with no block hash: a removal names one for CONFIRMED and
        // MINED only.
        Erase(it, MempoolRemovalReason::FULL);
        ++m_dropped;
    }
}

std::vector<MempoolList::Due> MempoolList::DueConfirming(Clock::time_point now) const
{
    std::vector<Due> due;
    if (m_confirming == 0) return due;
    for (const auto& held : m_held) {
        const MempoolEntry& entry = *held.second.entry;
        if (!entry.confirming) continue;
        const bool last = now - held.second.since >= MEMPOOL_CONFIRM_WAIT;
        if (last || !held.second.asked) due.push_back(Due{entry.tx.txid, entry.confirming_height, entry.confirming_hash, last});
    }
    return due;
}

Optional<MempoolList::Clock::time_point> MempoolList::NextDue() const
{
    Optional<Clock::time_point> next;
    if (m_confirming == 0) return next;
    for (const auto& held : m_held) {
        if (!held.second.entry->confirming) continue;
        const Clock::time_point due = held.second.asked ? held.second.since + MEMPOOL_CONFIRM_WAIT : held.second.since;
        if (!next || due < *next) next = due;
    }
    return next;
}

void MempoolList::Settle(const Due& due, bool recorded)
{
    const auto it = Find(due.txid);
    if (it == m_held.end() || !it->second.entry->confirming || it->second.entry->confirming_hash != due.hash) return;
    if (recorded) {
        Erase(it, MempoolRemovalReason::CONFIRMED, due.hash);
    } else if (due.last) {
        Erase(it, MempoolRemovalReason::MINED, due.hash);
    } else {
        // Not written yet, as usual: the record's report lets it go, or the last ask does.
        it->second.asked = true;
    }
}

std::vector<uint256> MempoolList::Unconfirmed() const
{
    std::vector<uint256> txids;
    for (const auto& held : m_held) {
        if (!held.second.entry->confirming) txids.push_back(held.second.entry->tx.txid);
    }
    return txids;
}

void MempoolList::Checked(const std::vector<uint256>& txids, const std::vector<bool>& present)
{
    for (size_t i = 0; i < txids.size() && i < present.size(); ++i) {
        const auto it = Find(txids[i]);
        if (it == m_held.end()) continue;
        Held& held = it->second;
        if (held.entry->confirming || present[i]) {
            held.missed = false;
        } else if (held.missed) {
            Erase(it, MempoolRemovalReason::GONE);
        } else {
            held.missed = true;
        }
    }
}

void MempoolList::MarkOwn(const uint256& txid)
{
    // A txid named again counts as named last.
    m_own.erase(std::remove(m_own.begin(), m_own.end(), txid), m_own.end());
    m_own.push_back(txid);
    if (m_own.size() > MEMPOOL_MAX_OWN) {
        const uint256 forgotten = m_own.front();
        m_own.pop_front();
        const auto it = Find(forgotten);
        if (it != m_held.end() && it->second.entry->own) Remake(it->second, [](MempoolEntry& e) { e.own = false; });
    }
    const auto it = Find(txid);
    if (it != m_held.end() && !it->second.entry->own) Remake(it->second, [](MempoolEntry& e) { e.own = true; });
}

MempoolSnapshotRef MempoolList::Snapshot()
{
    m_changed = false;
    if (!m_on) return nullptr;
    auto snapshot = std::make_shared<MempoolSnapshot>();
    snapshot->entries.reserve(m_held.size());
    for (const auto& held : m_held) snapshot->entries.push_back(held.second.entry);
    if (!m_shared_removals) {
        m_shared_removals = std::make_shared<const std::vector<MempoolRemoval>>(m_removals.begin(), m_removals.end());
    }
    snapshot->removals = m_shared_removals;
    snapshot->epoch = m_epoch;
    snapshot->sequence = m_sequence;
    snapshot->forgotten_up_to = m_forgotten_up_to;
    snapshot->dropped = m_dropped;
    snapshot->outputs = uint32_t(m_outputs);
    return snapshot;
}

// ---- MempoolView ----

struct MempoolView::Request {
    uint256 txid;
    size_t max_row_script{0};
    size_t max_spent_script{0};
    std::function<void(bool found, TxView view)> done;
    //! Set by the release of the handle.
    std::atomic<bool> withdrawn{false};
};

//! The link from the registered callbacks to the view: the view cuts it as it goes, so that a callback that comes
//! later reaches nothing.
struct MempoolView::Link {
    Mutex mutex;
    MempoolView* view GUARDED_BY(mutex){nullptr};
};

//! What the view registers for the node's validation callbacks, once each time the list is switched on.
struct MempoolView::Callbacks final : public CValidationInterface {
    Callbacks(std::shared_ptr<Link> link, uint64_t registration) : m_link(std::move(link)), m_registration(registration) {}

    void TransactionAddedToMempool(const CTransactionRef& tx, uint64_t) override
    {
        Call([&](MempoolView& view) { view.TransactionAdded(tx, m_registration); });
    }
    void TransactionRemovedFromMempool(const CTransactionRef& tx, MemPoolRemovalReason reason, uint64_t) override
    {
        Call([&](MempoolView& view) { view.TransactionRemoved(tx, reason, m_registration); });
    }
    void BlockConnected(const std::shared_ptr<const CBlock>& block, const CBlockIndex* index) override
    {
        Call([&](MempoolView& view) { view.BlockConnected(*block, index->nHeight, index->GetBlockHash(), m_registration); });
    }
    void BlockDisconnected(const std::shared_ptr<const CBlock>&, const CBlockIndex* index) override
    {
        Call([&](MempoolView& view) { view.BlockDisconnected(index->GetBlockHash(), m_registration); });
    }

private:
    //! An exception must not leave a callback: it would end the scheduler's thread, and with it the program.
    template <typename F>
    void Call(F f)
    {
        try {
            LOCK(m_link->mutex);
            if (m_link->view) f(*m_link->view);
        } catch (...) {
        }
    }

    const std::shared_ptr<Link> m_link;
    const uint64_t m_registration;
};

struct MempoolView::Signals {
    boost::signals2::signal<void()> changed;
};

MempoolView::MempoolView(HoldsBlock holds_block, MempoolViewTestHooks hooks)
    : m_holds_block(std::move(holds_block)), m_hooks(std::move(hooks)), m_link(std::make_shared<Link>()),
      m_signals(std::make_unique<Signals>())
{
    LOCK(m_link->mutex);
    m_link->view = this;
}

MempoolView::~MempoolView()
{
    End();
    // A callback that runs has the link's mutex: it ends before the view goes.
    LOCK(m_link->mutex);
    m_link->view = nullptr;
}

MempoolView::Clock::time_point MempoolView::Now() const
{
    return m_hooks.now ? m_hooks.now() : Clock::now();
}

void MempoolView::EnsureThread()
{
    if (m_thread.joinable() || m_ending) return;
    // The thread holds the view while it runs, as the record's worker holds the record: should the last other
    // reference go on this thread (a request's `done` that held the record), the view outlives the call.
    std::shared_ptr<MempoolView> self = shared_from_this();
    m_thread = std::thread([this, self = std::move(self)]() mutable {
        ThreadMain(self);
        // Last: when nothing else holds the view any more, it goes here, and nothing of it is used after this.
        self.reset();
    });
}

bool MempoolView::OnThread() const
{
    LOCK(m_mutex);
    return m_thread.joinable() && m_thread.get_id() == std::this_thread::get_id();
}

void MempoolView::ThreadMain(const std::shared_ptr<MempoolView>& self)
{
    util::ThreadRename(std::string{MEMPOOL_THREAD_NAME});
    try {
        Run(self);
    } catch (...) {
        // No step throws in a node program: a lack of memory ends the program there (init sets a handler for it), and
        // nothing else here throws. A test's hook does, and so could code changed later: the list is then stopped for
        // good, as by Stop(): the record and the node go on, listeners hear that it is off, and callbacks that still
        // come change nothing. m_stopped is set only once the callbacks are unregistered, since Stop() returns on it.
        {
            LOCK(m_mutex);
            m_stopping = true;
        }
        try {
            SwitchOff(/*for_good=*/true);
        } catch (...) {
        }
        {
            LOCK(m_mutex);
            m_stopped = true;
        }
        m_cv.notify_all();
        // Then, as after a stop, the thread stays until End() to answer later requests "not found" (`done` is called
        // once for every request); only a second failure ends it early.
        try {
            Run(self);
        } catch (...) {
        }
    }
    // Every request that still waits is answered, as at a stop.
    AnswerAll();
    m_cv.notify_all();
}

void MempoolView::Load(bool enabled)
{
    LOCK(m_mutex);
    if (m_loaded || m_stopping) return;
    m_loaded = true;
    m_want_on = enabled;
}

void MempoolView::Start(CTxMemPool* mempool)
{
    {
        LOCK(m_mutex);
        if (!m_loaded || m_started || m_stopping) return;
        m_started = true;
        m_mempool = mempool;
        if (m_want_on && m_mempool) EnsureThread();
    }
    m_cv.notify_all();
}

void MempoolView::Stop()
{
    if (OnThread()) return;
    WAIT_LOCK(m_mutex, lock);
    m_stopping = true;
    if (!m_thread.joinable()) {
        // The thread never ran: nothing is registered, kept or asked for.
        m_stopped = true;
        return;
    }
    m_cv.notify_all();
    m_cv.wait(lock, [&]() EXCLUSIVE_LOCKS_REQUIRED(m_mutex) { return m_stopped || m_ending; });
}

void MempoolView::End()
{
    std::thread thread;
    {
        LOCK(m_mutex);
        m_ending = true;
        thread = std::move(m_thread);
    }
    m_cv.notify_all();
    if (!thread.joinable()) return;
    if (thread.get_id() == std::this_thread::get_id()) {
        thread.detach();
    } else {
        thread.join();
    }
}

void MempoolView::Run(const std::shared_ptr<MempoolView>& self)
{
    enum class Step { END, STOP, SWITCH_ON, SWITCH_OFF, PUBLISH, TIMERS, ROUND, REQUEST };
    while (true) {
        Step step;
        {
            WAIT_LOCK(m_mutex, lock);
            while (true) {
                const Clock::time_point now = Now();
                const bool on = m_list.On();
                // Ended, or let go of by its owners without End(): no one can ask anything of the list any more.
                if (m_ending || self.use_count() == 1) {
                    step = Step::END;
                    break;
                }
                if (m_stopping && !m_stopped) {
                    step = Step::STOP;
                    break;
                }
                if (m_started && !m_stopped && m_want_on && m_mempool && !on) {
                    step = Step::SWITCH_ON;
                    break;
                }
                if (m_started && !m_stopped && !m_want_on && on) {
                    step = Step::SWITCH_OFF;
                    break;
                }
                const Optional<Clock::time_point> due = m_list.NextDue();
                const bool check = on && m_list.Transactions() > 0;
                if (on && m_list.Changed() && now >= m_last_publish + MEMPOOL_INTERVAL) {
                    step = Step::PUBLISH;
                    break;
                }
                if (on && ((due && *due <= now) || (check && now >= m_next_check))) {
                    step = Step::TIMERS;
                    break;
                }
                if (on && m_list.Waiting() && now >= m_next_round && now >= m_next_hold) {
                    step = Step::ROUND;
                    break;
                }
                if (!m_requests.empty()) {
                    step = Step::REQUEST;
                    break;
                }
                // Nothing is due: wait until something is, or for a call to wake the thread; at the latest until the
                // next look whether the owners still hold the view (nothing wakes the thread when they let go).
                Clock::time_point wake = Clock::now() + MEMPOOL_OWNER_CHECK_INTERVAL;
                if (on && m_list.Changed()) wake = std::min(wake, m_last_publish + MEMPOOL_INTERVAL);
                if (on && m_list.Waiting()) wake = std::min(wake, std::max(m_next_round, m_next_hold));
                if (due) wake = std::min(wake, *due);
                if (check) wake = std::min(wake, m_next_check);
                if (m_hooks.now) {
                    // The test's clock moves as the test says: it is looked at often.
                    m_cv.wait_for(lock, std::chrono::milliseconds{10});
                } else {
                    m_cv.wait_until(lock, wake);
                }
            }
        }
        switch (step) {
        case Step::END:
            return;
        case Step::STOP:
            SwitchOff(/*for_good=*/true);
            AnswerAll();
            {
                LOCK(m_mutex);
                m_stopped = true;
            }
            m_cv.notify_all();
            break;
        case Step::SWITCH_ON:
            SwitchOn();
            break;
        case Step::SWITCH_OFF:
            SwitchOff(/*for_good=*/false);
            break;
        case Step::PUBLISH:
            Publish();
            break;
        case Step::TIMERS:
            Timers();
            break;
        case Step::ROUND:
            Round();
            break;
        case Step::REQUEST:
            AnswerRequest();
            break;
        }
    }
}

void MempoolView::SwitchOn()
{
    CTxMemPool* mempool;
    std::shared_ptr<Callbacks> callbacks;
    uint64_t registration;
    {
        LOCK(m_mutex);
        mempool = m_mempool;
        registration = ++m_registration;
        m_list.SwitchOn(NewEpoch());
        callbacks = std::make_shared<Callbacks>(m_link, registration);
        m_callbacks = callbacks;
        const Clock::time_point now = Now();
        m_next_round = now;
        m_next_check = now + MEMPOOL_GONE_CHECK_INTERVAL;
    }
    // Registered first and read second, so that no change of the mempool is missed: a change made before the read is
    // in what it reads, and its callback, which may come after the read, changes nothing then (each is a set
    // operation, applied in the order validation made them).
    RegisterSharedValidationInterface(callbacks);
    // One pass over the mempool, oldest first, while the mempool's lock (not cs_main) is held, so that what it reads
    // is one state of the mempool. It copies only references: to as many transactions with OP_RETURN outputs as the
    // list takes new (and to markOwn's), then the txids and times of at most MEMPOOL_MAX_LATER more; the rest are
    // counted. Their arrivals are made after the lock is released (AddArrivals).
    std::set<uint256> own;
    size_t room;
    {
        LOCK(m_mutex);
        own = m_list.OwnTxids();
        room = MEMPOOL_MAX_NEW - std::min(MEMPOOL_MAX_NEW, m_list.NewTransactions());
    }
    std::vector<Pending> pending;
    std::vector<MempoolList::Later> later;
    int64_t not_kept{0};
    {
        LOCK(mempool->cs);
        for (const CTxMemPoolEntry& in_pool : mempool->mapTx.get<entry_time>()) {
            const CTransaction& tx = in_pool.GetTx();
            if (!HasOpReturnOutput(tx)) continue;
            // The time the mempool took it (kept in mempool.dat across a restart).
            const int64_t first_seen = count_seconds(in_pool.GetTime());
            if (pending.size() < room || own.count(tx.GetHash())) {
                pending.push_back(Pending{in_pool.GetSharedTx(), first_seen});
            } else if (later.size() < MEMPOOL_MAX_LATER) {
                later.push_back(MempoolList::Later{tx.GetHash(), first_seen});
            } else {
                ++not_kept;
            }
        }
    }
    AddArrivals(*mempool, pending);
    int64_t taken, kept_later, dropped;
    {
        LOCK(m_mutex);
        m_list.DeferRead(later);
        m_list.NotKept(uint64_t(not_kept));
        taken = int64_t(m_list.Transactions());
        kept_later = int64_t(m_list.LaterCount());
        dropped = int64_t(m_list.Dropped());
    }
    Log(LogEvent::MEMPOOL_ON, taken, kept_later, dropped);
    // A switch is published at once, not after MEMPOOL_INTERVAL.
    Publish();
}

void MempoolView::SwitchOff(bool for_good)
{
    std::shared_ptr<Callbacks> callbacks;
    bool was_on;
    {
        LOCK(m_mutex);
        was_on = m_list.On();
        // Callbacks of the old registration that still run carry an older count and change nothing.
        ++m_registration;
        callbacks = std::move(m_callbacks);
        m_callbacks.reset();
        m_list.SwitchOff();
        m_snapshot = nullptr;
        if (for_good) m_want_on = false;
    }
    if (callbacks) UnregisterSharedValidationInterface(callbacks);
    if (!was_on) return;
    Log(LogEvent::MEMPOOL_OFF);
    Notify();
}

void MempoolView::Publish()
{
    int64_t transactions, outputs, dropped;
    {
        LOCK(m_mutex);
        m_snapshot = m_list.Snapshot();
        m_last_publish = Now();
        transactions = int64_t(m_list.Transactions());
        outputs = int64_t(m_list.Outputs());
        dropped = int64_t(m_list.Dropped());
    }
    Log(LogEvent::MEMPOOL_LIST, transactions, outputs, dropped);
    Notify();
}

void MempoolView::Notify()
{
    m_signals->changed();
}

template <typename F>
bool MempoolView::WithNodeLocks(CTxMemPool& mempool, size_t coins, F f)
{
    Clock::duration held;
    {
        LOCK2(cs_main, mempool.cs);
        if (!::ChainstateActive().CanFlushToDisk()) return false;
        const Clock::time_point begun = Clock::now();
        const Clock::time_point begun_for_rules = Now();
        if (m_hooks.looking_up) m_hooks.looking_up(coins);
        f(begun_for_rules);
        held = Clock::now() - begun;
    }
    // The rule of MEMPOOL_LOOKUP_SLICE, so that validation and the node's other users of cs_main are not starved.
    if (held > MEMPOOL_LOOKUP_SLICE) {
        Log(LogEvent::CS_MAIN_HELD, std::chrono::duration_cast<std::chrono::milliseconds>(held).count());
        LOCK(m_mutex);
        m_next_hold = Now() + 2 * held;
    }
    return true;
}

bool MempoolView::GoesOn(Clock::time_point begun, bool first) const
{
    return first || Now() - begun < MEMPOOL_LOOKUP_SLICE;
}

void MempoolView::AddArrivals(CTxMemPool& mempool, const std::vector<Pending>& pending)
{
    // The arrivals are made holding no lock (the cost of each is its transaction's size). They are added holding the
    // mempool's lock, and only while the mempool still holds them: a transaction it let go of meanwhile, whose
    // removal callback may have come already, is not added.
    std::vector<MempoolList::Arrival> arrivals;
    for (const Pending& p : pending) {
        if (Optional<MempoolList::Arrival> arrival = MempoolList::Look(*p.tx, p.first_seen)) arrivals.push_back(std::move(*arrival));
    }
    if (arrivals.empty()) return;
    if (m_hooks.arrivals_made) m_hooks.arrivals_made();
    {
        LOCK(mempool.cs);
        LOCK(m_mutex);
        for (MempoolList::Arrival& arrival : arrivals) {
            if (mempool.exists(arrival.entry.tx.txid)) m_list.Add(std::move(arrival));
        }
    }
    m_cv.notify_all();
}

void MempoolView::Round()
{
    std::vector<std::pair<uint256, uint32_t>> round;
    CTxMemPool* mempool;
    {
        LOCK(m_mutex);
        round = m_list.NextRound();
        m_next_round = Now() + MEMPOOL_INTERVAL;
        mempool = m_mempool;
    }
    if (!round.empty()) {
        // Each transaction of the round, when the mempool took it, and the coins it spends, from the mempool and the
        // chainstate: one hold of the node's locks for at most MEMPOOL_LOOKUP_OUTPOINTS coins, and only those coins
        // are made in it. A coin not found stays cleared. By the rule of MEMPOOL_LOOKUP_SLICE the hold may end before
        // the round's last transaction (`reached` of them looked up): the others stay new, for the next round.
        std::vector<CTransactionRef> txs(round.size());
        std::vector<int64_t> pooled(round.size(), 0);
        std::vector<std::vector<Coin>> coins(round.size());
        size_t looked_up = 0;
        for (const auto& item : round) looked_up += item.second;
        size_t reached = 0;
        const bool looked = WithNodeLocks(*mempool, looked_up, [&](Clock::time_point begun) EXCLUSIVE_LOCKS_REQUIRED(::cs_main, mempool->cs) {
            CCoinsViewMemPool view(&::ChainstateActive().CoinsTip(), *mempool);
            for (; reached < round.size() && GoesOn(begun, reached == 0); ++reached) {
                const size_t i = reached;
                const auto in_pool = mempool->mapTx.find(round[i].first);
                if (in_pool == mempool->mapTx.end()) continue;
                txs[i] = in_pool->GetSharedTx();
                pooled[i] = count_seconds(in_pool->GetTime());
                coins[i].resize(std::min<size_t>(round[i].second, txs[i]->vin.size()));
                for (size_t j = 0; j < coins[i].size(); ++j) {
                    Coin coin;
                    if (view.GetCoin(txs[i]->vin[j].prevout, coin)) coins[i][j] = std::move(coin);
                }
            }
        });
        // The node shuts down: the transactions stay waiting, and the list stops.
        if (!looked) return;
        // The facts with the coins, worked out as the record works them out for a block (ResolveSpentCoins), one
        // transaction at a time and holding no lock: its coins are padded to one per input (the inputs after
        // MEMPOOL_LOOKUP_INPUTS not available) only for its own turn.
        std::vector<Optional<TxBrief>> briefs(round.size());
        for (size_t i = 0; i < reached; ++i) {
            TxRows rows;
            if (!txs[i] || !ReadTxRows(*txs[i], /*pos=*/0, /*commitment=*/-1, /*first_row=*/0, rows)) continue;
            coins[i].resize(txs[i]->vin.size());
            ResolveSpentCoins(rows.record, rows.rows.front().brief, &coins[i]);
            std::vector<Coin>().swap(coins[i]);
            briefs[i] = rows.rows.front().brief;
            txs[i].reset();
        }
        LOCK(m_mutex);
        for (size_t i = 0; i < reached; ++i) m_list.LookedUp(round[i].first, briefs[i], pooled[i]);
        m_list.Evict();
    }
    // The transactions kept for later that there is room for now: their arrivals, as at a switch on.
    std::vector<MempoolList::Later> later;
    {
        LOCK(m_mutex);
        later = m_list.TakeLater();
    }
    if (later.empty()) return;
    std::vector<Pending> pending;
    {
        LOCK(mempool->cs);
        for (const MempoolList::Later& l : later) {
            if (CTransactionRef tx = mempool->get(l.txid)) pending.push_back(Pending{std::move(tx), l.first_seen});
        }
    }
    AddArrivals(*mempool, pending);
}

void MempoolView::Timers()
{
    std::vector<MempoolList::Due> due;
    std::vector<uint256> check;
    CTxMemPool* mempool;
    {
        LOCK(m_mutex);
        const Clock::time_point now = Now();
        due = m_list.DueConfirming(now);
        if (now >= m_next_check) {
            check = m_list.Unconfirmed();
            m_next_check = now + MEMPOOL_GONE_CHECK_INTERVAL;
        }
        mempool = m_mempool;
    }
    // The record says whether it holds the block of each confirming transaction that is due: once right after the
    // transaction became confirming (when the record wrote the block before the list heard of it, its report came
    // too early, and this ask lets the transaction go), and once more after MEMPOOL_CONFIRM_WAIT. It answers from its
    // current snapshot, so a transaction that leaves as CONFIRMED here does so after a snapshot of the record that
    // shows its rows. Cost: at most two asks per transaction and block, each the record's mutex and one
    // GetAncestor.
    std::vector<bool> recorded;
    for (const MempoolList::Due& d : due) recorded.push_back(m_holds_block(d.height, d.hash));
    // MEMPOOL_GONE_CHECK_INTERVAL: one look-up of each txid in the mempool.
    std::vector<bool> present;
    if (!check.empty()) {
        LOCK(mempool->cs);
        for (const uint256& txid : check) present.push_back(mempool->exists(txid));
    }
    LOCK(m_mutex);
    for (size_t i = 0; i < due.size(); ++i) m_list.Settle(due[i], recorded[i]);
    m_list.Checked(check, present);
}

bool MempoolView::WaitForNextHold(const Request& request)
{
    WAIT_LOCK(m_mutex, lock);
    while (true) {
        if (m_ending || m_stopping || request.withdrawn) return false;
        const Clock::time_point now = Now();
        if (now >= m_next_hold) return true;
        if (m_hooks.now) {
            m_cv.wait_for(lock, std::chrono::milliseconds{10});
        } else {
            m_cv.wait_until(lock, m_next_hold);
        }
    }
}

void MempoolView::AnswerRequest()
{
    std::shared_ptr<Request> request;
    CTxMemPool* mempool{nullptr};
    {
        LOCK(m_mutex);
        if (m_requests.empty()) return;
        request = m_requests.front();
        m_requests.pop_front();
        if (m_list.On() && !m_stopping) mempool = m_mempool;
    }
    // One withdrawn before its turn is dropped, here, without a look-up.
    if (request->withdrawn) return;
    bool found = false;
    TxView view;
    try {
        if (mempool) {
            CTransactionRef tx;
            {
                LOCK(mempool->cs);
                tx = mempool->get(request->txid);
            }
            TxRows rows;
            if (tx && ReadTxRows(*tx, /*pos=*/0, /*commitment=*/-1, /*first_row=*/0, rows)) {
                // Every coin it spends, at most MEMPOOL_LOOKUP_OUTPOINTS in one hold, MEMPOOL_LOOKUP_INPUTS at a time
                // by the rule of MEMPOOL_LOOKUP_SLICE (the next hold goes on where this one stopped); a request
                // withdrawn meanwhile stops after the look-up it is in, and one that the list's stop meets is answered
                // "not found".
                std::vector<Coin> coins(tx->vin.size());
                bool complete = true;
                size_t next = 0;
                while (next < tx->vin.size() && complete) {
                    complete = WaitForNextHold(*request);
                    if (!complete) break;
                    const size_t begin = next;
                    const size_t end = std::min(tx->vin.size(), begin + MEMPOOL_LOOKUP_OUTPOINTS);
                    complete = WithNodeLocks(*mempool, end - begin, [&](Clock::time_point begun) EXCLUSIVE_LOCKS_REQUIRED(::cs_main, mempool->cs) {
                        CCoinsViewMemPool coins_view(&::ChainstateActive().CoinsTip(), *mempool);
                        while (next < end && GoesOn(begun, next == begin)) {
                            for (const size_t step_end = std::min(end, next + MEMPOOL_LOOKUP_INPUTS); next < step_end; ++next) {
                                Coin coin;
                                if (coins_view.GetCoin(tx->vin[next].prevout, coin)) coins[next] = std::move(coin);
                            }
                        }
                    });
                }
                if (request->withdrawn) return;
                if (complete) {
                    ResolveSpentCoins(rows.record, rows.rows.front().brief, &coins);
                    view = UnconfirmedView(*tx, rows, coins, request->max_row_script, request->max_spent_script);
                    found = true;
                }
            }
        }
    } catch (...) {
        // The look-up threw (see ThreadMain): the request it was for is answered "not found" before the thread goes
        // to its failure path, so that `done` is called once for it too.
        if (!request->withdrawn) {
            try {
                request->done(false, TxView());
            } catch (...) {
            }
        }
        throw;
    }
    if (request->withdrawn) return;
    try {
        request->done(found, std::move(view));
    } catch (...) {
    }
}

void MempoolView::AnswerAll()
{
    std::deque<std::shared_ptr<Request>> requests;
    {
        LOCK(m_mutex);
        requests.swap(m_requests);
    }
    for (const std::shared_ptr<Request>& request : requests) {
        if (request->withdrawn) continue;
        try {
            request->done(false, TxView());
        } catch (...) {
        }
    }
}

MempoolSnapshotRef MempoolView::getMempoolSnapshot()
{
    LOCK(m_mutex);
    return m_snapshot;
}

std::unique_ptr<interfaces::Handler> MempoolView::requestMempoolTransaction(const uint256& txid, size_t max_row_script,
                                                                           size_t max_spent_script,
                                                                           std::function<void(bool found, TxView view)> done)
{
    auto request = std::make_shared<Request>();
    request->txid = txid;
    request->max_row_script = max_row_script;
    request->max_spent_script = max_spent_script;
    request->done = std::move(done);
    {
        LOCK(m_mutex);
        // Answered by the list's thread, never inside this call, also while the list is off.
        m_requests.push_back(request);
        EnsureThread();
    }
    m_cv.notify_all();
    // The handle withdraws the request; it does not keep it, so that a request answered or dropped goes at once.
    const std::weak_ptr<Request> weak = request;
    return interfaces::MakeHandler(std::function<void()>{[weak] {
        if (const std::shared_ptr<Request> held = weak.lock()) held->withdrawn = true;
    }});
}

void MempoolView::markOwn(const uint256& txid)
{
    {
        LOCK(m_mutex);
        m_list.MarkOwn(txid);
    }
    m_cv.notify_all();
}

void MempoolView::setMempoolEnabled(bool enabled)
{
    {
        LOCK(m_mutex);
        // Before init has loaded the record a switch does nothing; between load() and start() it waits for the start.
        if (!m_loaded || m_stopping) return;
        m_want_on = enabled;
        if (m_started && enabled && m_mempool) EnsureThread();
    }
    m_cv.notify_all();
}

std::unique_ptr<interfaces::Handler> MempoolView::handleMempoolChanged(std::function<void()> fn)
{
    // An exception of a listener's is dropped, so that it never ends the list's thread.
    return interfaces::MakeHandler(m_signals->changed.connect([fn = std::move(fn)]() {
        try {
            fn();
        } catch (...) {
        }
    }));
}

void MempoolView::BlocksWritten(const std::vector<std::pair<int32_t, uint256>>& blocks)
{
    if (m_hooks.blocks_written) m_hooks.blocks_written(blocks);
    bool changed;
    {
        LOCK(m_mutex);
        m_list.BlocksWritten(blocks);
        changed = m_list.Changed();
    }
    if (changed) m_cv.notify_all();
}

void MempoolView::TransactionAdded(const CTransactionRef& tx, uint64_t registration)
{
    // Most transactions have no OP_RETURN output: one look at each output, no lock and no copy.
    if (!HasOpReturnOutput(*tx)) return;
    const int64_t now = GetTime();
    {
        LOCK(m_mutex);
        if (registration != m_registration || m_list.Holds(tx->GetHash()) || m_list.IsLater(tx->GetHash())) return;
        if (!m_list.TakesNew(tx->GetHash())) {
            // MEMPOOL_MAX_NEW wait: only its txid is kept, for a later round.
            m_list.Defer(tx->GetHash(), now);
            return;
        }
    }
    // The arrival is made holding no lock; the list may have changed meanwhile, and Add decides again.
    Optional<MempoolList::Arrival> arrival = MempoolList::Look(*tx, now);
    if (!arrival) return;
    {
        LOCK(m_mutex);
        if (registration != m_registration) return;
        m_list.Add(std::move(*arrival));
    }
    m_cv.notify_all();
}

void MempoolView::TransactionRemoved(const CTransactionRef& tx, MemPoolRemovalReason reason, uint64_t registration)
{
    const Optional<MempoolRemovalReason> removal = ReasonOf(reason);
    if (!removal) return;
    {
        LOCK(m_mutex);
        if (registration != m_registration) return;
        m_list.RemovedFromMempool(tx->GetHash(), *removal);
    }
    m_cv.notify_all();
}

void MempoolView::BlockConnected(const CBlock& block, int32_t height, const uint256& hash, uint64_t registration)
{
    {
        LOCK(m_mutex);
        if (registration != m_registration || (m_list.Transactions() == 0 && m_list.LaterCount() == 0)) return;
    }
    // The block's txids, sorted holding no lock, so that the list looks each of its transactions up in them.
    std::vector<uint256> txids;
    txids.reserve(block.vtx.size());
    for (const CTransactionRef& tx : block.vtx) txids.push_back(tx->GetHash());
    std::sort(txids.begin(), txids.end());
    {
        LOCK(m_mutex);
        if (registration != m_registration) return;
        m_list.BlockConnected(txids, height, hash, Now());
    }
    m_cv.notify_all();
}

void MempoolView::BlockDisconnected(const uint256& hash, uint64_t registration)
{
    {
        LOCK(m_mutex);
        if (registration != m_registration) return;
        m_list.BlockDisconnected(hash);
    }
    m_cv.notify_all();
}

} // namespace opreturn
