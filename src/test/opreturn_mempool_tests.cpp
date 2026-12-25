// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The OP_RETURN index's list of unconfirmed outputs (opreturn/mempoolview.h). The first cases drive the list's rules
// (MempoolList) one step at a time, with times the test gives; the later ones run the list with its thread on a node
// with a mempool (MempoolView), alone or inside a record, and check what readers get through the interface.
//
// All of them are cases of one suite, which has the file's name: `make check` runs the suites that a file names with
// one filter, which matches nothing when the file names two, and test/lint/lint-tests.sh expects one suite named
// after its file. The later cases need another fixture than the first ones and name it themselves (ListSetup).

#include <opreturn/mempoolview.h>

#include <arith_uint256.h>
#include <chain.h>
#include <chainparams.h>
#include <consensus/validation.h>
#include <fs.h>
#include <interfaces/handler.h>
#include <key.h>
#include <opreturn/format.h>
#include <opreturn/record.h>
#include <opreturn/script.h>
#include <script/interpreter.h>
#include <test/util/opreturn.h>
#include <test/util/setup_common.h>
#include <txmempool.h>
#include <sync.h>
#include <util/strencodings.h>
#include <util/system.h>
#include <util/threadnames.h>
#include <validation.h>
#include <validationinterface.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <map>
#include <memory>
#include <new>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

using namespace opreturn;
using opreturn::test::FakeRecord;
using opreturn::test::OneDataPush;

namespace {

using Clock = std::chrono::steady_clock;
using Ms = std::chrono::milliseconds;

template <typename F>
bool WaitUntil(F condition, Ms timeout = Ms{20000})
{
    const auto end = Clock::now() + timeout;
    while (!condition()) {
        if (Clock::now() > end) return false;
        std::this_thread::sleep_for(Ms{1});
    }
    return true;
}

CScript OpReturn(const std::string& text)
{
    const std::vector<unsigned char> script = OneDataPush(MakeUCharSpan(text));
    return CScript(script.begin(), script.end());
}

//! Every transaction Tx made, by txid: the list's tests are the mempool that the list takes later ones from.
std::map<uint256, CTransactionRef>& Made()
{
    static std::map<uint256, CTransactionRef> made;
    return made;
}

//! A transaction for the list's rules: `inputs` inputs spending made-up coins, OP_RETURN outputs of these scripts,
//! and an output to a key. Its txid is made unique by `salt`.
CTransactionRef Tx(uint32_t salt, const std::vector<CScript>& op_returns, size_t inputs = 1)
{
    CMutableTransaction tx;
    for (size_t i = 0; i < inputs; ++i) tx.vin.emplace_back(COutPoint(ArithToUint256(arith_uint256(salt + 1)), uint32_t(i)));
    for (const CScript& script : op_returns) tx.vout.emplace_back(0, script);
    tx.vout.emplace_back(1000, CScript() << OP_TRUE);
    tx.nLockTime = salt;
    CTransactionRef ref = MakeTransactionRef(tx);
    Made()[ref->GetHash()] = ref;
    return ref;
}

//! A transaction with one OP_RETURN output, for the list's rules. All of one number of inputs have one size, so that
//! their fee rates follow their fees.
CTransactionRef Message(uint32_t salt, size_t inputs = 1) { return Tx(salt, {OpReturn(strprintf("message %010u", salt))}, inputs); }

MempoolList::Arrival Arrive(const CTransactionRef& tx, int64_t first_seen = 1000)
{
    Optional<MempoolList::Arrival> arrival = MempoolList::Look(*tx, first_seen);
    BOOST_REQUIRE(arrival);
    return *arrival;
}

//! The facts a look-up round finds: who paid, and the fee, which with the transaction's size gives its fee rate.
TxBrief LookedUpBrief(const MempoolEntry& entry, CAmount fee)
{
    TxBrief brief = entry.tx;
    brief.paid_by_kind = PaidByKind::SCRIPT;
    brief.paid_by = CScript() << OP_TRUE;
    brief.fee = fee;
    brief.tx_flags &= ~TX_SPENT_PENDING;
    return brief;
}

std::shared_ptr<const MempoolEntry> EntryOf(const MempoolSnapshotRef& snapshot, const uint256& txid)
{
    if (!snapshot) return nullptr;
    for (const auto& entry : snapshot->entries) {
        if (entry->tx.txid == txid) return entry;
    }
    return nullptr;
}

//! Runs one look-up round in which every transaction looked up has this fee, then the eviction, then takes the
//! transactions kept for later that there is room for, as MempoolView::Round does.
void RunRound(MempoolList& list, const std::function<CAmount(const uint256&)>& fee)
{
    const std::vector<std::pair<uint256, uint32_t>> round = list.NextRound();
    const MempoolSnapshotRef before = list.Snapshot();
    for (const auto& item : round) {
        const std::shared_ptr<const MempoolEntry> entry = EntryOf(before, item.first);
        BOOST_REQUIRE(entry);
        list.LookedUp(item.first, LookedUpBrief(*entry, fee(item.first)));
    }
    list.Evict();
    for (const MempoolList::Later& later : list.TakeLater()) list.Add(Arrive(Made().at(later.txid), later.first_seen));
}

//! Checks what a snapshot of the list promises: no null entry, at most the bounds, sequence numbers up to the
//! snapshot's, removals in order above what it forgot, and the outputs counted.
void CheckSnapshot(const MempoolSnapshotRef& snapshot)
{
    BOOST_REQUIRE(snapshot && snapshot->removals);
    BOOST_CHECK(snapshot->epoch != 0);
    BOOST_CHECK(snapshot->entries.size() <= MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN);
    BOOST_CHECK(snapshot->removals->size() <= MEMPOOL_REMOVALS_KEPT);
    BOOST_CHECK(snapshot->outputs <= MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS);
    size_t outputs = 0;
    for (const auto& entry : snapshot->entries) {
        BOOST_REQUIRE(entry);
        BOOST_CHECK(!entry->outputs.empty() && entry->first_seen != 0 && entry->tx.block_time == 0);
        BOOST_CHECK(entry->sequence > 0 && entry->sequence <= snapshot->sequence);
        BOOST_CHECK(entry->confirming == (entry->confirming_height >= 0));
        BOOST_CHECK(entry->confirming == !entry->confirming_hash.IsNull());
        for (const MempoolOutput& output : entry->outputs) BOOST_CHECK(output.script_prefix.size() <= SCRIPT_HEAD_SIZE);
        outputs += entry->outputs.size();
    }
    BOOST_CHECK_EQUAL(outputs, snapshot->outputs);
    uint64_t last = snapshot->forgotten_up_to;
    for (const MempoolRemoval& removal : *snapshot->removals) {
        BOOST_CHECK(removal.sequence > last && removal.sequence <= snapshot->sequence);
        last = removal.sequence;
        const bool in_block = removal.reason == MempoolRemovalReason::CONFIRMED || removal.reason == MempoolRemovalReason::MINED;
        BOOST_CHECK(in_block != removal.block_hash.IsNull());
    }
}

} // namespace

BOOST_FIXTURE_TEST_SUITE(opreturn_mempool_tests, BasicTestingSetup)

// ---- The list's rules, one step at a time ----

BOOST_AUTO_TEST_CASE(sequence_on_every_change)
{
    // Every change of the list has the next sequence number: a transaction taken, its fee found, a block that holds
    // it, that block leaving the chain, and its removal. The snapshot's sequence is the last change's.
    MempoolList list;
    list.SwitchOn(7);
    const CTransactionRef tx = Message(1);
    BOOST_CHECK(list.Add(Arrive(tx)) == MempoolList::Taken::TAKEN);
    MempoolSnapshotRef s = list.Snapshot();
    BOOST_CHECK_EQUAL(s->sequence, 1U);
    BOOST_CHECK_EQUAL(s->entries.at(0)->sequence, 1U);
    BOOST_CHECK(s->entries.at(0)->tx.paid_by_kind == PaidByKind::PENDING);

    RunRound(list, [](const uint256&) { return 500; });
    s = list.Snapshot();
    BOOST_CHECK_EQUAL(s->sequence, 2U);
    BOOST_CHECK_EQUAL(s->entries.at(0)->sequence, 2U);
    BOOST_CHECK_EQUAL(s->entries.at(0)->tx.fee, 500);

    const uint256 block = ArithToUint256(arith_uint256(77));
    list.BlockConnected({tx->GetHash()}, 120, block, Clock::now());
    s = list.Snapshot();
    BOOST_CHECK_EQUAL(s->entries.at(0)->sequence, 3U);
    BOOST_CHECK(s->entries.at(0)->confirming && s->entries.at(0)->confirming_height == 120);
    list.BlockDisconnected(block);
    s = list.Snapshot();
    BOOST_CHECK_EQUAL(s->entries.at(0)->sequence, 4U);
    BOOST_CHECK(!s->entries.at(0)->confirming);

    list.RemovedFromMempool(tx->GetHash(), MempoolRemovalReason::EXPIRED);
    s = list.Snapshot();
    BOOST_CHECK(s->entries.empty());
    BOOST_REQUIRE_EQUAL(s->removals->size(), 1U);
    BOOST_CHECK_EQUAL(s->removals->at(0).sequence, 5U);
    BOOST_CHECK_EQUAL(s->sequence, 5U);
    // The same transaction again is a change too, and nothing at all is one when the list already holds it.
    BOOST_CHECK(list.Add(Arrive(tx)) == MempoolList::Taken::TAKEN);
    BOOST_CHECK(list.Add(Arrive(tx)) == MempoolList::Taken::HELD);
    BOOST_CHECK_EQUAL(list.Snapshot()->sequence, 6U);
    CheckSnapshot(list.Snapshot());
}

BOOST_AUTO_TEST_CASE(entry_facts_as_a_row_has_them)
{
    // An entry holds the facts a row of the record holds, from the same code (ReadTxRows): each OP_RETURN output in
    // the order of the transaction, with its flags, value, sizes of the whole script and its data, and the script's
    // first SCRIPT_HEAD_SIZE bytes; the transaction's brief with no block time and its coins pending. A transaction
    // with several OP_RETURN outputs, a long one, and one that moves coins into MWEB (a peg-in output).
    const std::vector<unsigned char> long_data(SCRIPT_HEAD_SIZE + 100, 0x41);
    const CScript long_script = CScript() << OP_RETURN << long_data;
    const CScript pegin = CScript() << OP_9 << std::vector<unsigned char>(32, 0x77);
    BOOST_REQUIRE(pegin.IsMWEBPegin());
    CMutableTransaction mtx(*Tx(3, {OpReturn("one"), CScript() << OP_RETURN, long_script}));
    mtx.vout.emplace_back(5000, pegin);
    const CTransactionRef tx = MakeTransactionRef(mtx);
    const MempoolList::Arrival arrival = Arrive(tx, 1234);
    const MempoolEntry& entry = arrival.entry;
    BOOST_REQUIRE_EQUAL(entry.outputs.size(), 3U);
    BOOST_CHECK_EQUAL(entry.outputs[0].vout, 0U);
    BOOST_CHECK_EQUAL(entry.outputs[1].vout, 1U);
    BOOST_CHECK_EQUAL(entry.outputs[2].vout, 2U);
    BOOST_CHECK_EQUAL(entry.outputs[0].data_size, 3U);
    BOOST_CHECK_EQUAL(entry.outputs[1].script_size, 1U);
    BOOST_CHECK(entry.outputs[1].flags & ROW_EMPTY);
    BOOST_CHECK_EQUAL(entry.outputs[2].script_size, long_script.size());
    BOOST_CHECK_EQUAL(entry.outputs[2].data_size, long_data.size());
    BOOST_CHECK_EQUAL(entry.outputs[2].script_prefix.size(), SCRIPT_HEAD_SIZE);
    BOOST_CHECK(std::equal(entry.outputs[2].script_prefix.begin(), entry.outputs[2].script_prefix.end(), long_script.begin()));
    BOOST_CHECK(entry.tx.txid == tx->GetHash());
    BOOST_CHECK_EQUAL(entry.tx.n_rows, 3U);
    BOOST_CHECK_EQUAL(entry.tx.n_out, 5U);
    BOOST_CHECK_EQUAL(entry.tx.block_time, 0U);
    BOOST_CHECK(entry.tx.tx_flags & TX_MULTI_OPRETURN);
    BOOST_CHECK(entry.tx.tx_flags & TX_HAS_PEGIN);
    BOOST_CHECK(entry.tx.tx_flags & TX_SPENT_PENDING);
    BOOST_CHECK(entry.tx.paid_by_kind == PaidByKind::PENDING);
    BOOST_CHECK_EQUAL(entry.tx.fee, -1);
    BOOST_CHECK_EQUAL(entry.first_seen, 1234);
    // The same transaction in a block gives the same rows (txpos aside) and brief (block time aside).
    TxRows rows;
    BOOST_REQUIRE(ReadTxRows(*tx, 5, -1, 0, rows));
    for (size_t i = 0; i < rows.rows.size(); ++i) {
        BOOST_CHECK_EQUAL(rows.rows[i].flags, entry.outputs[i].flags);
        BOOST_CHECK(rows.rows[i].head == entry.outputs[i].script_prefix);
    }
    // A transaction without an OP_RETURN output is not looked at further; neither is one whose only OP_RETURN-like
    // output starts with another byte.
    BOOST_CHECK(!MempoolList::Look(*Tx(4, {}), 1));
    BOOST_CHECK(!MempoolList::Look(*Tx(5, {CScript() << OP_TRUE << OP_RETURN}), 1));
    // A transaction with more than MEMPOOL_LOOKUP_INPUTS inputs is looked up by its first input only.
    BOOST_CHECK_EQUAL(Arrive(Message(6, MEMPOOL_LOOKUP_INPUTS)).lookups, MEMPOOL_LOOKUP_INPUTS);
    BOOST_CHECK_EQUAL(Arrive(Message(7, MEMPOOL_LOOKUP_INPUTS + 1)).lookups, 1U);
    // A first time seen is never 0.
    BOOST_CHECK_EQUAL(Arrive(Message(8), 0).entry.first_seen, 1);
}

BOOST_AUTO_TEST_CASE(removal_reasons)
{
    // The mempool's reasons are the list's: each leaves with its own, a confirming transaction stays (a block holds
    // it), and nothing happens for one the list does not hold.
    MempoolList list;
    list.SwitchOn(1);
    const std::vector<std::pair<MemPoolRemovalReason, MempoolRemovalReason>> reasons{
        {MemPoolRemovalReason::EXPIRY, MempoolRemovalReason::EXPIRED},
        {MemPoolRemovalReason::SIZELIMIT, MempoolRemovalReason::SIZE_LIMIT},
        {MemPoolRemovalReason::REORG, MempoolRemovalReason::REORG},
        {MemPoolRemovalReason::CONFLICT, MempoolRemovalReason::CONFLICT},
        {MemPoolRemovalReason::REPLACED, MempoolRemovalReason::REPLACED}};
    for (uint32_t i = 0; i < reasons.size(); ++i) list.Add(Arrive(Message(i)));
    const CTransactionRef confirming = Message(100);
    list.Add(Arrive(confirming));
    list.BlockConnected({confirming->GetHash()}, 5, ArithToUint256(arith_uint256(5)), Clock::now());
    for (uint32_t i = 0; i < reasons.size(); ++i) list.RemovedFromMempool(Message(i)->GetHash(), reasons[i].second);
    list.RemovedFromMempool(confirming->GetHash(), MempoolRemovalReason::REPLACED);
    list.RemovedFromMempool(Message(200)->GetHash(), MempoolRemovalReason::EXPIRED);
    const MempoolSnapshotRef s = list.Snapshot();
    CheckSnapshot(s);
    BOOST_REQUIRE_EQUAL(s->removals->size(), reasons.size());
    for (size_t i = 0; i < reasons.size(); ++i) {
        BOOST_CHECK(s->removals->at(i).txid == Message(uint32_t(i))->GetHash());
        BOOST_CHECK(s->removals->at(i).reason == reasons[i].second);
    }
    BOOST_REQUIRE_EQUAL(s->entries.size(), 1U);
    BOOST_CHECK(s->entries[0]->confirming);
}

BOOST_AUTO_TEST_CASE(removals_ring_overflow)
{
    // The list remembers the last MEMPOOL_REMOVALS_KEPT removals: at the bound it forgets none, one past it forgets
    // the oldest, and forgotten_up_to names its sequence number.
    MempoolList list;
    list.SwitchOn(1);
    uint32_t salt = 0;
    const auto remove_one = [&]() {
        const CTransactionRef tx = Message(salt++);
        list.Add(Arrive(tx));
        list.RemovedFromMempool(tx->GetHash(), MempoolRemovalReason::EXPIRED);
    };
    for (size_t i = 0; i < MEMPOOL_REMOVALS_KEPT; ++i) remove_one();
    MempoolSnapshotRef s = list.Snapshot();
    BOOST_CHECK_EQUAL(s->removals->size(), MEMPOOL_REMOVALS_KEPT);
    BOOST_CHECK_EQUAL(s->forgotten_up_to, 0U);
    const uint64_t oldest = s->removals->front().sequence;
    remove_one();
    s = list.Snapshot();
    BOOST_CHECK_EQUAL(s->removals->size(), MEMPOOL_REMOVALS_KEPT);
    BOOST_CHECK_EQUAL(s->forgotten_up_to, oldest);
    BOOST_CHECK(s->removals->front().sequence > oldest);
    CheckSnapshot(s);
}

BOOST_AUTO_TEST_CASE(snapshot_shares_entries)
{
    // A snapshot copies one pointer per entry: an entry that did not change is the same object, with the same bytes,
    // in two snapshots, and so are the removals while none came. A change makes a new entry; the old snapshot keeps
    // the old one.
    MempoolList list;
    list.SwitchOn(1);
    for (uint32_t i = 0; i < 3; ++i) list.Add(Arrive(Message(i)));
    list.RemovedFromMempool(Message(2)->GetHash(), MempoolRemovalReason::EXPIRED);
    const MempoolSnapshotRef first = list.Snapshot();
    list.Add(Arrive(Message(3)));
    const MempoolSnapshotRef second = list.Snapshot();
    BOOST_REQUIRE_EQUAL(second->entries.size(), 3U);
    BOOST_CHECK(second->entries[0] == first->entries[0]);
    BOOST_CHECK(second->entries[1] == first->entries[1]);
    BOOST_CHECK(second->entries[0]->outputs[0].script_prefix.data() == first->entries[0]->outputs[0].script_prefix.data());
    BOOST_CHECK(second->removals == first->removals);
    list.LookedUp(Message(0)->GetHash(), LookedUpBrief(*first->entries[0], 1000));
    const MempoolSnapshotRef third = list.Snapshot();
    BOOST_CHECK(third->entries[0] != second->entries[0]);
    BOOST_CHECK_EQUAL(second->entries[0]->tx.fee, -1);
    BOOST_CHECK_EQUAL(third->entries[0]->tx.fee, 1000);
    BOOST_CHECK(third->entries[1] == second->entries[1]);
}

BOOST_AUTO_TEST_CASE(snapshot_is_consistent)
{
    // The rule of MempoolSnapshot: a reader that holds the entries of an earlier snapshot of the same epoch brings
    // them up to date from a later one with the entries and removals of higher sequence numbers, the higher number of
    // a txid that is in both winning, and gets exactly the later snapshot's entries. A reader whose snapshot is older
    // than forgotten_up_to cannot, and takes the entries whole.
    MempoolList list;
    list.SwitchOn(1);
    std::vector<MempoolSnapshotRef> snapshots{list.Snapshot()};
    uint32_t salt = 0;
    const uint256 block = ArithToUint256(arith_uint256(9));
    for (int step = 0; step < 40; ++step) {
        list.Add(Arrive(Message(salt++)));
        if (step % 3 == 0) list.RemovedFromMempool(Message(salt - 2)->GetHash(), MempoolRemovalReason::REPLACED);
        if (step % 5 == 0) RunRound(list, [](const uint256&) { return 700; });
        if (step % 7 == 0) list.BlockConnected({Message(salt - 1)->GetHash()}, 50, block, Clock::now());
        if (step % 11 == 0) list.BlockDisconnected(block);
        // A transaction that left and came back: in the removals and in the entries at once.
        if (step % 13 == 0) list.Add(Arrive(Message(salt - 2)));
        snapshots.push_back(list.Snapshot());
    }
    const auto update = [](const MempoolSnapshot& from, const MempoolSnapshot& to) {
        std::map<uint256, std::shared_ptr<const MempoolEntry>> held;
        for (const auto& entry : from.entries) held[entry->tx.txid] = entry;
        std::map<uint256, uint64_t> changed;
        for (const MempoolRemoval& removal : *to.removals) {
            if (removal.sequence > from.sequence) changed[removal.txid] = removal.sequence;
        }
        for (const auto& entry : to.entries) {
            if (entry->sequence > from.sequence && entry->sequence > changed[entry->tx.txid]) changed[entry->tx.txid] = entry->sequence;
        }
        for (const auto& change : changed) {
            const auto it = std::find_if(to.entries.begin(), to.entries.end(), [&](const auto& e) { return e->tx.txid == change.first; });
            if (it != to.entries.end() && (*it)->sequence == change.second) {
                held[change.first] = *it;
            } else {
                held.erase(change.first);
            }
        }
        std::set<uint64_t> got, want;
        for (const auto& entry : held) got.insert(entry.second->sequence);
        for (const auto& entry : to.entries) want.insert(entry->sequence);
        return got == want;
    };
    for (size_t i = 0; i < snapshots.size(); ++i) {
        CheckSnapshot(snapshots[i]);
        for (size_t j = i; j < snapshots.size(); ++j) {
            if (snapshots[i]->sequence >= snapshots[j]->forgotten_up_to) BOOST_CHECK(update(*snapshots[i], *snapshots[j]));
        }
    }
}

BOOST_AUTO_TEST_CASE(caps_and_eviction)
{
    // At MEMPOOL_MAX_TXS looked-up transactions the list is full, and stays so; one more, after its round, makes the
    // one with the lowest fee rate leave (FULL), an unknown fee rate counting as the lowest and the oldest leaving
    // first among equals. The user's own transactions never leave this way, and confirming ones only when nothing
    // else can. Then the caps of outputs (MEMPOOL_MAX_OUTPUTS) and of bytes (MEMPOOL_MAX_BYTES), each at the bound and
    // one past it.
    MempoolList list;
    list.SwitchOn(1);
    std::map<uint256, CAmount> fees;
    uint32_t salt = 0;
    const auto add = [&](CAmount fee, size_t inputs = 1) {
        const CTransactionRef tx = Message(salt++, inputs);
        fees[tx->GetHash()] = fee;
        BOOST_REQUIRE(list.Add(Arrive(tx)) == MempoolList::Taken::TAKEN);
        return tx->GetHash();
    };
    const auto round = [&]() {
        while (list.Waiting()) RunRound(list, [&](const uint256& txid) { return fees.at(txid); });
    };
    // 1,000 transactions, the fee rates rising with their order but for three: the user's own with no fee, one
    // confirming with no fee, and one whose fee stays unknown.
    const uint256 own = add(0);
    list.MarkOwn(own);
    const uint256 confirming = add(0);
    list.BlockConnected({confirming}, 10, ArithToUint256(arith_uint256(10)), Clock::now());
    const uint256 unknown = add(-1);
    std::vector<uint256> rising;
    while (list.Transactions() < MEMPOOL_MAX_TXS) {
        rising.push_back(add(1000 + CAmount(rising.size())));
        if (list.NewTransactions() == MEMPOOL_MAX_NEW) round();
    }
    round();
    BOOST_CHECK_EQUAL(list.Transactions(), MEMPOOL_MAX_TXS);
    BOOST_CHECK_EQUAL(list.Dropped(), 0U);
    // One past: the unknown fee leaves first, then the lowest known ones, oldest first; never the own one, and the
    // confirming one last.
    add(5000);
    round();
    BOOST_CHECK_EQUAL(list.Transactions(), MEMPOOL_MAX_TXS);
    BOOST_CHECK(!list.Holds(unknown));
    BOOST_CHECK_EQUAL(list.Dropped(), 1U);
    add(5000);
    add(5000);
    round();
    BOOST_CHECK(!list.Holds(rising[0]) && !list.Holds(rising[1]) && list.Holds(rising[2]));
    BOOST_CHECK(list.Holds(own) && list.Holds(confirming));
    MempoolSnapshotRef s = list.Snapshot();
    CheckSnapshot(s);
    BOOST_CHECK(s->removals->back().reason == MempoolRemovalReason::FULL);
    BOOST_CHECK(s->removals->back().block_hash.IsNull());
    BOOST_CHECK_EQUAL(s->dropped, 3U);
    // A newcomer that pays less than all leaves itself.
    const uint256 cheap = add(1);
    round();
    BOOST_CHECK(!list.Holds(cheap));
    // A confirming transaction is chosen when no other can be: of four transactions of 1,000 outputs (at the cap), one
    // confirming and three the user's own, a newcomer that pays less leaves first, and with an own newcomer the
    // confirming one leaves.
    list.SwitchOn(2);
    fees.clear();
    const std::vector<CScript> thousand(1000, CScript() << OP_RETURN);
    std::vector<uint256> big;
    for (int i = 0; i < 4; ++i) {
        const CTransactionRef tx = Tx(salt++, thousand);
        fees[tx->GetHash()] = 10;
        BOOST_REQUIRE(list.Add(Arrive(tx)) == MempoolList::Taken::TAKEN);
        big.push_back(tx->GetHash());
        if (i > 0) list.MarkOwn(tx->GetHash());
    }
    list.BlockConnected({big[0]}, 20, ArithToUint256(arith_uint256(20)), Clock::now());
    round();
    BOOST_CHECK_EQUAL(list.Outputs(), MEMPOOL_MAX_OUTPUTS);
    const uint256 low = add(5);
    round();
    BOOST_CHECK(!list.Holds(low) && list.Holds(big[0]));
    const CTransactionRef own_newcomer = Message(salt++);
    list.MarkOwn(own_newcomer->GetHash());
    fees[own_newcomer->GetHash()] = 5;
    list.Add(Arrive(own_newcomer));
    round();
    BOOST_CHECK(!list.Holds(big[0]) && list.Holds(own_newcomer->GetHash()));
    BOOST_CHECK(list.Snapshot()->removals->back().reason == MempoolRemovalReason::FULL);

    // The cap of outputs: transactions of four outputs, so that 4,000 outputs are 1,000 transactions... and the bound
    // is reached by outputs before transactions with five.
    list.SwitchOn(3);
    fees.clear();
    const auto add_outputs = [&](size_t n, CAmount fee) {
        std::vector<CScript> scripts;
        for (size_t i = 0; i < n; ++i) scripts.push_back(OpReturn("o" + ToString(i)));
        const CTransactionRef tx = Tx(salt++, scripts);
        fees[tx->GetHash()] = fee;
        return std::make_pair(tx->GetHash(), list.Add(Arrive(tx)));
    };
    while (list.Outputs() + 5 <= MEMPOOL_MAX_OUTPUTS) {
        BOOST_REQUIRE(add_outputs(5, 2000).second == MempoolList::Taken::TAKEN);
        if (list.NewTransactions() == MEMPOOL_MAX_NEW) round();
    }
    round();
    BOOST_CHECK_EQUAL(list.Outputs(), MEMPOOL_MAX_OUTPUTS);
    BOOST_CHECK_EQUAL(list.Dropped(), 0U);
    add_outputs(1, 3000);
    round();
    BOOST_CHECK(list.Outputs() <= MEMPOOL_MAX_OUTPUTS);
    BOOST_CHECK_EQUAL(list.Dropped(), 1U);

    // The cap of bytes: transactions of four outputs with script heads of SCRIPT_HEAD_SIZE bytes, each counting
    // 16,385 bytes once looked up (with the paying script of LookedUpBrief, one byte): 511 fit, the 512th leaves.
    list.SwitchOn(4);
    fees.clear();
    const CScript head = CScript() << OP_RETURN << std::vector<unsigned char>(SCRIPT_HEAD_SIZE - 4, 0x42);
    BOOST_REQUIRE_EQUAL(head.size(), SCRIPT_HEAD_SIZE);
    const size_t each = 4 * SCRIPT_HEAD_SIZE + 1;
    while (list.Bytes() + each <= MEMPOOL_MAX_BYTES) {
        const CTransactionRef tx = Tx(salt++, {head, head, head, head});
        fees[tx->GetHash()] = 2000;
        BOOST_REQUIRE(list.Add(Arrive(tx)) == MempoolList::Taken::TAKEN);
        round();
    }
    BOOST_CHECK_EQUAL(list.Transactions(), MEMPOOL_MAX_BYTES / each);
    BOOST_CHECK_EQUAL(list.Bytes(), list.Transactions() * each);
    BOOST_CHECK_EQUAL(list.Dropped(), 0U);
    const CTransactionRef past = Tx(salt++, {head, head, head, head});
    fees[past->GetHash()] = 1;
    BOOST_REQUIRE(list.Add(Arrive(past)) == MempoolList::Taken::TAKEN);
    round();
    BOOST_CHECK(list.Bytes() <= MEMPOOL_MAX_BYTES);
    BOOST_CHECK_EQUAL(list.Transactions(), MEMPOOL_MAX_BYTES / each);
    BOOST_CHECK(!list.Holds(past->GetHash()));
    BOOST_CHECK_EQUAL(list.Dropped(), 1U);
}

BOOST_AUTO_TEST_CASE(full_list_admits_higher_fee)
{
    // A full list still takes a newcomer (its fee is not known yet, so it cannot be chosen to leave before its round),
    // and after its round a newcomer that pays more than the lowest stays while the lowest leaves (FULL).
    MempoolList list;
    list.SwitchOn(1);
    std::map<uint256, CAmount> fees;
    for (uint32_t i = 0; list.Transactions() < MEMPOOL_MAX_TXS; ++i) {
        const CTransactionRef tx = Message(i);
        fees[tx->GetHash()] = 1000;
        list.Add(Arrive(tx));
        if (list.NewTransactions() == MEMPOOL_MAX_NEW) RunRound(list, [&](const uint256& t) { return fees.at(t); });
    }
    while (list.Waiting()) RunRound(list, [&](const uint256& t) { return fees.at(t); });
    const uint256 oldest = list.Snapshot()->entries.front()->tx.txid;
    const CTransactionRef rich = Message(5000);
    fees[rich->GetHash()] = 100000;
    BOOST_CHECK(list.Add(Arrive(rich)) == MempoolList::Taken::TAKEN);
    BOOST_CHECK_EQUAL(list.Transactions(), MEMPOOL_MAX_TXS + 1);
    RunRound(list, [&](const uint256& t) { return fees.at(t); });
    BOOST_CHECK(list.Holds(rich->GetHash()));
    BOOST_CHECK(!list.Holds(oldest));
    BOOST_CHECK_EQUAL(list.Transactions(), MEMPOOL_MAX_TXS);
    BOOST_CHECK(list.Snapshot()->removals->back().reason == MempoolRemovalReason::FULL);
}

BOOST_AUTO_TEST_CASE(exempt_entries_bounded)
{
    // Transactions not looked up yet cannot leave, so the list stands above its caps by what they hold, and by no
    // more: at most MEMPOOL_MAX_NEW of them (those past it are kept by txid for later, MEMPOOL_MAX_LATER of them, and
    // the one past that is counted), besides markOwn's, and with them at most MEMPOOL_MAX_OUTPUTS +
    // MEMPOOL_MAX_NEW_OUTPUTS outputs and MEMPOOL_MAX_BYTES + MEMPOOL_MAX_NEW_BYTES bytes. A flood that keeps arriving
    // while every round runs never passes the bounds, and after each round the transactions looked up are within the
    // caps.
    static_assert(MEMPOOL_MAX_NEW == 256 && MEMPOOL_MAX_NEW_OUTPUTS == 1024 && MEMPOOL_MAX_NEW_BYTES == 4 << 20,
                  "the bounds of interfaces/opreturn.h");
    MempoolList list;
    list.SwitchOn(1);
    uint32_t salt = 0;
    // The full list: 1,000 transactions of four outputs with heads of 2,048 bytes, all looked up.
    const CScript head = CScript() << OP_RETURN << std::vector<unsigned char>(2044, 0x43);
    BOOST_REQUIRE_EQUAL(head.size(), 2048U);
    while (list.Transactions() < MEMPOOL_MAX_TXS) {
        list.Add(Arrive(Tx(salt++, {head, head, head, head})));
        if (list.NewTransactions() == MEMPOOL_MAX_NEW) RunRound(list, [](const uint256&) { return 1000; });
    }
    while (list.Waiting()) RunRound(list, [](const uint256&) { return 1000; });
    BOOST_CHECK_EQUAL(list.Outputs(), MEMPOOL_MAX_OUTPUTS);
    // MEMPOOL_MAX_NEW newcomers are taken; MEMPOOL_MAX_LATER more are kept for later; one more is not kept. One that
    // markOwn named is taken all the same.
    for (size_t i = 0; i < MEMPOOL_MAX_NEW; ++i) BOOST_REQUIRE(list.Add(Arrive(Message(salt++))) == MempoolList::Taken::TAKEN);
    BOOST_CHECK_EQUAL(list.Transactions(), MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW);
    for (size_t i = 0; i < MEMPOOL_MAX_LATER; ++i) BOOST_REQUIRE(list.Add(Arrive(Message(salt++))) == MempoolList::Taken::LATER);
    BOOST_CHECK_EQUAL(list.LaterCount(), MEMPOOL_MAX_LATER);
    BOOST_CHECK_EQUAL(list.Dropped(), 0U);
    BOOST_CHECK(list.Add(Arrive(Message(salt++))) == MempoolList::Taken::DROPPED);
    BOOST_CHECK_EQUAL(list.Dropped(), 1U);
    BOOST_CHECK(!list.TakesNew(Message(salt)->GetHash()));
    const CTransactionRef own = Message(salt++);
    list.MarkOwn(own->GetHash());
    BOOST_CHECK(list.TakesNew(own->GetHash()));
    BOOST_CHECK(list.Add(Arrive(own)) == MempoolList::Taken::TAKEN);
    BOOST_CHECK_EQUAL(list.Transactions(), MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW + 1);
    CheckSnapshot(list.Snapshot());
    // The rounds take the ones kept for later as room comes, and the eviction keeps the caps. They pay less than the
    // full list's, so they are the ones that leave (all but markOwn's), and the list stays full of large heads.
    while (list.Waiting()) RunRound(list, [](const uint256&) { return 1; });
    BOOST_CHECK_EQUAL(list.LaterCount(), 0U);
    BOOST_CHECK_EQUAL(list.Transactions(), MEMPOOL_MAX_TXS);
    BOOST_CHECK(list.Holds(own->GetHash()));

    // The outputs above the cap: a newcomer that would bring the list one output past MEMPOOL_MAX_OUTPUTS +
    // MEMPOOL_MAX_NEW_OUTPUTS is not taken, one that brings it exactly there is, and then nothing more is.
    const size_t room = MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS - list.Outputs();
    BOOST_REQUIRE(room > MEMPOOL_MAX_NEW_OUTPUTS);
    BOOST_CHECK(list.Add(Arrive(Tx(salt++, std::vector<CScript>(room + 1, CScript() << OP_RETURN)))) == MempoolList::Taken::DROPPED);
    BOOST_REQUIRE(list.Add(Arrive(Tx(salt++, std::vector<CScript>(room, CScript() << OP_RETURN)))) == MempoolList::Taken::TAKEN);
    BOOST_CHECK_EQUAL(list.Outputs(), MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS);
    BOOST_CHECK(list.Add(Arrive(Message(salt++))) == MempoolList::Taken::DROPPED);
    BOOST_CHECK_EQUAL(list.Snapshot()->outputs, MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS);
    CheckSnapshot(list.Snapshot());
    while (list.Waiting()) RunRound(list, [](const uint256&) { return 1000; });
    BOOST_CHECK(list.Outputs() <= MEMPOOL_MAX_OUTPUTS);

    // The bytes above the cap: each newcomer counts its heads and MEMPOOL_PAID_BY_RESERVE until its round, so
    // newcomers of four full heads reach MEMPOOL_MAX_BYTES + MEMPOOL_MAX_NEW_BYTES before MEMPOOL_MAX_NEW of them wait.
    BOOST_REQUIRE(list.Bytes() <= MEMPOOL_MAX_BYTES);
    const CScript full_head = CScript() << OP_RETURN << std::vector<unsigned char>(SCRIPT_HEAD_SIZE - 4, 0x44);
    const size_t each = 4 * SCRIPT_HEAD_SIZE + MEMPOOL_PAID_BY_RESERVE;
    size_t taken = 0;
    while (list.Bytes() + each <= MEMPOOL_MAX_BYTES + MEMPOOL_MAX_NEW_BYTES) {
        const MempoolList::Taken result = list.Add(Arrive(Tx(salt++, {full_head, full_head, full_head, full_head})));
        BOOST_REQUIRE_MESSAGE(result == MempoolList::Taken::TAKEN, "result " << int(result) << ", bytes " << list.Bytes() << ", new " << list.NewTransactions() << ", outputs " << list.Outputs() << ", taken " << taken);
        ++taken;
    }
    BOOST_CHECK(taken > 0 && taken < MEMPOOL_MAX_NEW);
    BOOST_CHECK(list.Add(Arrive(Tx(salt++, {full_head, full_head, full_head, full_head}))) == MempoolList::Taken::DROPPED);
    BOOST_CHECK(list.Bytes() <= MEMPOOL_MAX_BYTES + MEMPOOL_MAX_NEW_BYTES);
    while (list.Waiting()) RunRound(list, [](const uint256&) { return 1000; });
    BOOST_CHECK(list.Bytes() <= MEMPOOL_MAX_BYTES);

    // A flood: 20,000 arrivals, a round after every 300. No snapshot passes the bounds.
    for (int i = 0; i < 20000; ++i) {
        list.Add(Arrive(i % 2 ? Tx(salt++, {head, head, head}) : Message(salt++)));
        BOOST_CHECK(list.Transactions() <= MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW);
        BOOST_CHECK(list.Outputs() <= MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS);
        BOOST_CHECK(list.Bytes() <= MEMPOOL_MAX_BYTES + MEMPOOL_MAX_NEW_BYTES);
        if (i % 300 == 299) {
            RunRound(list, [&](const uint256& txid) { return CAmount(txid.GetUint64(0) % 5000); });
            BOOST_CHECK(list.Transactions() - list.NewTransactions() <= MEMPOOL_MAX_TXS);
        }
    }
    CheckSnapshot(list.Snapshot());
}

BOOST_AUTO_TEST_CASE(later_kept_and_taken)
{
    // While MEMPOOL_MAX_NEW wait, an arrival is kept by its txid and time, oldest first; a removal from the mempool or
    // a block that holds it forgets it (not counted); markOwn's does not wait for room; a round's room takes the rest
    // in order. Keeping one held or kept already changes nothing.
    MempoolList list;
    list.SwitchOn(1);
    uint32_t salt = 0;
    for (size_t i = 0; i < MEMPOOL_MAX_NEW; ++i) list.Add(Arrive(Message(salt++)));
    std::vector<CTransactionRef> later;
    for (int i = 0; i < 6; ++i) {
        later.push_back(Message(salt++));
        BOOST_REQUIRE(list.Add(Arrive(later.back(), 2000 + i)) == MempoolList::Taken::LATER);
    }
    BOOST_CHECK(list.Defer(later[0]->GetHash(), 1) == MempoolList::Taken::HELD);
    BOOST_CHECK(list.Defer(Message(0)->GetHash(), 1) == MempoolList::Taken::HELD);
    BOOST_CHECK(list.IsLater(later[0]->GetHash()) && !list.Holds(later[0]->GetHash()));
    list.RemovedFromMempool(later[1]->GetHash(), MempoolRemovalReason::REPLACED);
    list.BlockConnected({later[2]->GetHash()}, 7, ArithToUint256(arith_uint256(7)), Clock::now());
    BOOST_CHECK_EQUAL(list.LaterCount(), 4U);
    BOOST_CHECK_EQUAL(list.Dropped(), 0U);
    BOOST_CHECK(list.Snapshot()->removals->empty());
    list.MarkOwn(later[5]->GetHash());
    // No room: only markOwn's comes out.
    std::vector<MempoolList::Later> taken = list.TakeLater();
    BOOST_REQUIRE_EQUAL(taken.size(), 1U);
    BOOST_CHECK(taken[0].txid == later[5]->GetHash() && taken[0].first_seen == 2005);
    BOOST_CHECK(list.Add(Arrive(later[5], taken[0].first_seen)) == MempoolList::Taken::TAKEN);
    // A round makes room: the rest come out oldest first, with the time they were first seen.
    RunRound(list, [](const uint256&) { return 1000; });
    BOOST_CHECK_EQUAL(list.LaterCount(), 0U);
    for (int i : {0, 3, 4}) {
        const std::shared_ptr<const MempoolEntry> entry = EntryOf(list.Snapshot(), later[i]->GetHash());
        BOOST_REQUIRE(entry);
        BOOST_CHECK_EQUAL(entry->first_seen, 2000 + i);
    }
    BOOST_CHECK(!list.Holds(later[1]->GetHash()) && !list.Holds(later[2]->GetHash()));
}

BOOST_AUTO_TEST_CASE(read_kept_before_callbacks)
{
    // What the read at a switch on keeps for later waits before what callbacks kept meanwhile (the mempool took that
    // later), in the read's order; one kept already stays where it is.
    MempoolList list;
    list.SwitchOn(1);
    uint32_t salt = 0;
    for (size_t i = 0; i < MEMPOOL_MAX_NEW; ++i) list.Add(Arrive(Message(salt++)));
    const uint256 called = Message(salt++)->GetHash();
    const uint256 both = Message(salt++)->GetHash();
    const uint256 read1 = Message(salt++)->GetHash();
    const uint256 read2 = Message(salt++)->GetHash();
    BOOST_REQUIRE(list.Defer(called, 3000) == MempoolList::Taken::LATER);
    BOOST_REQUIRE(list.Defer(both, 3001) == MempoolList::Taken::LATER);
    list.DeferRead({{read1, 100}, {both, 101}, {read2, 102}});
    BOOST_CHECK_EQUAL(list.LaterCount(), 4U);
    RunRound(list, [](const uint256&) { return CAmount{1000}; });
    const MempoolSnapshotRef s = list.Snapshot();
    BOOST_REQUIRE_EQUAL(s->entries.size(), MEMPOOL_MAX_NEW + 4);
    const std::vector<uint256> order{read1, read2, called, both};
    for (size_t i = 0; i < order.size(); ++i) BOOST_CHECK(s->entries[MEMPOOL_MAX_NEW + i]->tx.txid == order[i]);
    BOOST_CHECK_EQUAL(s->entries[MEMPOOL_MAX_NEW]->first_seen, 100);
    BOOST_CHECK_EQUAL(s->entries[MEMPOOL_MAX_NEW + 3]->first_seen, 3001);
}

BOOST_AUTO_TEST_CASE(own_exemption_bounded)
{
    // markOwn's transactions pass the bounds of the others by MEMPOOL_MAX_OWN and no further, also when markOwn names
    // more of them before a round has looked the earlier ones up (a txid it forgets leaves its entry new, and its txid
    // kept, as an ordinary one's): the 101st that waits is kept for later, and one past MEMPOOL_MAX_LATER +
    // MEMPOOL_MAX_OWN kept is not kept.
    static_assert(MEMPOOL_MAX_OWN == 100, "the exemption of interfaces/opreturn.h");
    MempoolList list;
    list.SwitchOn(1);
    uint32_t salt = 0;
    while (list.Transactions() < MEMPOOL_MAX_TXS) {
        list.Add(Arrive(Message(salt++)));
        if (list.NewTransactions() == MEMPOOL_MAX_NEW) RunRound(list, [](const uint256&) { return CAmount{1000}; });
    }
    while (list.Waiting()) RunRound(list, [](const uint256&) { return CAmount{1000}; });
    for (size_t i = 0; i < MEMPOOL_MAX_NEW; ++i) BOOST_REQUIRE(list.Add(Arrive(Message(salt++))) == MempoolList::Taken::TAKEN);
    std::vector<MempoolList::Taken> answers;
    for (size_t i = 0; i < 3 * MEMPOOL_MAX_OWN; ++i) {
        const CTransactionRef tx = Message(salt++);
        list.MarkOwn(tx->GetHash());
        answers.push_back(list.Add(Arrive(tx)));
    }
    const auto count = [&](size_t begin, size_t end, MempoolList::Taken taken) {
        return size_t(std::count(answers.begin() + begin, answers.begin() + end, taken));
    };
    BOOST_CHECK_EQUAL(count(0, MEMPOOL_MAX_OWN, MempoolList::Taken::TAKEN), MEMPOOL_MAX_OWN);
    BOOST_CHECK_EQUAL(count(MEMPOOL_MAX_OWN, answers.size(), MempoolList::Taken::LATER), 2 * MEMPOOL_MAX_OWN);
    BOOST_CHECK_EQUAL(list.Transactions(), MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN);
    BOOST_CHECK_EQUAL(list.NewTransactions(), MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN);
    BOOST_CHECK(!list.TakesNew(Message(salt)->GetHash()));
    BOOST_CHECK_EQUAL(list.Dropped(), 0U);
    CheckSnapshot(list.Snapshot());
    // Nothing kept can be taken before a round: TakeLater takes only what Add would take.
    BOOST_CHECK(list.TakeLater().empty());
    BOOST_CHECK_EQUAL(list.LaterCount(), 2 * MEMPOOL_MAX_OWN);
    while (list.Waiting()) {
        RunRound(list, [](const uint256&) { return CAmount{1000}; });
        BOOST_CHECK(list.Transactions() <= MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN);
    }
    BOOST_CHECK_EQUAL(list.Transactions(), MEMPOOL_MAX_TXS);
    BOOST_CHECK_EQUAL(list.Dropped(), MEMPOOL_MAX_NEW + 3 * MEMPOOL_MAX_OWN);

    // The txids kept for later: MEMPOOL_MAX_NEW new of 19 outputs each, so that the list stands near its bound of
    // outputs, and MEMPOOL_MAX_LATER kept; then markOwn's of 200 outputs each, which do not fit: MEMPOOL_MAX_OWN of
    // them are kept for later, and the ones past that are not kept.
    MempoolList full;
    full.SwitchOn(2);
    for (size_t i = 0; i < MEMPOOL_MAX_NEW; ++i) {
        BOOST_REQUIRE(full.Add(Arrive(Tx(salt++, std::vector<CScript>(19, OpReturn("x"))))) == MempoolList::Taken::TAKEN);
    }
    for (size_t i = 0; i < MEMPOOL_MAX_LATER; ++i) BOOST_REQUIRE(full.Add(Arrive(Message(salt++))) == MempoolList::Taken::LATER);
    answers.clear();
    for (size_t i = 0; i < 3 * MEMPOOL_MAX_OWN; ++i) {
        const CTransactionRef tx = Tx(salt++, std::vector<CScript>(200, OpReturn("y")));
        full.MarkOwn(tx->GetHash());
        BOOST_CHECK(full.TakesNew(tx->GetHash()));
        answers.push_back(full.Add(Arrive(tx)));
    }
    BOOST_CHECK_EQUAL(count(0, MEMPOOL_MAX_OWN, MempoolList::Taken::LATER), MEMPOOL_MAX_OWN);
    BOOST_CHECK_EQUAL(count(MEMPOOL_MAX_OWN, answers.size(), MempoolList::Taken::DROPPED), 2 * MEMPOOL_MAX_OWN);
    BOOST_CHECK_EQUAL(full.LaterCount(), MEMPOOL_MAX_LATER + MEMPOOL_MAX_OWN);
    BOOST_CHECK_EQUAL(full.Dropped(), 2 * MEMPOOL_MAX_OWN);
    BOOST_CHECK_EQUAL(full.Transactions(), MEMPOOL_MAX_NEW);
}

BOOST_AUTO_TEST_CASE(findcoins_chunks)
{
    // A round looks up the coins of the newcomers in the order they arrived until the next would pass
    // MEMPOOL_LOOKUP_OUTPOINTS: a transaction's coins are never split, one with more than MEMPOOL_LOOKUP_INPUTS
    // inputs counts one, and the rest wait for the next round.
    MempoolList list;
    list.SwitchOn(1);
    for (uint32_t i = 0; i < 100; ++i) list.Add(Arrive(Message(i, MEMPOOL_LOOKUP_INPUTS)));
    list.Add(Arrive(Message(500, 2400)));
    size_t rounds = 0;
    while (list.Waiting()) {
        const auto round = list.NextRound();
        BOOST_REQUIRE(!round.empty());
        size_t coins = 0;
        for (const auto& item : round) coins += item.second;
        BOOST_CHECK(coins <= MEMPOOL_LOOKUP_OUTPOINTS);
        if (rounds == 0) BOOST_CHECK_EQUAL(coins, (MEMPOOL_LOOKUP_OUTPOINTS / MEMPOOL_LOOKUP_INPUTS) * MEMPOOL_LOOKUP_INPUTS);
        for (const auto& item : round) list.LookedUp(item.first, nullopt);
        ++rounds;
    }
    // 100 of 64 coins: 78 in the first round (4,992), the other 22 and the large one (1) in the second.
    BOOST_CHECK_EQUAL(rounds, 2U);
}

BOOST_AUTO_TEST_CASE(confirming_reverts_on_disconnect)
{
    // The schedule of a block that leaves before the record wrote it: T is confirming in X; X is disconnected, so T
    // is unconfirmed again (a new sequence number); the mempool takes it back, which changes nothing; Y connects at the
    // same height without T, and the record writes Y: T stays, unconfirmed.
    MempoolList list;
    list.SwitchOn(1);
    const CTransactionRef t = Message(1);
    list.Add(Arrive(t));
    const uint256 x = ArithToUint256(arith_uint256(200));
    const uint256 y = ArithToUint256(arith_uint256(201));
    list.BlockConnected({t->GetHash()}, 200, x, Clock::now());
    const uint64_t confirming = list.Snapshot()->entries.at(0)->sequence;
    list.BlockDisconnected(x);
    const MempoolSnapshotRef s = list.Snapshot();
    BOOST_CHECK(!s->entries.at(0)->confirming);
    BOOST_CHECK(s->entries.at(0)->sequence > confirming);
    BOOST_CHECK(list.Add(Arrive(t)) == MempoolList::Taken::HELD);
    list.BlockConnected({Message(2)->GetHash()}, 200, y, Clock::now());
    list.BlocksWritten({{200, y}});
    BOOST_CHECK(list.Holds(t->GetHash()));
    BOOST_CHECK(list.Snapshot()->removals->empty());
}

BOOST_AUTO_TEST_CASE(confirmed_only_by_hash)
{
    // The record's report of a block lets go only of the transactions confirming in that block, matched by its hash:
    // another block at the same height lets go of nothing. The removal names the block.
    MempoolList list;
    list.SwitchOn(1);
    const CTransactionRef t = Message(1);
    list.Add(Arrive(t));
    const uint256 x = ArithToUint256(arith_uint256(300));
    list.BlockConnected({t->GetHash()}, 300, x, Clock::now());
    list.BlocksWritten({{300, ArithToUint256(arith_uint256(301))}});
    BOOST_CHECK(list.Holds(t->GetHash()));
    list.BlocksWritten({{300, x}});
    BOOST_CHECK(!list.Holds(t->GetHash()));
    const MempoolSnapshotRef s = list.Snapshot();
    BOOST_REQUIRE_EQUAL(s->removals->size(), 1U);
    BOOST_CHECK(s->removals->at(0).reason == MempoolRemovalReason::CONFIRMED);
    BOOST_CHECK(s->removals->at(0).block_hash == x);
    // A report about a transaction that is not confirming lets go of nothing.
    const CTransactionRef u = Message(2);
    list.Add(Arrive(u));
    list.BlocksWritten({{300, x}});
    BOOST_CHECK(list.Holds(u->GetHash()));
}

BOOST_AUTO_TEST_CASE(answer_about_a_block_that_left)
{
    // The record is asked about B; before the answer comes, B leaves the chain and C, which holds the transaction too,
    // takes its place. The answer about B changes nothing: the transaction stays, confirming in C, and is due about
    // C at once.
    MempoolList list;
    list.SwitchOn(1);
    const CTransactionRef t = Message(1);
    list.Add(Arrive(t));
    const uint256 b = ArithToUint256(arith_uint256(500));
    const uint256 c = ArithToUint256(arith_uint256(501));
    const Clock::time_point since = Clock::now();
    list.BlockConnected({t->GetHash()}, 500, b, since);
    const std::vector<MempoolList::Due> due = list.DueConfirming(since);
    BOOST_REQUIRE_EQUAL(due.size(), 1U);
    BOOST_REQUIRE(due[0].hash == b);
    list.BlockDisconnected(b);
    list.BlockConnected({t->GetHash()}, 500, c, since);
    list.Settle(due[0], /*recorded=*/true);
    BOOST_CHECK(list.Snapshot()->removals->empty());
    const std::shared_ptr<const MempoolEntry> entry = EntryOf(list.Snapshot(), t->GetHash());
    BOOST_REQUIRE(entry);
    BOOST_CHECK(entry->confirming && entry->confirming_hash == c && entry->confirming_height == 500);
    const std::vector<MempoolList::Due> again = list.DueConfirming(since);
    BOOST_REQUIRE_EQUAL(again.size(), 1U);
    BOOST_CHECK(again[0].hash == c && !again[0].last);
}

BOOST_AUTO_TEST_CASE(confirmed_at_the_first_ask_when_recorded_first)
{
    // The record wrote and reported X before the list heard of X (the report found nothing confirming): T is due at
    // once, the record is asked at the list's next step and holds X, and T leaves as CONFIRMED, without waiting for
    // MEMPOOL_CONFIRM_WAIT.
    MempoolList list;
    list.SwitchOn(1);
    const CTransactionRef t = Message(1);
    list.Add(Arrive(t));
    const uint256 x = ArithToUint256(arith_uint256(400));
    list.BlocksWritten({{400, x}});
    const Clock::time_point since = Clock::now();
    list.BlockConnected({t->GetHash()}, 400, x, since);
    BOOST_REQUIRE(list.NextDue());
    BOOST_CHECK(*list.NextDue() == since);
    const std::vector<MempoolList::Due> due = list.DueConfirming(since);
    BOOST_REQUIRE_EQUAL(due.size(), 1U);
    BOOST_CHECK(due[0].txid == t->GetHash() && due[0].height == 400 && due[0].hash == x && !due[0].last);
    list.Settle(due[0], /*recorded=*/true);
    const MempoolSnapshotRef s = list.Snapshot();
    BOOST_REQUIRE_EQUAL(s->removals->size(), 1U);
    BOOST_CHECK(s->removals->at(0).reason == MempoolRemovalReason::CONFIRMED);
    BOOST_CHECK(s->removals->at(0).block_hash == x);
    BOOST_CHECK(!list.NextDue());
}

BOOST_AUTO_TEST_CASE(asked_once_then_after_30s)
{
    // The usual order: the list hears of X before the record wrote it. The first ask finds X not held and T stays,
    // asked; it is not due again before MEMPOOL_CONFIRM_WAIT has passed since it became confirming. Then the record
    // is asked again: CONFIRMED if it holds X by then (U), MINED if not (T). A transaction confirming in another block
    // later is asked about that block anew.
    MempoolList list;
    list.SwitchOn(1);
    const CTransactionRef t = Message(1);
    const CTransactionRef u = Message(2);
    list.Add(Arrive(t));
    list.Add(Arrive(u));
    const uint256 x = ArithToUint256(arith_uint256(410));
    const Clock::time_point since = Clock::now();
    std::vector<uint256> both{t->GetHash(), u->GetHash()};
    std::sort(both.begin(), both.end());
    list.BlockConnected(both, 410, x, since);
    std::vector<MempoolList::Due> due = list.DueConfirming(since);
    BOOST_REQUIRE_EQUAL(due.size(), 2U);
    for (const MempoolList::Due& d : due) {
        BOOST_CHECK(!d.last);
        list.Settle(d, /*recorded=*/false);
    }
    BOOST_CHECK(list.Holds(t->GetHash()) && list.Holds(u->GetHash()));
    BOOST_REQUIRE(list.NextDue());
    BOOST_CHECK(*list.NextDue() == since + MEMPOOL_CONFIRM_WAIT);
    BOOST_CHECK(list.DueConfirming(since + MEMPOOL_CONFIRM_WAIT - Ms{1}).empty());
    due = list.DueConfirming(since + MEMPOOL_CONFIRM_WAIT);
    BOOST_REQUIRE_EQUAL(due.size(), 2U);
    for (const MempoolList::Due& d : due) {
        BOOST_CHECK(d.last);
        list.Settle(d, /*recorded=*/d.txid == u->GetHash());
    }
    const MempoolSnapshotRef s = list.Snapshot();
    BOOST_REQUIRE_EQUAL(s->removals->size(), 2U);
    for (const MempoolRemoval& r : *s->removals) {
        BOOST_CHECK(r.block_hash == x);
        BOOST_CHECK(r.reason == (r.txid == u->GetHash() ? MempoolRemovalReason::CONFIRMED : MempoolRemovalReason::MINED));
    }
    // Asked anew about another block.
    const CTransactionRef v = Message(3);
    list.Add(Arrive(v));
    list.BlockConnected({v->GetHash()}, 411, ArithToUint256(arith_uint256(411)), since);
    due = list.DueConfirming(since);
    BOOST_REQUIRE_EQUAL(due.size(), 1U);
    list.Settle(due[0], /*recorded=*/false);
    BOOST_CHECK(list.DueConfirming(since).empty());
    const uint256 y = ArithToUint256(arith_uint256(412));
    list.BlockDisconnected(ArithToUint256(arith_uint256(411)));
    list.BlockConnected({v->GetHash()}, 411, y, since);
    due = list.DueConfirming(since);
    BOOST_REQUIRE_EQUAL(due.size(), 1U);
    BOOST_CHECK(due[0].hash == y && !due[0].last);
}

BOOST_AUTO_TEST_CASE(mined_after_30s)
{
    // The record does not hold X after MEMPOOL_CONFIRM_WAIT (it is off, failed, paused or behind): T leaves as MINED
    // with X's hash. An answer about a transaction that meanwhile went back to the mempool, or is confirming in
    // another block, changes nothing.
    MempoolList list;
    list.SwitchOn(1);
    const CTransactionRef t = Message(1);
    const CTransactionRef u = Message(2);
    list.Add(Arrive(t));
    list.Add(Arrive(u));
    const uint256 x = ArithToUint256(arith_uint256(500));
    const Clock::time_point since = Clock::now();
    std::vector<uint256> both{t->GetHash(), u->GetHash()};
    std::sort(both.begin(), both.end());
    list.BlockConnected(both, 500, x, since);
    std::vector<MempoolList::Due> due = list.DueConfirming(since + MEMPOOL_CONFIRM_WAIT);
    BOOST_REQUIRE_EQUAL(due.size(), 2U);
    list.BlockDisconnected(x);
    list.BlockConnected({t->GetHash()}, 500, x, since);
    for (const MempoolList::Due& d : due) list.Settle(d, /*recorded=*/false);
    const MempoolSnapshotRef s = list.Snapshot();
    BOOST_REQUIRE_EQUAL(s->removals->size(), 1U);
    BOOST_CHECK(s->removals->at(0).txid == t->GetHash());
    BOOST_CHECK(s->removals->at(0).reason == MempoolRemovalReason::MINED);
    BOOST_CHECK(s->removals->at(0).block_hash == x);
    BOOST_CHECK(list.Holds(u->GetHash()));
}

BOOST_AUTO_TEST_CASE(gone_needs_two_checks)
{
    // T is mined in both branches of a reorganisation: between the disconnection of X and the connection of Y a check
    // finds it missing from the mempool once; the next check finds it confirming in Y and starts again, so T is not
    // GONE. U, which conflicts with a new block and which the mempool never took back (no event), is missing at two
    // checks in a row and leaves as GONE. V, present, stays.
    MempoolList list;
    list.SwitchOn(1);
    const CTransactionRef t = Message(1), u = Message(2), v = Message(3);
    for (const CTransactionRef& tx : {t, u, v}) list.Add(Arrive(tx));
    const uint256 x = ArithToUint256(arith_uint256(600)), y = ArithToUint256(arith_uint256(601));
    list.BlockConnected({t->GetHash()}, 600, x, Clock::now());
    list.BlockDisconnected(x);
    std::vector<uint256> checked = list.Unconfirmed();
    BOOST_CHECK_EQUAL(checked.size(), 3U);
    std::vector<bool> present;
    for (const uint256& txid : checked) present.push_back(txid == v->GetHash());
    list.Checked(checked, present);
    BOOST_CHECK(list.Holds(t->GetHash()) && list.Holds(u->GetHash()));
    list.BlockConnected({t->GetHash()}, 600, y, Clock::now());
    checked = list.Unconfirmed();
    BOOST_CHECK_EQUAL(checked.size(), 2U);
    present.clear();
    for (const uint256& txid : checked) present.push_back(txid == v->GetHash());
    list.Checked(checked, present);
    // T is confirming meanwhile: its missed check is forgotten too, so a later miss is a first one.
    list.Checked({t->GetHash()}, {false});
    BOOST_CHECK(list.Holds(t->GetHash()));
    BOOST_CHECK(!list.Holds(u->GetHash()));
    BOOST_CHECK(list.Holds(v->GetHash()));
    const MempoolSnapshotRef s = list.Snapshot();
    BOOST_REQUIRE_EQUAL(s->removals->size(), 1U);
    BOOST_CHECK(s->removals->at(0).txid == u->GetHash());
    BOOST_CHECK(s->removals->at(0).reason == MempoolRemovalReason::GONE);
}

BOOST_AUTO_TEST_CASE(own_marking)
{
    // markOwn before the transaction arrives marks its entry when it arrives; after, it makes the entry again with
    // `own`; it is remembered while the list is off; the last MEMPOOL_MAX_OWN txids are remembered, and an entry
    // whose txid is forgotten is not the user's own any more. A txid named again counts as named last.
    MempoolList list;
    const CTransactionRef first = Message(1);
    list.MarkOwn(first->GetHash());
    list.SwitchOn(1);
    list.Add(Arrive(first));
    BOOST_CHECK(list.Snapshot()->entries.at(0)->own);
    const CTransactionRef later = Message(2);
    list.Add(Arrive(later));
    BOOST_CHECK(!EntryOf(list.Snapshot(), later->GetHash())->own);
    list.MarkOwn(later->GetHash());
    BOOST_CHECK(EntryOf(list.Snapshot(), later->GetHash())->own);
    // 98 more named: 100 in all, both still own; naming `first` again makes it the last named.
    for (uint32_t i = 0; i < MEMPOOL_MAX_OWN - 2; ++i) list.MarkOwn(Message(1000 + i)->GetHash());
    list.MarkOwn(first->GetHash());
    list.MarkOwn(Message(5000)->GetHash());
    MempoolSnapshotRef s = list.Snapshot();
    BOOST_CHECK(EntryOf(s, first->GetHash())->own);
    BOOST_CHECK(!EntryOf(s, later->GetHash())->own);
    // Remembered while off.
    list.SwitchOff();
    list.SwitchOn(2);
    list.Add(Arrive(first));
    BOOST_CHECK(EntryOf(list.Snapshot(), first->GetHash())->own);
}

BOOST_AUTO_TEST_CASE(switch_off_forgets)
{
    // Switching off forgets every entry and removal, and the snapshot is null; switching on again begins anew: sequence
    // 0, nothing dropped. While off, nothing is taken.
    MempoolList list;
    BOOST_CHECK(!list.Snapshot());
    BOOST_CHECK(list.Add(Arrive(Message(1))) == MempoolList::Taken::OFF);
    list.SwitchOn(1);
    list.Add(Arrive(Message(1)));
    list.RemovedFromMempool(Message(1)->GetHash(), MempoolRemovalReason::EXPIRED);
    list.NotKept(1);
    list.Defer(Message(2)->GetHash(), 1000);
    list.SwitchOff();
    BOOST_CHECK_EQUAL(list.LaterCount(), 0U);
    BOOST_CHECK(!list.Snapshot());
    BOOST_CHECK_EQUAL(list.Transactions(), 0U);
    list.SwitchOn(2);
    const MempoolSnapshotRef s = list.Snapshot();
    BOOST_CHECK(s->entries.empty() && s->removals->empty());
    BOOST_CHECK_EQUAL(s->sequence, 0U);
    BOOST_CHECK_EQUAL(s->dropped, 0U);
    BOOST_CHECK_EQUAL(s->epoch, 2U);
}

// ---- The list with its thread, on a node ----

namespace {

//! An output the test's key can spend.
struct TestCoin {
    COutPoint outpoint;
    CAmount value{0};
};

struct ListSetup : public TestChain100Setup {
    CScript m_script;
    std::vector<TestCoin> m_coins;
    //! Every view a case made: stopped and ended before the node goes, also when the case failed half way.
    std::vector<std::shared_ptr<MempoolView>> m_views;

    ListSetup()
    {
        m_script = CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG;
        // Thirty more blocks, so that the coinbases of the first twenty-five are spendable from the next block on
        // (COINBASE_MATURITY).
        for (int i = 0; i < 30; ++i) m_coinbase_txns.push_back(CreateAndProcessBlock({}, m_script).vtx[0]);
        for (size_t i = 0; i < 25; ++i) m_coins.push_back({COutPoint(m_coinbase_txns[i]->GetHash(), 0), m_coinbase_txns[i]->vout[0].nValue});
    }

    TestCoin Take()
    {
        BOOST_REQUIRE(!m_coins.empty());
        const TestCoin coin = m_coins.front();
        m_coins.erase(m_coins.begin());
        return coin;
    }

    CMutableTransaction Spend(const std::vector<TestCoin>& coins, const std::vector<CTxOut>& outputs,
                              uint32_t sequence = CTxIn::SEQUENCE_FINAL)
    {
        CMutableTransaction tx;
        for (const TestCoin& coin : coins) tx.vin.emplace_back(coin.outpoint, CScript(), sequence);
        tx.vout = outputs;
        for (size_t i = 0; i < coins.size(); ++i) {
            const uint256 hash = SignatureHash(m_script, tx, uint32_t(i), SIGHASH_ALL, coins[i].value, SigVersion::BASE);
            std::vector<unsigned char> signature;
            BOOST_REQUIRE(coinbaseKey.Sign(hash, signature));
            signature.push_back(uint8_t(SIGHASH_ALL));
            tx.vin[i].scriptSig = CScript() << signature;
        }
        return tx;
    }

    //! A transaction with one OP_RETURN output, paying `fee`, its change to the test's key.
    CMutableTransaction Message(const std::string& text, CAmount fee = 10000)
    {
        const TestCoin coin = Take();
        return Spend({coin}, {CTxOut(0, OpReturn(text)), CTxOut(coin.value - fee, m_script)});
    }

    bool Submit(const CMutableTransaction& tx)
    {
        LOCK(cs_main);
        TxValidationState state;
        return AcceptToMemoryPool(*m_node.mempool, state, MakeTransactionRef(tx), nullptr, /*bypass_limits=*/false);
    }

    std::shared_ptr<MempoolView> MakeView(MempoolViewTestHooks hooks = {}, std::function<bool(int32_t, const uint256&)> holds = {})
    {
        if (!holds) holds = [](int32_t, const uint256&) { return false; };
        m_views.push_back(std::make_shared<MempoolView>(holds, std::move(hooks)));
        return m_views.back();
    }

    //! A view switched on, as init starts it, with what the mempool holds read.
    std::shared_ptr<MempoolView> StartView(MempoolViewTestHooks hooks = {}, std::function<bool(int32_t, const uint256&)> holds = {})
    {
        std::shared_ptr<MempoolView> view = MakeView(std::move(hooks), std::move(holds));
        view->Load(true);
        view->Start(m_node.mempool.get());
        BOOST_REQUIRE(WaitUntil([&] { return view->getMempoolSnapshot() != nullptr; }));
        return view;
    }

    ~ListSetup()
    {
        for (const std::shared_ptr<MempoolView>& view : m_views) {
            view->Stop();
            view->End();
        }
        SyncWithValidationInterfaceQueue();
    }
};

//! Waits until the view's snapshot satisfies `condition`.
bool WaitForList(MempoolView& view, const std::function<bool(const MempoolSnapshotRef&)>& condition)
{
    SyncWithValidationInterfaceQueue();
    return WaitUntil([&] { return condition(view.getMempoolSnapshot()); });
}

//! A look-up of the list's thread that a test holds: the hook waits inside the next look-up after Arm() until Open().
//! Shared with the hook, which may run after the case's body; OpenAtEnd opens it when the body ends, also after a
//! failed check, so that the thread is never left waiting.
struct HeldLookUp {
    std::atomic<bool> armed{false};
    std::promise<void> entered;
    std::shared_future<void> entered_future{entered.get_future().share()};
    std::promise<void> release;
    std::shared_future<void> released{release.get_future().share()};
    std::atomic<bool> opened{false};

    void Arm() { armed = true; }
    void Open()
    {
        if (!opened.exchange(true)) release.set_value();
    }
    void WaitEntered() const { entered_future.wait(); }
    //! The hook's part.
    void Pass()
    {
        if (!armed.exchange(false)) return;
        entered.set_value();
        released.wait();
    }
};
struct OpenAtEnd {
    std::shared_ptr<HeldLookUp> held;
    ~OpenAtEnd() { held->Open(); }
};

//! Counts the transactions the mempool took, as a validation interface registered after the list's: when it has
//! counted one, the list's callback for it has run.
struct AddedCounter final : public CValidationInterface {
    std::atomic<size_t> added{0};
    void TransactionAddedToMempool(const CTransactionRef&, uint64_t) override { ++added; }
};

//! What a listener of the list heard, and on which thread.
struct Heard {
    Mutex mutex;
    int calls GUARDED_BY(mutex){0};
    std::set<std::string> threads GUARDED_BY(mutex);
};

} // namespace

BOOST_FIXTURE_TEST_CASE(thread_switch, ListSetup)
{
    // setMempoolEnabled returns at once on the caller's thread; the work happens on opret-mempool, which the
    // listeners hear on. A switch before init has loaded the record does nothing; one after load() and before start()
    // is made at start(); start() without a mempool leaves the list off and does not assert; after stop() a switch does
    // nothing.
    auto heard = std::make_shared<Heard>();
    {
        std::shared_ptr<MempoolView> view = MakeView();
        std::unique_ptr<interfaces::Handler> listen = view->handleMempoolChanged([heard] {
            LOCK(heard->mutex);
            ++heard->calls;
            heard->threads.insert(util::ThreadGetInternalName());
        });
        view->setMempoolEnabled(true);
        view->Load(false);
        view->setMempoolEnabled(true);
        BOOST_CHECK(!view->getMempoolSnapshot());
        view->Start(m_node.mempool.get());
        BOOST_REQUIRE(WaitUntil([&] { return view->getMempoolSnapshot() != nullptr; }));
        BOOST_REQUIRE(WaitUntil([&] { return WITH_LOCK(heard->mutex, return heard->calls) >= 1; }));
        const Clock::time_point before = Clock::now();
        view->setMempoolEnabled(false);
        BOOST_CHECK(Clock::now() - before < Ms{100});
        BOOST_REQUIRE(WaitUntil([&] { return !view->getMempoolSnapshot(); }));
        BOOST_REQUIRE(WaitUntil([&] { return WITH_LOCK(heard->mutex, return heard->calls) >= 2; }));
        BOOST_CHECK(WITH_LOCK(heard->mutex, return heard->threads) == std::set<std::string>{MEMPOOL_THREAD_NAME});
        view->Stop();
        view->setMempoolEnabled(true);
        std::this_thread::sleep_for(Ms{300});
        BOOST_CHECK(!view->getMempoolSnapshot());
    }
    {
        std::shared_ptr<MempoolView> view = MakeView();
        view->Load(true);
        view->Start(nullptr);
        std::this_thread::sleep_for(Ms{300});
        BOOST_CHECK(!view->getMempoolSnapshot());
        view->Stop();
    }
}

BOOST_FIXTURE_TEST_CASE(on_off_epochs, ListSetup)
{
    // Switching on reads what the mempool holds, in a new epoch; switching off forgets it all; switching on again
    // begins another epoch, and a callback of the earlier registration that comes late is ignored.
    const CMutableTransaction before = Message("before");
    BOOST_REQUIRE(Submit(before));
    std::shared_ptr<MempoolView> view = StartView();
    MempoolSnapshotRef first = view->getMempoolSnapshot();
    BOOST_REQUIRE_EQUAL(first->entries.size(), 1U);
    BOOST_CHECK(first->entries[0]->tx.txid == before.GetHash());
    const uint64_t epoch = first->epoch;
    view->setMempoolEnabled(false);
    BOOST_REQUIRE(WaitUntil([&] { return !view->getMempoolSnapshot(); }));
    view->setMempoolEnabled(true);
    BOOST_REQUIRE(WaitUntil([&] { return view->getMempoolSnapshot() != nullptr; }));
    const MempoolSnapshotRef second = view->getMempoolSnapshot();
    BOOST_CHECK(second->epoch != 0 && second->epoch != epoch);
    BOOST_CHECK_EQUAL(second->entries.size(), 1U);
    // A late callback of the first registration (number 1) changes nothing.
    const CMutableTransaction late = Message("late");
    view->TransactionAdded(MakeTransactionRef(late), 1);
    std::this_thread::sleep_for(MEMPOOL_INTERVAL * 2);
    BOOST_CHECK(!EntryOf(view->getMempoolSnapshot(), late.GetHash()));
    // The current one adds it.
    BOOST_REQUIRE(Submit(late));
    BOOST_CHECK(WaitForList(*view, [&](const MempoolSnapshotRef& s) { return EntryOf(s, late.GetHash()) != nullptr; }));
    view->Stop();
    BOOST_CHECK(!view->getMempoolSnapshot());
}

BOOST_FIXTURE_TEST_CASE(order_is_idempotent, ListSetup)
{
    // A transaction the mempool took before the list read it, whose callback is delivered after the read, leaves the
    // list as the read made it; so does a removal delivered after a read that no longer found the transaction.
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    std::promise<void> holding;
    CallFunctionInValidationInterfaceQueue([&holding, released] {
        holding.set_value();
        released.wait();
    });
    holding.get_future().wait();
    const CMutableTransaction kept = Message("kept");
    BOOST_REQUIRE(Submit(kept));
    std::shared_ptr<MempoolView> view = StartView();
    const MempoolSnapshotRef read = view->getMempoolSnapshot();
    BOOST_REQUIRE_EQUAL(read->entries.size(), 1U);
    release.set_value();
    SyncWithValidationInterfaceQueue();
    std::this_thread::sleep_for(MEMPOOL_INTERVAL * 2);
    const MempoolSnapshotRef after = view->getMempoolSnapshot();
    BOOST_REQUIRE_EQUAL(after->entries.size(), 1U);
    // The look-up round may have filled in the fee meanwhile (the second change); the callback itself changed nothing.
    BOOST_CHECK(after->entries[0]->tx.txid == kept.GetHash());
    BOOST_CHECK(after->removals->empty());
    BOOST_CHECK(after->sequence <= 2);
    view->Stop();
}

BOOST_FIXTURE_TEST_CASE(mempool_removals, ListSetup)
{
    // The mempool's own removals reach the list with their reasons: a transaction replaced by one that pays more for
    // the same coin (REPLACED), one in conflict with a block's transaction (CONFLICT), one that stayed too long
    // (EXPIRED) and one that a full mempool let go (SIZE_LIMIT). The replacement joins the list.
    std::shared_ptr<MempoolView> view = StartView();
    const auto removal_of = [&](const uint256& txid) -> Optional<MempoolRemovalReason> {
        const MempoolSnapshotRef s = view->getMempoolSnapshot();
        for (const MempoolRemoval& removal : *s->removals) {
            if (removal.txid == txid) return removal.reason;
        }
        return nullopt;
    };
    const auto wait_removed = [&](const uint256& txid, MempoolRemovalReason reason) {
        BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef&) { return removal_of(txid).has_value(); }));
        BOOST_CHECK(*removal_of(txid) == reason);
    };
    // Replaced: both spend one coin; the first signals that it may be replaced, and the node replaces
    // (-mempoolreplacement, off by default in Ferrite).
    gArgs.ForceSetArg("-mempoolreplacement", "1");
    const TestCoin coin = Take();
    const CMutableTransaction first = Spend({coin}, {CTxOut(0, OpReturn("replaced")), CTxOut(coin.value - 10000, m_script)},
                                            /*sequence=*/0xfffffffd);
    BOOST_REQUIRE(Submit(first));
    const CMutableTransaction second = Spend({coin}, {CTxOut(0, OpReturn("replacing")), CTxOut(coin.value - 100000, m_script)});
    BOOST_REQUIRE(Submit(second));
    gArgs.ForceSetArg("-mempoolreplacement", "0");
    wait_removed(first.GetHash(), MempoolRemovalReason::REPLACED);
    BOOST_CHECK(EntryOf(view->getMempoolSnapshot(), second.GetHash()));
    // Conflict: a block holds another spend of the coin.
    const CMutableTransaction rival = Spend({coin}, {CTxOut(coin.value - 200000, m_script)});
    CreateAndProcessBlock({rival}, m_script);
    wait_removed(second.GetHash(), MempoolRemovalReason::CONFLICT);
    // Expired.
    const CMutableTransaction old = Message("expired");
    BOOST_REQUIRE(Submit(old));
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) { return EntryOf(s, old.GetHash()) != nullptr; }));
    {
        LOCK2(cs_main, m_node.mempool->cs);
        m_node.mempool->Expire(std::chrono::seconds{GetTime() + 1});
    }
    wait_removed(old.GetHash(), MempoolRemovalReason::EXPIRED);
    // The mempool full.
    const CMutableTransaction trimmed = Message("trimmed");
    BOOST_REQUIRE(Submit(trimmed));
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) { return EntryOf(s, trimmed.GetHash()) != nullptr; }));
    {
        LOCK2(cs_main, m_node.mempool->cs);
        m_node.mempool->TrimToSize(0);
    }
    wait_removed(trimmed.GetHash(), MempoolRemovalReason::SIZE_LIMIT);
    view->Stop();
}

BOOST_FIXTURE_TEST_CASE(fee_and_payer_looked_up, ListSetup)
{
    // After its round an entry has who paid (the script of the coin its first input spends) and its fee, worked out
    // as the record works them out; a transaction with more than MEMPOOL_LOOKUP_INPUTS inputs has who paid and no fee.
    std::shared_ptr<MempoolView> view = StartView();
    const CMutableTransaction tx = Message("fee", 12345);
    BOOST_REQUIRE(Submit(tx));
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) {
        const auto entry = EntryOf(s, tx.GetHash());
        return entry && entry->tx.paid_by_kind != PaidByKind::PENDING;
    }));
    const auto entry = EntryOf(view->getMempoolSnapshot(), tx.GetHash());
    BOOST_CHECK(entry->tx.paid_by_kind == PaidByKind::SCRIPT);
    BOOST_CHECK(entry->tx.paid_by == m_script);
    BOOST_CHECK_EQUAL(entry->tx.fee, 12345);
    BOOST_CHECK(!(entry->tx.tx_flags & TX_SPENT_PENDING));
    BOOST_CHECK_EQUAL(int{entry->tx.n_other}, 0);

    // 65 inputs: coins made by a transaction of 70 outputs, mined.
    const TestCoin coin = Take();
    std::vector<CTxOut> outputs(70, CTxOut(coin.value / 100, m_script));
    const CMutableTransaction split = Spend({coin}, outputs);
    CreateAndProcessBlock({split}, m_script);
    std::vector<TestCoin> coins;
    for (uint32_t i = 0; i < MEMPOOL_LOOKUP_INPUTS + 1; ++i) coins.push_back({COutPoint(split.GetHash(), i), coin.value / 100});
    const CMutableTransaction many = Spend(coins, {CTxOut(0, OpReturn("many")), CTxOut(coin.value / 2, m_script)});
    BOOST_REQUIRE(Submit(many));
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) {
        const auto entry = EntryOf(s, many.GetHash());
        return entry && entry->tx.paid_by_kind != PaidByKind::PENDING;
    }));
    const auto many_entry = EntryOf(view->getMempoolSnapshot(), many.GetHash());
    BOOST_CHECK(many_entry->tx.paid_by_kind == PaidByKind::SCRIPT);
    BOOST_CHECK_EQUAL(many_entry->tx.fee, -1);
    view->Stop();
}

BOOST_FIXTURE_TEST_CASE(lookup_back_off, ListSetup)
{
    // A look-up that held cs_main and the mempool's lock longer than MEMPOOL_LOOKUP_SLICE makes the next one wait
    // twice as long; one hold looks up at most MEMPOOL_LOOKUP_OUTPOINTS coins. Two requests answered one after the
    // other show it, as nothing else (no interval) spaces their look-ups.
    const CMutableTransaction tx = Message("slow");
    BOOST_REQUIRE(Submit(tx));
    Mutex mutex;
    std::vector<std::pair<Clock::time_point, size_t>> holds GUARDED_BY(mutex);
    std::atomic<bool> slow{false};
    MempoolViewTestHooks hooks;
    hooks.looking_up = [&](size_t coins) {
        if (!slow) return;
        LOCK(mutex);
        holds.emplace_back(Clock::now(), coins);
        if (holds.size() == 1) std::this_thread::sleep_for(Ms{60});
    };
    std::shared_ptr<MempoolView> view = StartView(hooks);
    // The round of the transaction read at the switch.
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) { return s->entries.size() == 1 && s->entries[0]->tx.fee >= 0; }));
    slow = true;
    std::atomic<int> answered{0};
    std::unique_ptr<interfaces::Handler> first = view->requestMempoolTransaction(tx.GetHash(), 10, 10, [&](bool, TxView) { ++answered; });
    std::unique_ptr<interfaces::Handler> second = view->requestMempoolTransaction(tx.GetHash(), 10, 10, [&](bool, TxView) { ++answered; });
    BOOST_REQUIRE(WaitUntil([&] { return answered == 2; }));
    {
        LOCK(mutex);
        BOOST_REQUIRE_EQUAL(holds.size(), 2U);
        BOOST_CHECK(holds[1].first - holds[0].first >= Ms{60} + Ms{120});
        for (const auto& hold : holds) BOOST_CHECK(hold.second <= MEMPOOL_LOOKUP_OUTPOINTS);
    }
    view->Stop();
}

BOOST_FIXTURE_TEST_CASE(tx_request_async, ListSetup)
{
    // A request is answered once, on opret-mempool, never inside the call: with the transaction as readTransaction
    // gives one (key {-1, 0}, no block, the coins it spends) cut to the two limits. A transaction the mempool does
    // not hold, or one without an OP_RETURN output, is not found; so is every request while the list is off. A coin
    // the node does not have (its transaction left the mempool between the two looks) is UNAVAILABLE, and the fee is
    // then not known.
    std::shared_ptr<MempoolView> view = StartView();
    // What `done` gave; the test reads it once it has seen the call counted under the mutex.
    struct Answer {
        Mutex mutex;
        int calls GUARDED_BY(mutex){0};
        bool found{false};
        TxView view;
        std::string thread;
    };
    const auto ask = [&](const uint256& txid, size_t max_row, size_t max_spent) {
        auto answer = std::make_shared<Answer>();
        std::unique_ptr<interfaces::Handler> handle = view->requestMempoolTransaction(txid, max_row, max_spent, [answer](bool found, TxView v) {
            LOCK(answer->mutex);
            ++answer->calls;
            answer->found = found;
            answer->view = std::move(v);
            answer->thread = util::ThreadGetInternalName();
        });
        BOOST_REQUIRE(WaitUntil([&] { return WITH_LOCK(answer->mutex, return answer->calls) > 0; }));
        std::this_thread::sleep_for(Ms{50});
        BOOST_CHECK_EQUAL(WITH_LOCK(answer->mutex, return answer->calls), 1);
        BOOST_CHECK_EQUAL(answer->thread, MEMPOOL_THREAD_NAME);
        return answer;
    };
    // A long row script and a spent coin whose script is kept apart (longer than SPENT_SCRIPT_INLINE_SIZE).
    const TestCoin coin = Take();
    const CScript long_payee = CScript() << OP_RETURN << std::vector<unsigned char>(100, 0x45);
    const CScript apart = CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIGVERIFY << std::vector<unsigned char>(80, 0x46) << OP_DROP << OP_TRUE;
    BOOST_REQUIRE(apart.size() > SPENT_SCRIPT_INLINE_SIZE);
    const CMutableTransaction fund = Spend({coin}, {CTxOut(coin.value / 2, apart), CTxOut(coin.value / 3, m_script)});
    CreateAndProcessBlock({fund}, m_script);
    CMutableTransaction tx;
    tx.vin.emplace_back(COutPoint(fund.GetHash(), 1));
    tx.vin.emplace_back(COutPoint(fund.GetHash(), 0));
    tx.vout = {CTxOut(0, long_payee), CTxOut(coin.value / 2, m_script)};
    for (size_t i = 0; i < 2; ++i) {
        const CScript& spent = i == 0 ? m_script : apart;
        const CAmount value = i == 0 ? coin.value / 3 : coin.value / 2;
        const uint256 hash = SignatureHash(spent, tx, uint32_t(i), SIGHASH_ALL, value, SigVersion::BASE);
        std::vector<unsigned char> signature;
        BOOST_REQUIRE(coinbaseKey.Sign(hash, signature));
        signature.push_back(uint8_t(SIGHASH_ALL));
        tx.vin[i].scriptSig = CScript() << signature;
    }
    const bool standard = fRequireStandard;
    fRequireStandard = false; // the script kept apart is not standard
    const bool accepted = Submit(tx);
    fRequireStandard = standard;
    BOOST_REQUIRE(accepted);

    const auto whole = ask(tx.GetHash(), SCRIPT_HEAD_SIZE, 1 << 20);
    BOOST_REQUIRE(whole->found);
    BOOST_CHECK(whole->view.txid == tx.GetHash());
    BOOST_CHECK(whole->view.key.height == -1 && whole->view.key.txpos == 0);
    BOOST_CHECK(whole->view.block_hash.IsNull() && whole->view.block_time == 0);
    BOOST_REQUIRE_EQUAL(whole->view.vin.size(), 2U);
    BOOST_CHECK(whole->view.vin[0].spent_state == SpentState::KNOWN);
    BOOST_CHECK(whole->view.vin[1].spent.out.scriptPubKey == apart);
    BOOST_CHECK_EQUAL(whole->view.vin[1].spent_script_size, apart.size());
    BOOST_CHECK_EQUAL(whole->view.fee, coin.value / 3 + coin.value / 2 - coin.value / 2);
    BOOST_REQUIRE_EQUAL(whole->view.vout.size(), 2U);
    BOOST_CHECK(whole->view.vout[0].is_row && whole->view.vout[0].row_n == 0);
    BOOST_CHECK(whole->view.vout[0].script == long_payee);
    CMutableTransaction rebuilt;
    BOOST_CHECK(whole->view.ToMutableTransaction(rebuilt) && rebuilt.GetHash() == tx.GetHash());

    const auto cut = ask(tx.GetHash(), 10, apart.size() - 1);
    BOOST_REQUIRE(cut->found);
    BOOST_CHECK_EQUAL(cut->view.vout[0].script.size(), 10U);
    BOOST_CHECK_EQUAL(cut->view.vout[0].script_size, long_payee.size());
    BOOST_CHECK(cut->view.vin[1].spent.out.scriptPubKey.empty());
    BOOST_CHECK_EQUAL(cut->view.vin[1].spent_script_size, apart.size());

    BOOST_CHECK(!ask(ArithToUint256(arith_uint256(12345)), 100, 100)->found);
    const TestCoin plain_coin = Take();
    const CMutableTransaction plain = Spend({plain_coin}, {CTxOut(plain_coin.value - 10000, m_script)});
    BOOST_REQUIRE(Submit(plain));
    BOOST_CHECK(!ask(plain.GetHash(), 100, 100)->found);

    // UNAVAILABLE: the funding transaction, still in the mempool, leaves it between the two looks of the request.
    const TestCoin parent_coin = Take();
    const CMutableTransaction parent = Spend({parent_coin}, {CTxOut(parent_coin.value - 10000, m_script)});
    BOOST_REQUIRE(Submit(parent));
    CMutableTransaction child = Spend({{COutPoint(parent.GetHash(), 0), parent_coin.value - 10000}},
                                      {CTxOut(0, OpReturn("child")), CTxOut(parent_coin.value - 30000, m_script)});
    BOOST_REQUIRE(Submit(child));
    view->Stop();
    MempoolViewTestHooks hooks;
    auto remove_parent = std::make_shared<std::atomic<bool>>(false);
    CTxMemPool* const mempool = m_node.mempool.get();
    const CTransaction parent_tx(parent);
    hooks.looking_up = [remove_parent, mempool, parent_tx](size_t) {
        if (!remove_parent->exchange(false)) return;
        // Called holding the mempool's lock (recursive), before the look-up.
        mempool->removeRecursive(parent_tx, MemPoolRemovalReason::CONFLICT);
    };
    view = StartView(hooks);
    std::this_thread::sleep_for(MEMPOOL_INTERVAL * 3);
    *remove_parent = true;
    const auto unavailable = ask(child.GetHash(), 100, 100);
    BOOST_REQUIRE(unavailable->found);
    BOOST_CHECK(unavailable->view.vin[0].spent_state == SpentState::UNAVAILABLE);
    BOOST_CHECK_EQUAL(unavailable->view.fee, -1);
    // Off: not found, on the list's thread.
    view->setMempoolEnabled(false);
    BOOST_REQUIRE(WaitUntil([&] { return !view->getMempoolSnapshot(); }));
    BOOST_CHECK(!ask(tx.GetHash(), 100, 100)->found);
    view->Stop();
}

BOOST_FIXTURE_TEST_CASE(request_withdrawn, ListSetup)
{
    // Releasing the handle withdraws a request: one released before its turn is dropped and `done` is never called;
    // one released during its look-up stops after it, and `done` is not called either. Requests that wait when the
    // list stops are answered "not found"; so is one made after the stop, on the list's thread.
    const CMutableTransaction tx = Message("withdrawn");
    BOOST_REQUIRE(Submit(tx));
    std::atomic<int> calls{0};
    auto held = std::make_shared<HeldLookUp>();
    MempoolViewTestHooks hooks;
    hooks.looking_up = [held](size_t) { held->Pass(); };
    std::shared_ptr<MempoolView> view = StartView(hooks);
    const OpenAtEnd open{held};
    // The round of the transaction read at the switch, before the hold is armed.
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) { return s->entries.size() == 1 && s->entries[0]->tx.fee >= 0; }));
    held->Arm();
    std::unique_ptr<interfaces::Handler> first = view->requestMempoolTransaction(tx.GetHash(), 100, 100, [&](bool, TxView) { ++calls; });
    std::unique_ptr<interfaces::Handler> second = view->requestMempoolTransaction(tx.GetHash(), 100, 100, [&](bool, TxView) { ++calls; });
    held->WaitEntered();
    first.reset();  // during its look-up
    second.reset(); // before its turn
    held->Open();
    std::this_thread::sleep_for(Ms{300});
    BOOST_CHECK_EQUAL(calls.load(), 0);
    view->Stop();

    // Waiting at the stop: the list's thread is held inside the look-up of another request, and stop() comes.
    auto held2 = std::make_shared<HeldLookUp>();
    hooks.looking_up = [held2](size_t) { held2->Pass(); };
    view = StartView(hooks);
    const OpenAtEnd open2{held2};
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) { return s->entries.size() == 1 && s->entries[0]->tx.fee >= 0; }));
    held2->Arm();
    auto found = std::make_shared<std::atomic<int>>(0);
    auto not_found = std::make_shared<std::atomic<int>>(0);
    const auto count = [found, not_found](bool f, TxView) { ++*(f ? found : not_found); };
    std::unique_ptr<interfaces::Handler> running = view->requestMempoolTransaction(tx.GetHash(), 100, 100, count);
    held2->WaitEntered();
    std::unique_ptr<interfaces::Handler> waiting = view->requestMempoolTransaction(tx.GetHash(), 100, 100, count);
    std::thread stopper([&] { view->Stop(); });
    std::this_thread::sleep_for(Ms{100});
    held2->Open();
    stopper.join();
    BOOST_CHECK(WaitUntil([&] { return *found + *not_found == 2; }));
    BOOST_CHECK_EQUAL(not_found->load(), 1); // the one that waited
    std::unique_ptr<interfaces::Handler> after = view->requestMempoolTransaction(tx.GetHash(), 100, 100, count);
    BOOST_CHECK(WaitUntil([&] { return *not_found == 2; }));
}

//! Holds the record's worker at a hook of the batch of a chosen block (before_write: before the write, so the record
//! does not show the block yet).
class BatchGate
{
    std::mutex m_mutex;
    std::condition_variable m_cv;
    uint256 m_target;
    bool m_armed{false};
    bool m_held{false};
    bool m_open{false};

public:
    void Arm()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_armed = true;
    }
    //! The block whose batch is held, once it is known (it is armed before the block is made).
    void Target(const uint256& hash)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_target = hash;
        }
        m_cv.notify_all();
    }
    void Pass(const BatchInfo& info)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (!m_armed || !info.tip) return;
        // The worker of the block's own batch waits until the test has named the block.
        m_cv.wait(lock, [&] { return !m_target.IsNull(); });
        if (info.tip->GetBlockHash() != m_target) return;
        m_armed = false;
        m_held = true;
        m_cv.notify_all();
        m_cv.wait(lock, [&] { return m_open; });
    }
    bool WaitHeld()
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_cv.wait_for(lock, std::chrono::seconds{20}, [&] { return m_held; });
    }
    void Open()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_open = true;
        }
        m_cv.notify_all();
    }
    ~BatchGate() { Open(); }
};

//! Opens the gate when the case's body ends, also after a failed check, before the record that waits at it goes.
struct OpenGateAtEnd {
    std::shared_ptr<BatchGate> gate;
    ~OpenGateAtEnd() { gate->Open(); }
};

//! A record that keeps its list of unconfirmed outputs, started as init starts it; its older blocks are not read, so
//! that it holds exactly the blocks the case connects.
std::shared_ptr<Record> StartRecord(const fs::path& path, CTxMemPool& mempool, RecordTestHooks hooks = {})
{
    Options options;
    options.record = true;
    options.mempool = true;
    options.explicit_options = EXPLICIT_RECORD;
    hooks.backfill_gate = [](int32_t) { return false; };
    auto record = std::make_shared<Record>(path, options, std::move(hooks));
    record->load();
    record->start(&mempool);
    BOOST_REQUIRE(WaitUntil([&] { return record->getMempoolSnapshot() != nullptr && record->getVisibility()->live_tip >= 0; }));
    return record;
}

bool Recorded(Record& record, const uint256& txid)
{
    TxKey key;
    return record.findTransaction(txid, key, nullptr) == ReadResult::FOUND;
}

BOOST_FIXTURE_TEST_CASE(flush_stops_the_list, ListSetup)
{
    // Shutdown() calls the record's flush() first, and resets the coins views before it calls stop(): the list stops
    // at the flush, so that no look-up of its reads them afterwards. After flush(), with a message arriving and
    // cs_main held by another thread, the snapshot is null, no look-up is made, and a request is answered "not
    // found" without waiting for cs_main.
    auto flushed = std::make_shared<std::atomic<bool>>(false);
    auto late_lookups = std::make_shared<std::atomic<int>>(0);
    RecordTestHooks hooks;
    hooks.mempool.looking_up = [flushed, late_lookups](size_t) {
        if (*flushed) ++*late_lookups;
    };
    std::shared_ptr<Record> record = StartRecord(GetDataDir() / "record", *m_node.mempool, hooks);
    record->flush();
    *flushed = true;
    BOOST_CHECK(!record->getMempoolSnapshot());
    const CMutableTransaction tx = Message("after the flush");
    BOOST_REQUIRE(Submit(tx));
    SyncWithValidationInterfaceQueue();

    std::promise<void> locked;
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    std::thread holder([&] {
        LOCK(cs_main);
        locked.set_value();
        released.wait();
    });
    locked.get_future().wait();
    auto calls = std::make_shared<std::atomic<int>>(0);
    auto found = std::make_shared<std::atomic<bool>>(true);
    std::unique_ptr<interfaces::Handler> request = record->requestMempoolTransaction(tx.GetHash(), 100, 100, [calls, found](bool f, TxView) {
        *found = f;
        ++*calls;
    });
    const bool answered = WaitUntil([&] { return *calls > 0; }, Ms{1000});
    release.set_value();
    holder.join();
    BOOST_CHECK(answered);
    BOOST_CHECK(!*found);
    std::this_thread::sleep_for(MEMPOOL_INTERVAL * 2);
    BOOST_CHECK_EQUAL(calls->load(), 1);
    BOOST_CHECK_EQUAL(late_lookups->load(), 0);
    BOOST_CHECK(!record->getMempoolSnapshot());
    record->stop();
}

BOOST_FIXTURE_TEST_CASE(confirmed_after_visibility, ListSetup)
{
    // The hand-over on a block (interfaces/opreturn.h, "The two lists as one"): the list lets a message go as
    // CONFIRMED only once the record's snapshot shows the block's rows. Held before it writes the block, the record
    // does not show the message, and the list holds it, confirming in that block, for as long as the worker is held
    // (its ask at the first step finds the block not held); once the worker goes on, it reports the block after it
    // published the snapshot that shows the rows, and the list lets the message go, as CONFIRMED with the block's
    // hash.
    auto gate = std::make_shared<BatchGate>();
    std::atomic<Record*> record_seen{nullptr};
    uint256 txid;
    std::atomic<int> reports{0}, reports_shown{0};
    RecordTestHooks hooks;
    hooks.before_write = [gate](const BatchInfo& info) { gate->Pass(info); };
    hooks.mempool.blocks_written = [&](const std::vector<std::pair<int32_t, uint256>>&) {
        ++reports;
        if (Record* record = record_seen.load()) reports_shown += Recorded(*record, txid);
    };
    std::shared_ptr<Record> record = StartRecord(GetDataDir() / "record", *m_node.mempool, hooks);
    const OpenGateAtEnd open_gate{gate};
    record_seen = record.get();
    const CMutableTransaction tx = Message("handed over");
    txid = tx.GetHash();
    BOOST_REQUIRE(Submit(tx));
    BOOST_REQUIRE(WaitUntil([&] {
        const auto entry = EntryOf(record->getMempoolSnapshot(), txid);
        return entry && entry->tx.paid_by_kind == PaidByKind::SCRIPT;
    }));

    gate->Arm();
    const CBlock block = CreateAndProcessBlock({tx}, m_script);
    gate->Target(block.GetHash());
    SyncWithValidationInterfaceQueue();
    BOOST_REQUIRE(gate->WaitHeld());
    // Held before the write: not in the record's snapshot, and in the list, confirming in the block, for as long as
    // the worker is held.
    BOOST_CHECK(!Recorded(*record, txid));
    BOOST_REQUIRE(WaitUntil([&] {
        const auto entry = EntryOf(record->getMempoolSnapshot(), txid);
        return entry && entry->confirming;
    }));
    std::this_thread::sleep_for(MEMPOOL_INTERVAL * 3);
    const auto confirming = EntryOf(record->getMempoolSnapshot(), txid);
    BOOST_REQUIRE(confirming);
    BOOST_CHECK(confirming->confirming_hash == block.GetHash());
    BOOST_CHECK_EQUAL(confirming->confirming_height, WITH_LOCK(cs_main, return ::ChainActive().Height()));
    BOOST_CHECK_EQUAL(reports.load(), 0);

    gate->Open();
    BOOST_REQUIRE(WaitUntil([&] { return !EntryOf(record->getMempoolSnapshot(), txid); }));
    BOOST_CHECK(reports.load() >= 1 && reports_shown.load() == reports.load());
    const MempoolSnapshotRef list = record->getMempoolSnapshot();
    BOOST_REQUIRE(!list->removals->empty());
    BOOST_CHECK(list->removals->back().txid == txid);
    BOOST_CHECK(list->removals->back().reason == MempoolRemovalReason::CONFIRMED);
    BOOST_CHECK(list->removals->back().block_hash == block.GetHash());
    BOOST_CHECK(Recorded(*record, txid));
    record->stop();
}

BOOST_FIXTURE_TEST_CASE(recorded_before_the_list_heard, ListSetup)
{
    // The order that the node allows and that used to keep a mined message for MEMPOOL_CONFIRM_WAIT: the record's
    // worker writes the block and reports it before the list's own callback has made the entry confirming, so the
    // report lets go of nothing. A validation interface registered between the two (the list registers again when it
    // is switched on again) holds the callbacks until the report has come. The list then asks the record at its next
    // step, and the message leaves as CONFIRMED in a few steps, not after 30 seconds.
    struct Reports {
        Mutex mutex;
        std::condition_variable_any cv;
        std::set<uint256> blocks GUARDED_BY(mutex);
    };
    auto reports = std::make_shared<Reports>();
    RecordTestHooks hooks;
    hooks.mempool.blocks_written = [reports](const std::vector<std::pair<int32_t, uint256>>& blocks) {
        LOCK(reports->mutex);
        for (const auto& block : blocks) reports->blocks.insert(block.second);
        reports->cv.notify_all();
    };
    struct Between : public CValidationInterface {
        std::shared_ptr<Reports> reports;
        uint256 txid;
        std::atomic<bool> waited{false};
        Between(std::shared_ptr<Reports> r, const uint256& t) : reports(std::move(r)), txid(t) {}
        void BlockConnected(const std::shared_ptr<const CBlock>& block, const CBlockIndex*) override
        {
            if (std::none_of(block->vtx.begin(), block->vtx.end(), [&](const CTransactionRef& tx) { return tx->GetHash() == txid; })) return;
            const uint256 hash = block->GetHash();
            WAIT_LOCK(reports->mutex, lock);
            waited = reports->cv.wait_for(lock, std::chrono::seconds{20}, [&]() EXCLUSIVE_LOCKS_REQUIRED(reports->mutex) { return reports->blocks.count(hash) > 0; });
        }
    };
    std::shared_ptr<Record> record = StartRecord(GetDataDir() / "record", *m_node.mempool, hooks);
    const CMutableTransaction tx = Message("recorded first");
    auto between = std::make_shared<Between>(reports, tx.GetHash());
    RegisterSharedValidationInterface(between);
    record->setMempoolEnabled(false);
    BOOST_REQUIRE(WaitUntil([&] { return !record->getMempoolSnapshot(); }));
    record->setMempoolEnabled(true);
    BOOST_REQUIRE(WaitUntil([&] { return record->getMempoolSnapshot() != nullptr; }));
    BOOST_REQUIRE(Submit(tx));
    BOOST_REQUIRE(WaitUntil([&] { return EntryOf(record->getMempoolSnapshot(), tx.GetHash()) != nullptr; }));

    const Clock::time_point mined = Clock::now();
    const CBlock block = CreateAndProcessBlock({tx}, m_script);
    SyncWithValidationInterfaceQueue();
    BOOST_CHECK(between->waited.load());
    BOOST_REQUIRE(WaitUntil([&] { return !EntryOf(record->getMempoolSnapshot(), tx.GetHash()); }, Ms{20000}));
    BOOST_CHECK(Clock::now() - mined < MEMPOOL_CONFIRM_WAIT / 2);
    const MempoolSnapshotRef list = record->getMempoolSnapshot();
    BOOST_REQUIRE(!list->removals->empty());
    BOOST_CHECK(list->removals->back().txid == tx.GetHash());
    BOOST_CHECK(list->removals->back().reason == MempoolRemovalReason::CONFIRMED);
    BOOST_CHECK(list->removals->back().block_hash == block.GetHash());
    UnregisterSharedValidationInterface(between);
    record->stop();
}

BOOST_FIXTURE_TEST_CASE(reorganisation_returns_a_message, ListSetup)
{
    // A message confirmed in a block that then leaves the chain: the mempool takes it back, and the list holds it
    // again as a new entry, unconfirmed, whose sequence number is above that of its removal; the record no longer
    // shows it. And a message confirming in a block that leaves before the record wrote it is unconfirmed again.
    // Whichever of the record's report and the list's callback comes first, the message leaves within a step or two
    // (recorded_before_the_list_heard pins the order that used to take MEMPOOL_CONFIRM_WAIT).
    std::shared_ptr<Record> record = StartRecord(GetDataDir() / "record", *m_node.mempool);
    const CMutableTransaction tx = Message("returned");
    BOOST_REQUIRE(Submit(tx));
    BOOST_REQUIRE(WaitUntil([&] { return EntryOf(record->getMempoolSnapshot(), tx.GetHash()) != nullptr; }));
    const CBlock block = CreateAndProcessBlock({tx}, m_script);
    SyncWithValidationInterfaceQueue();
    BOOST_REQUIRE(WaitUntil([&] { return !EntryOf(record->getMempoolSnapshot(), tx.GetHash()) && Recorded(*record, tx.GetHash()); }));
    const uint64_t removed = record->getMempoolSnapshot()->removals->back().sequence;
    {
        BlockValidationState state;
        CBlockIndex* index = WITH_LOCK(cs_main, return LookupBlockIndex(block.GetHash()));
        BOOST_REQUIRE(InvalidateBlock(state, Params(), index));
    }
    SyncWithValidationInterfaceQueue();
    BOOST_REQUIRE(WaitUntil([&] {
        const auto entry = EntryOf(record->getMempoolSnapshot(), tx.GetHash());
        return entry && !Recorded(*record, tx.GetHash());
    }));
    const auto back = EntryOf(record->getMempoolSnapshot(), tx.GetHash());
    BOOST_CHECK(!back->confirming);
    BOOST_CHECK(back->sequence > removed);

    // Confirming in a block the record has not written when it leaves: the worker is held meanwhile.
    auto hold = std::make_shared<WorkerHold>();
    record->stop();
    RecordTestHooks hooks;
    hooks.hold = hold;
    record = StartRecord(GetDataDir() / "record2", *m_node.mempool, hooks);
    BOOST_REQUIRE(WaitUntil([&] { return EntryOf(record->getMempoolSnapshot(), tx.GetHash()) != nullptr; }));
    hold->Close();
    BOOST_REQUIRE(hold->WaitUntilHeld(Ms{20000}));
    // (Its coinbase pays another script, so that it is not the block invalidated above.)
    const CBlock second = CreateAndProcessBlock({tx}, CScript() << OP_TRUE);
    SyncWithValidationInterfaceQueue();
    BOOST_REQUIRE(WaitUntil([&] {
        const auto entry = EntryOf(record->getMempoolSnapshot(), tx.GetHash());
        return entry && entry->confirming && entry->confirming_hash == second.GetHash();
    }));
    const uint64_t confirming = EntryOf(record->getMempoolSnapshot(), tx.GetHash())->sequence;
    {
        BlockValidationState state;
        CBlockIndex* index = WITH_LOCK(cs_main, return LookupBlockIndex(second.GetHash()));
        BOOST_REQUIRE(InvalidateBlock(state, Params(), index));
    }
    SyncWithValidationInterfaceQueue();
    BOOST_REQUIRE(WaitUntil([&] {
        const auto entry = EntryOf(record->getMempoolSnapshot(), tx.GetHash());
        return entry && !entry->confirming && entry->sequence > confirming;
    }));
    hold->Open();
    std::this_thread::sleep_for(MEMPOOL_INTERVAL * 3);
    const auto entry = EntryOf(record->getMempoolSnapshot(), tx.GetHash());
    BOOST_REQUIRE(entry);
    BOOST_CHECK(!entry->confirming);
    record->stop();
}

BOOST_FIXTURE_TEST_CASE(fake_matches_record, ListSetup)
{
    // The test double of the readers' tests is checked against the record: a record with its list and FakeRecord are
    // taken through "arrives, fee known, confirming, confirmed" and "confirming, block disconnected", and at each
    // step their snapshots agree in what a reader shows (the entries' txids, outputs and confirming fields in their
    // order; the removals' txids, reasons and block hashes).
    struct Shown {
        std::vector<std::tuple<uint256, std::vector<std::tuple<uint32_t, CAmount, uint32_t, std::vector<unsigned char>>>, bool, int32_t, uint256, bool>> entries;
        std::vector<std::tuple<uint256, MempoolRemovalReason, uint256>> removals;
        bool operator==(const Shown& other) const { return entries == other.entries && removals == other.removals; }
    };
    const auto shown = [](const MempoolSnapshotRef& s) {
        Shown out;
        for (const auto& e : s->entries) {
            std::vector<std::tuple<uint32_t, CAmount, uint32_t, std::vector<unsigned char>>> outputs;
            for (const MempoolOutput& o : e->outputs) outputs.emplace_back(o.vout, o.value, o.script_size, o.script_prefix);
            out.entries.emplace_back(e->tx.txid, outputs, e->confirming, e->confirming_height, e->confirming_hash, e->tx.fee >= 0);
        }
        for (const MempoolRemoval& r : *s->removals) out.removals.emplace_back(r.txid, r.reason, r.block_hash);
        return out;
    };
    // The entry a reader's test would write for a transaction: its OP_RETURN outputs, from the transaction itself.
    const auto unconfirmed = [](const CMutableTransaction& tx, CAmount fee) {
        MempoolEntry entry;
        entry.tx.txid = tx.GetHash();
        entry.tx.fee = fee;
        for (uint32_t i = 0; i < tx.vout.size(); ++i) {
            const CScript& script = tx.vout[i].scriptPubKey;
            if (!IsOpReturn(script)) continue;
            MempoolOutput output;
            output.vout = i;
            output.value = tx.vout[i].nValue;
            output.script_size = uint32_t(script.size());
            output.script_prefix.assign(script.begin(), script.end());
            entry.outputs.push_back(output);
        }
        return entry;
    };
    const auto confirming = [](MempoolEntry entry, int32_t height, const uint256& hash) {
        entry.confirming = true;
        entry.confirming_height = height;
        entry.confirming_hash = hash;
        return entry;
    };

    auto gate = std::make_shared<BatchGate>();
    auto round = std::make_shared<HeldLookUp>();
    RecordTestHooks hooks;
    hooks.before_write = [gate](const BatchInfo& info) { gate->Pass(info); };
    hooks.mempool.looking_up = [round](size_t) { round->Pass(); };
    std::shared_ptr<Record> record = StartRecord(GetDataDir() / "record", *m_node.mempool, hooks);
    const OpenAtEnd open{round};
    const OpenGateAtEnd open_gate{gate};
    FakeRecord fake;
    fake.SetMempool(true);

    // Arrives: the list's round is held, so that it shows the message before its fee is known. (After a
    // MEMPOOL_INTERVAL since the list's last snapshot, its new snapshot is due before its round.)
    std::this_thread::sleep_for(MEMPOOL_INTERVAL * 2);
    round->Arm();
    const CMutableTransaction tx = Message("compared");
    BOOST_REQUIRE(Submit(tx));
    round->WaitEntered();
    BOOST_REQUIRE(WaitUntil([&] { return EntryOf(record->getMempoolSnapshot(), tx.GetHash()) != nullptr; }));
    fake.PutUnconfirmed(unconfirmed(tx, -1));
    fake.PublishMempool();
    BOOST_CHECK(shown(record->getMempoolSnapshot()) == shown(fake.getMempoolSnapshot()));

    // Fee known.
    round->Open();
    BOOST_REQUIRE(WaitUntil([&] {
        const auto entry = EntryOf(record->getMempoolSnapshot(), tx.GetHash());
        return entry && entry->tx.fee >= 0;
    }));
    fake.PutUnconfirmed(unconfirmed(tx, 10000));
    fake.PublishMempool();
    BOOST_CHECK(shown(record->getMempoolSnapshot()) == shown(fake.getMempoolSnapshot()));

    // Confirming: the record's worker is held before it writes the block.
    gate->Arm();
    const CBlock block = CreateAndProcessBlock({tx}, m_script);
    gate->Target(block.GetHash());
    SyncWithValidationInterfaceQueue();
    BOOST_REQUIRE(gate->WaitHeld());
    const int32_t height = WITH_LOCK(cs_main, return ::ChainActive().Height());
    BOOST_REQUIRE(WaitUntil([&] {
        const auto entry = EntryOf(record->getMempoolSnapshot(), tx.GetHash());
        return entry && entry->confirming;
    }));
    fake.PutUnconfirmed(confirming(unconfirmed(tx, 10000), height, block.GetHash()));
    fake.PublishMempool();
    BOOST_CHECK(shown(record->getMempoolSnapshot()) == shown(fake.getMempoolSnapshot()));

    // Confirmed: the fake's recipe makes the record's step first (the block's rows), then the list's.
    gate->Open();
    BOOST_REQUIRE(WaitUntil([&] { return !EntryOf(record->getMempoolSnapshot(), tx.GetHash()); }));
    TxBrief brief;
    brief.txid = tx.GetHash();
    fake.AddRow({height, 0}, std::vector<unsigned char>(tx.vout[0].scriptPubKey.begin(), tx.vout[0].scriptPubKey.end()), brief);
    fake.SetBlock(height, block.GetHash(), block.nTime);
    fake.Show({{height, height}});
    fake.RemoveUnconfirmed(tx.GetHash(), MempoolRemovalReason::CONFIRMED, block.GetHash());
    fake.PublishMempool();
    BOOST_CHECK(shown(record->getMempoolSnapshot()) == shown(fake.getMempoolSnapshot()));

    // Confirming, block disconnected: the worker is held before it writes the block.
    record->stop();
    auto hold = std::make_shared<WorkerHold>();
    RecordTestHooks held_hooks;
    held_hooks.hold = hold;
    record = StartRecord(GetDataDir() / "record2", *m_node.mempool, held_hooks);
    FakeRecord fake2;
    fake2.SetMempool(true);
    const CMutableTransaction other = Message("disconnected");
    BOOST_REQUIRE(Submit(other));
    BOOST_REQUIRE(WaitUntil([&] {
        const auto entry = EntryOf(record->getMempoolSnapshot(), other.GetHash());
        return entry && entry->tx.fee >= 0;
    }));
    hold->Close();
    BOOST_REQUIRE(hold->WaitUntilHeld(Ms{20000}));
    const CBlock second = CreateAndProcessBlock({other}, m_script);
    SyncWithValidationInterfaceQueue();
    const int32_t second_height = WITH_LOCK(cs_main, return ::ChainActive().Height());
    BOOST_REQUIRE(WaitUntil([&] {
        const auto entry = EntryOf(record->getMempoolSnapshot(), other.GetHash());
        return entry && entry->confirming;
    }));
    fake2.PutUnconfirmed(confirming(unconfirmed(other, 10000), second_height, second.GetHash()));
    fake2.PublishMempool();
    BOOST_CHECK(shown(record->getMempoolSnapshot()) == shown(fake2.getMempoolSnapshot()));
    {
        BlockValidationState state;
        CBlockIndex* index = WITH_LOCK(cs_main, return LookupBlockIndex(second.GetHash()));
        BOOST_REQUIRE(InvalidateBlock(state, Params(), index));
    }
    SyncWithValidationInterfaceQueue();
    BOOST_REQUIRE(WaitUntil([&] {
        const auto entry = EntryOf(record->getMempoolSnapshot(), other.GetHash());
        return entry && !entry->confirming;
    }));
    fake2.PutUnconfirmed(unconfirmed(other, 10000));
    fake2.PublishMempool();
    BOOST_CHECK(shown(record->getMempoolSnapshot()) == shown(fake2.getMempoolSnapshot()));
    hold->Open();
    record->stop();
}

BOOST_FIXTURE_TEST_CASE(cheap_members_never_wait, ListSetup)
{
    // With cs_main and the mempool's lock held by another thread for two seconds, and the list's thread waiting for
    // them, getMempoolSnapshot, markOwn, setMempoolEnabled and requestMempoolTransaction each return within 100 ms.
    std::shared_ptr<MempoolView> view = StartView();
    std::promise<void> locked;
    std::thread holder([&] {
        LOCK2(cs_main, m_node.mempool->cs);
        locked.set_value();
        std::this_thread::sleep_for(Ms{2000});
    });
    locked.get_future().wait();
    // Switched off and on: the switch on waits for the mempool's lock.
    view->setMempoolEnabled(false);
    view->setMempoolEnabled(true);
    std::this_thread::sleep_for(Ms{200});
    const auto quick = [](const std::function<void()>& call) {
        const Clock::time_point begun = Clock::now();
        call();
        return Clock::now() - begun < Ms{100};
    };
    BOOST_CHECK(quick([&] { view->getMempoolSnapshot(); }));
    BOOST_CHECK(quick([&] { view->markOwn(ArithToUint256(arith_uint256(1))); }));
    BOOST_CHECK(quick([&] { view->setMempoolEnabled(true); }));
    std::unique_ptr<interfaces::Handler> request;
    BOOST_CHECK(quick([&] { request = view->requestMempoolTransaction(uint256(), 1, 1, [](bool, TxView) {}); }));
    holder.join();
    view->Stop();
}

BOOST_FIXTURE_TEST_CASE(failure_stops_the_list, ListSetup)
{
    // A failure on the list's thread (an exception, which in a node program nothing there throws; here a hook throws
    // inside a round's look-up) stops the list for good, as
    // stop() does: a listener hears it off, a switch on does nothing, a request made afterwards is still answered
    // "not found" on the list's thread, and Stop() returns at once.
    auto fail = std::make_shared<std::atomic<bool>>(false);
    MempoolViewTestHooks hooks;
    hooks.looking_up = [fail](size_t) {
        if (fail->exchange(false)) throw std::bad_alloc();
    };
    std::shared_ptr<MempoolView> view = StartView(std::move(hooks));
    // The listener looks at the snapshot itself; it holds the view weakly, as the view holds the listener.
    auto heard_off = std::make_shared<std::atomic<int>>(0);
    const std::weak_ptr<MempoolView> weak = view;
    std::unique_ptr<interfaces::Handler> listen = view->handleMempoolChanged([weak, heard_off] {
        const std::shared_ptr<MempoolView> held = weak.lock();
        if (held && !held->getMempoolSnapshot()) ++*heard_off;
    });
    *fail = true;
    BOOST_REQUIRE(Submit(Message("fails")));
    BOOST_REQUIRE(WaitUntil([&] { return !view->getMempoolSnapshot(); }));
    BOOST_CHECK(!*fail);
    BOOST_CHECK(WaitUntil([&] { return *heard_off >= 1; }));
    view->setMempoolEnabled(true);
    std::this_thread::sleep_for(MEMPOOL_INTERVAL * 2);
    BOOST_CHECK(!view->getMempoolSnapshot());
    struct Answer {
        Mutex mutex;
        int calls GUARDED_BY(mutex){0};
        bool found GUARDED_BY(mutex){true};
        std::string thread GUARDED_BY(mutex);
    };
    auto answer = std::make_shared<Answer>();
    std::unique_ptr<interfaces::Handler> request = view->requestMempoolTransaction(uint256(), 1, 1, [answer](bool found, TxView) {
        LOCK(answer->mutex);
        ++answer->calls;
        answer->found = found;
        answer->thread = util::ThreadGetInternalName();
    });
    BOOST_REQUIRE(WaitUntil([&] { return WITH_LOCK(answer->mutex, return answer->calls) > 0; }, Ms{5000}));
    {
        LOCK(answer->mutex);
        BOOST_CHECK_EQUAL(answer->calls, 1);
        BOOST_CHECK(!answer->found);
        BOOST_CHECK_EQUAL(answer->thread, MEMPOOL_THREAD_NAME);
    }
    const Clock::time_point before = Clock::now();
    view->Stop();
    BOOST_CHECK(Clock::now() - before < Ms{1000});
}

BOOST_FIXTURE_TEST_CASE(failure_answers_the_running_request, ListSetup)
{
    // A failure inside the look-up of a request: that request is answered "not found", once, on the list's thread,
    // and the list stops for good.
    auto fail = std::make_shared<std::atomic<bool>>(false);
    MempoolViewTestHooks hooks;
    hooks.looking_up = [fail](size_t) {
        if (fail->exchange(false)) throw std::bad_alloc();
    };
    std::shared_ptr<MempoolView> view = StartView(std::move(hooks));
    const CMutableTransaction tx = Message("asked for");
    BOOST_REQUIRE(Submit(tx));
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) {
        const auto entry = EntryOf(s, tx.GetHash());
        return entry && entry->tx.fee >= 0;
    }));
    *fail = true;
    auto calls = std::make_shared<std::atomic<int>>(0);
    auto found = std::make_shared<std::atomic<bool>>(true);
    auto thread = std::make_shared<std::string>();
    std::unique_ptr<interfaces::Handler> request = view->requestMempoolTransaction(tx.GetHash(), 100, 100, [calls, found, thread](bool f, TxView) {
        *found = f;
        *thread = util::ThreadGetInternalName();
        ++*calls;
    });
    BOOST_REQUIRE(WaitUntil([&] { return *calls > 0; }, Ms{5000}));
    BOOST_REQUIRE(WaitUntil([&] { return !view->getMempoolSnapshot(); }));
    std::this_thread::sleep_for(MEMPOOL_INTERVAL * 2);
    BOOST_CHECK_EQUAL(calls->load(), 1);
    BOOST_CHECK(!*found);
    BOOST_CHECK_EQUAL(*thread, MEMPOOL_THREAD_NAME);
    view->Stop();
}

BOOST_FIXTURE_TEST_CASE(timers_on_the_thread, ListSetup)
{
    // The thread's timers on the test clock, which moves only when the case moves it. A snapshot comes at most each
    // MEMPOOL_INTERVAL: a change while the clock stands is published only once it has moved on. A message confirming
    // in a block the record does not hold at the first ask stays confirming; at MEMPOOL_CONFIRM_WAIT the record is
    // asked again: CONFIRMED (with that block) when it holds the block by then, MINED when not. A message the
    // mempool let go of without an event (as for a block) is missing at the check MEMPOOL_GONE_CHECK_INTERVAL after
    // the switch on, and leaves as GONE only at the next.
    struct TestClock {
        Mutex mutex;
        Clock::time_point now GUARDED_BY(mutex){Clock::now()};
        std::set<uint256> held GUARDED_BY(mutex);
    };
    auto clock = std::make_shared<TestClock>();
    const auto advance = [&](Clock::duration by) { WITH_LOCK(clock->mutex, clock->now += by); };
    MempoolViewTestHooks hooks;
    hooks.now = [clock] { return WITH_LOCK(clock->mutex, return clock->now); };
    std::shared_ptr<MempoolView> view = StartView(hooks, [clock](int32_t, const uint256& hash) {
        LOCK(clock->mutex);
        return clock->held.count(hash) > 0;
    });
    const auto settle = [] { std::this_thread::sleep_for(Ms{300}); }; // the thread looks at the clock each 10 ms

    // At most one snapshot each MEMPOOL_INTERVAL.
    advance(MEMPOOL_INTERVAL * 2);
    const CMutableTransaction t = Message("confirmed");
    BOOST_REQUIRE(Submit(t));
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) { return EntryOf(s, t.GetHash()) != nullptr; }));
    const CMutableTransaction u = Message("mined");
    BOOST_REQUIRE(Submit(u));
    SyncWithValidationInterfaceQueue();
    settle();
    BOOST_CHECK(!EntryOf(view->getMempoolSnapshot(), u.GetHash()));
    advance(MEMPOOL_INTERVAL);
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) { return EntryOf(s, u.GetHash()) != nullptr; }));
    const CMutableTransaction v = Message("gone");
    BOOST_REQUIRE(Submit(v));
    for (int i = 0; i < 4; ++i) {
        advance(MEMPOOL_INTERVAL);
        settle();
    }
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) {
        const auto a = EntryOf(s, t.GetHash()), b = EntryOf(s, u.GetHash()), c = EntryOf(s, v.GetHash());
        return a && b && c && a->tx.fee >= 0 && b->tx.fee >= 0 && c->tx.fee >= 0;
    }));

    // T and U confirm in two blocks; the first asks find neither held.
    const CBlock x = CreateAndProcessBlock({t}, m_script);
    const CBlock y = CreateAndProcessBlock({u}, m_script);
    SyncWithValidationInterfaceQueue();
    settle();
    advance(MEMPOOL_INTERVAL);
    settle();
    {
        const MempoolSnapshotRef s = view->getMempoolSnapshot();
        BOOST_REQUIRE(EntryOf(s, t.GetHash()) && EntryOf(s, u.GetHash()));
        BOOST_CHECK(EntryOf(s, t.GetHash())->confirming && EntryOf(s, u.GetHash())->confirming);
    }
    // V leaves the mempool without an event.
    {
        CBlock gone;
        gone.vtx.push_back(MakeTransactionRef(v));
        LOCK2(cs_main, m_node.mempool->cs);
        m_node.mempool->removeForBlock(gone, uint32_t(::ChainActive().Height()), nullptr);
    }
    // The record holds X by the last ask; a moment before it nothing changes.
    WITH_LOCK(clock->mutex, clock->held.insert(x.GetHash()));
    advance(MEMPOOL_CONFIRM_WAIT - MEMPOOL_INTERVAL * 2);
    settle();
    BOOST_CHECK(EntryOf(view->getMempoolSnapshot(), t.GetHash()) && EntryOf(view->getMempoolSnapshot(), u.GetHash()));
    advance(MEMPOOL_INTERVAL * 2);
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) { return !EntryOf(s, t.GetHash()) && !EntryOf(s, u.GetHash()); }));
    {
        const MempoolSnapshotRef s = view->getMempoolSnapshot();
        std::map<uint256, MempoolRemoval> removed;
        for (const MempoolRemoval& r : *s->removals) removed[r.txid] = r;
        BOOST_REQUIRE(removed.count(t.GetHash()) && removed.count(u.GetHash()));
        BOOST_CHECK(removed[t.GetHash()].reason == MempoolRemovalReason::CONFIRMED && removed[t.GetHash()].block_hash == x.GetHash());
        BOOST_CHECK(removed[u.GetHash()].reason == MempoolRemovalReason::MINED && removed[u.GetHash()].block_hash == y.GetHash());
        BOOST_CHECK(EntryOf(s, v.GetHash()));
    }
    // The first check (MEMPOOL_GONE_CHECK_INTERVAL after the switch on) finds V missing once: it stays; the next,
    // MEMPOOL_GONE_CHECK_INTERVAL later and not sooner, finds it missing again: GONE.
    advance(MEMPOOL_GONE_CHECK_INTERVAL);
    settle();
    advance(MEMPOOL_GONE_CHECK_INTERVAL - MEMPOOL_INTERVAL);
    settle();
    BOOST_CHECK(EntryOf(view->getMempoolSnapshot(), v.GetHash()));
    advance(MEMPOOL_INTERVAL);
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) { return !EntryOf(s, v.GetHash()); }));
    const MempoolSnapshotRef s = view->getMempoolSnapshot();
    BOOST_CHECK(s->removals->back().txid == v.GetHash() && s->removals->back().reason == MempoolRemovalReason::GONE);
    view->Stop();
}

BOOST_FIXTURE_TEST_CASE(first_seen_from_the_mempool, ListSetup)
{
    // first_seen is the earliest time the node's mempool held the transaction, as far as the list learned it. A, in
    // the mempool before the switch on, has the mempool's time at once. B, heard of by its callback (as a saved
    // mempool loaded at a start is), has the time of the call until its look-up, which finds the mempool's earlier
    // time. On the test clock, which moves only when the case moves it, so that each snapshot is the one expected.
    struct TestClock {
        Mutex mutex;
        Clock::time_point now GUARDED_BY(mutex){Clock::now()};
    };
    auto clock = std::make_shared<TestClock>();
    const auto advance = [&](Clock::duration by) { WITH_LOCK(clock->mutex, clock->now += by); };
    const auto settle = [] { std::this_thread::sleep_for(Ms{300}); }; // the thread looks at the clock each 10 ms
    MempoolViewTestHooks hooks;
    hooks.now = [clock] { return WITH_LOCK(clock->mutex, return clock->now); };
    // The look-ups the list makes: B must arrive after A's first one, or both are looked up together.
    auto holds = std::make_shared<std::atomic<int>>(0);
    hooks.looking_up = [holds](size_t) { ++*holds; };
    const int64_t a_time = GetTime() - 2 * 24 * 60 * 60;
    const int64_t b_time = GetTime() - 24 * 60 * 60;
    TestMemPoolEntryHelper pooled;
    const CMutableTransaction a = Message("in the mempool at the switch on");
    {
        LOCK2(cs_main, m_node.mempool->cs);
        m_node.mempool->addUnchecked(pooled.Time(a_time).FromTx(a));
    }
    std::shared_ptr<MempoolView> view = StartView(hooks);
    // The snapshot of the switch on: A before its look-up.
    {
        const std::shared_ptr<const MempoolEntry> e = EntryOf(view->getMempoolSnapshot(), a.GetHash());
        BOOST_REQUIRE(e);
        BOOST_CHECK_EQUAL(e->tx.fee, -1);
        BOOST_CHECK_EQUAL(e->first_seen, a_time);
    }
    BOOST_REQUIRE(WaitUntil([&] { return *holds >= 1; }));
    const CMutableTransaction b = Message("heard of by its callback");
    {
        LOCK2(cs_main, m_node.mempool->cs);
        m_node.mempool->addUnchecked(pooled.Time(b_time).FromTx(b));
    }
    const int64_t called = GetTime();
    GetMainSignals().TransactionAddedToMempool(MakeTransactionRef(b), /*mempool_sequence=*/0);
    SyncWithValidationInterfaceQueue();
    // The next snapshot is published before B's round: the time of the call.
    advance(MEMPOOL_INTERVAL);
    settle();
    {
        const std::shared_ptr<const MempoolEntry> e = EntryOf(view->getMempoolSnapshot(), b.GetHash());
        BOOST_REQUIRE(e);
        BOOST_CHECK_EQUAL(e->tx.fee, -1);
        BOOST_CHECK(e->first_seen >= called && e->first_seen <= GetTime());
    }
    // After the look-up: the mempool's time, for both.
    advance(MEMPOOL_INTERVAL);
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) {
        const auto e = EntryOf(s, b.GetHash());
        return e && e->tx.fee >= 0;
    }));
    const MempoolSnapshotRef s = view->getMempoolSnapshot();
    BOOST_REQUIRE(EntryOf(s, a.GetHash()) && EntryOf(s, b.GetHash()));
    BOOST_CHECK_EQUAL(EntryOf(s, a.GetHash())->first_seen, a_time);
    BOOST_CHECK_EQUAL(EntryOf(s, b.GetHash())->first_seen, b_time);
    view->Stop();
}

BOOST_FIXTURE_TEST_CASE(switch_on_keeps_the_rest_for_later, ListSetup)
{
    // A mempool of 256 messages (the oldest; 64 inputs each), 600 transactions without an OP_RETURN output and 1,300
    // more messages. The switch on takes the 256, keeps MEMPOOL_MAX_LATER of the rest by txid and
    // counts the 300 past them; the rounds take every one kept, each once, and the list never passes its bound. The
    // inputs spend made-up coins, so no fee is known: the oldest leave a full list first, and the kept ones stay.
    TestMemPoolEntryHelper pooled;
    uint32_t salt = 7000000;
    std::set<uint256> kept;
    {
        LOCK2(cs_main, m_node.mempool->cs);
        for (int i = 0; i < 256; ++i) m_node.mempool->addUnchecked(pooled.Time(100 + i).FromTx(Tx(salt++, {OpReturn("old message")}, 64)));
        for (int i = 0; i < 600; ++i) {
            CMutableTransaction tx;
            tx.vin.emplace_back(COutPoint(ArithToUint256(arith_uint256(salt++)), 7));
            tx.vout.emplace_back(1000, CScript() << OP_TRUE);
            m_node.mempool->addUnchecked(pooled.Time(1000 + i).FromTx(tx));
        }
        for (int i = 0; i < 1300; ++i) {
            const CTransactionRef tx = Tx(salt++, {OpReturn("later message")});
            if (i < int(MEMPOOL_MAX_LATER)) kept.insert(tx->GetHash());
            m_node.mempool->addUnchecked(pooled.Time(100000 + i).FromTx(tx));
        }
    }
    std::shared_ptr<MempoolView> view = StartView();
    size_t most = 0;
    const bool settled = WaitUntil([&] {
        const MempoolSnapshotRef s = view->getMempoolSnapshot();
        most = std::max(most, s->entries.size());
        return s->entries.size() == MEMPOOL_MAX_TXS && s->dropped == 556;
    }, Ms{40000});
    BOOST_CHECK(settled);
    BOOST_CHECK(most <= MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW);
    const MempoolSnapshotRef last = view->getMempoolSnapshot();
    std::set<uint256> txids;
    for (const auto& e : last->entries) txids.insert(e->tx.txid);
    BOOST_CHECK_EQUAL(txids.size(), last->entries.size());
    BOOST_CHECK(txids == kept);
    view->Stop();
}

BOOST_FIXTURE_TEST_CASE(flood_kept_for_later_through_callbacks, ListSetup)
{
    // 600 messages accepted while no round can run (the case holds cs_main until the list's callbacks have heard of
    // all of them): the callbacks take MEMPOOL_MAX_NEW and keep the rest for later; the rounds after take them. None
    // lost, none twice, none counted as dropped.
    std::shared_ptr<MempoolView> view = StartView();
    auto heard = std::make_shared<AddedCounter>();
    RegisterSharedValidationInterface(heard);
    std::vector<CMutableTransaction> txs;
    for (int c = 0; c < 24; ++c) {
        TestCoin coin = Take();
        for (int k = 0; k < 25; ++k) {
            const CMutableTransaction tx = Spend({coin}, {CTxOut(0, OpReturn(strprintf("flood %d %d", c, k))), CTxOut(coin.value - 10000, m_script)});
            coin = TestCoin{COutPoint(tx.GetHash(), 1), coin.value - 10000};
            txs.push_back(tx);
        }
    }
    size_t accepted = 0;
    bool all_heard;
    {
        LOCK(cs_main);
        for (const CMutableTransaction& tx : txs) {
            TxValidationState state;
            if (AcceptToMemoryPool(*m_node.mempool, state, MakeTransactionRef(tx), nullptr, /*bypass_limits=*/false)) ++accepted;
        }
        all_heard = WaitUntil([&] { return heard->added == accepted; });
    }
    UnregisterSharedValidationInterface(heard);
    BOOST_CHECK_EQUAL(accepted, txs.size());
    BOOST_CHECK(all_heard);
    BOOST_CHECK(WaitForList(*view, [&](const MempoolSnapshotRef& s) { return s && s->entries.size() == accepted; }));
    const MempoolSnapshotRef last = view->getMempoolSnapshot();
    std::set<uint256> txids;
    for (const auto& e : last->entries) txids.insert(e->tx.txid);
    BOOST_CHECK_EQUAL(txids.size(), last->entries.size());
    size_t found = 0;
    for (const CMutableTransaction& tx : txs) found += txids.count(tx.GetHash());
    BOOST_CHECK_EQUAL(found, accepted);
    BOOST_CHECK_EQUAL(last->dropped, 0U);
    view->Stop();
}

BOOST_FIXTURE_TEST_CASE(arrival_not_added_once_the_mempool_let_go, ListSetup)
{
    // The arrivals read at a switch on are made holding no lock and added holding the mempool's lock, and only while
    // the mempool still holds them: one it let go of meanwhile (here without an event, as for a block) is not added.
    const CMutableTransaction gone = Message("let go of");
    const CMutableTransaction kept = Message("kept");
    BOOST_REQUIRE(Submit(gone));
    BOOST_REQUIRE(Submit(kept));
    // The node tells of each submission on its scheduler thread, a moment later. The list must not hear that here: a
    // list that is told of the first transaction after the mempool let go of it takes it, as it takes whatever the
    // node tells it of, and in this case no event of a block follows that would take it out again. So both
    // notifications are let through before the list starts.
    SyncWithValidationInterfaceQueue();
    CTxMemPool* const mempool = m_node.mempool.get();
    const CTransactionRef gone_ref = MakeTransactionRef(gone);
    auto made = std::make_shared<std::atomic<bool>>(false);
    MempoolViewTestHooks hooks;
    hooks.arrivals_made = [mempool, gone_ref, made] {
        if (made->exchange(true)) return;
        CBlock block;
        block.vtx.push_back(gone_ref);
        LOCK2(cs_main, mempool->cs);
        mempool->removeForBlock(block, uint32_t(::ChainActive().Height()), nullptr);
    };
    std::shared_ptr<MempoolView> view = StartView(hooks);
    // The switch on's snapshot is published after its arrivals were added.
    const MempoolSnapshotRef s = view->getMempoolSnapshot();
    BOOST_CHECK(*made);
    BOOST_CHECK(EntryOf(s, kept.GetHash()));
    BOOST_CHECK(!EntryOf(s, gone.GetHash()));
    view->Stop();
}

BOOST_FIXTURE_TEST_CASE(no_look_up_after_the_coins_views_reset, ListSetup)
{
    // The second guard: Shutdown() resets the coins views before it stops the record. A round after that (were the
    // list not stopped at the flush) finds nothing to look up in: it leaves its transactions waiting, and the program
    // goes on. The case holds cs_main while a message arrives, so that its round waits, and resets the views then.
    std::shared_ptr<MempoolView> view = StartView();
    auto heard = std::make_shared<AddedCounter>();
    RegisterSharedValidationInterface(heard);
    const CMutableTransaction tx = Message("waits");
    bool all_heard;
    {
        LOCK(cs_main);
        BOOST_REQUIRE(Submit(tx));
        all_heard = WaitUntil([&] { return heard->added == 1; });
        ::ChainstateActive().ResetCoinsViews();
    }
    UnregisterSharedValidationInterface(heard);
    BOOST_CHECK(all_heard);
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) { return EntryOf(s, tx.GetHash()) != nullptr; }));
    std::this_thread::sleep_for(MEMPOOL_INTERVAL * 3);
    const std::shared_ptr<const MempoolEntry> entry = EntryOf(view->getMempoolSnapshot(), tx.GetHash());
    BOOST_REQUIRE(entry);
    BOOST_CHECK_EQUAL(entry->tx.fee, -1);
    BOOST_CHECK(entry->tx.paid_by_kind == PaidByKind::PENDING);
    view->Stop();
}

BOOST_FIXTURE_TEST_CASE(hold_stops_after_the_slice, ListSetup)
{
    // A hold of the node's locks stops once MEMPOOL_LOOKUP_SLICE has passed: a round before its next transaction, a
    // request before its next MEMPOOL_LOOKUP_INPUTS coins. What it did not look up waits for the next hold, and each
    // hold looks up its first step. The look-up hook moves the test clock by MEMPOOL_LOOKUP_SLICE in each hold, as
    // reads that miss the coins cache would, and records how many coins each hold was for.
    struct TestClock {
        Mutex mutex;
        Clock::time_point now GUARDED_BY(mutex){Clock::now()};
        std::vector<size_t> holds GUARDED_BY(mutex);
    };
    auto clock = std::make_shared<TestClock>();
    const auto holds = [&] { return WITH_LOCK(clock->mutex, return clock->holds); };
    const auto advance = [&] {
        WITH_LOCK(clock->mutex, clock->now += MEMPOOL_INTERVAL);
        std::this_thread::sleep_for(Ms{50}); // the thread looks at the clock each 10 ms
    };
    MempoolViewTestHooks hooks;
    hooks.now = [clock] { return WITH_LOCK(clock->mutex, return clock->now); };
    hooks.looking_up = [clock](size_t coins) {
        LOCK(clock->mutex);
        clock->holds.push_back(coins);
        clock->now += MEMPOOL_LOOKUP_SLICE;
    };
    std::shared_ptr<MempoolView> view = StartView(hooks);
    // A first round, so that the next is due only when the case moves the clock.
    BOOST_REQUIRE(Submit(Message("first")));
    BOOST_REQUIRE(WaitUntil([&] { return holds().size() == 1; }));
    // Three messages of one coin each in the next round: one transaction a hold.
    std::vector<CMutableTransaction> txs{Message("a"), Message("b"), Message("c")};
    for (const CMutableTransaction& tx : txs) BOOST_REQUIRE(Submit(tx));
    SyncWithValidationInterfaceQueue();
    const auto all_looked_up = [&](const MempoolSnapshotRef& s) {
        for (const CMutableTransaction& tx : txs) {
            const auto e = EntryOf(s, tx.GetHash());
            if (!e || e->tx.fee < 0) return false;
        }
        return true;
    };
    for (int i = 0; i < 40 && !all_looked_up(view->getMempoolSnapshot()); ++i) advance();
    BOOST_CHECK(all_looked_up(view->getMempoolSnapshot()));
    BOOST_CHECK(holds() == std::vector<size_t>({1, 3, 2, 1}));

    // A request for a transaction of 2 * MEMPOOL_LOOKUP_INPUTS + 2 inputs: three holds, each going on where the last
    // stopped. (Its coins are made up: none is found.)
    const CTransactionRef big = Tx(9000, {OpReturn("many inputs")}, 2 * MEMPOOL_LOOKUP_INPUTS + 2);
    {
        TestMemPoolEntryHelper pooled;
        LOCK2(cs_main, m_node.mempool->cs);
        m_node.mempool->addUnchecked(pooled.FromTx(big));
    }
    auto answer = std::make_shared<std::atomic<int>>(-1);
    auto inputs = std::make_shared<std::atomic<size_t>>(0);
    std::unique_ptr<interfaces::Handler> request = view->requestMempoolTransaction(big->GetHash(), 100, 100, [answer, inputs](bool found, TxView tx) {
        *inputs = tx.vin.size();
        *answer = found ? 1 : 0;
    });
    for (int i = 0; i < 40 && *answer < 0; ++i) advance();
    BOOST_CHECK_EQUAL(answer->load(), 1);
    BOOST_CHECK_EQUAL(inputs->load(), big->vin.size());
    BOOST_CHECK(holds() == std::vector<size_t>({1, 3, 2, 1, big->vin.size(), MEMPOOL_LOOKUP_INPUTS + 2, 2}));
    view->Stop();
}

BOOST_FIXTURE_TEST_CASE(reorg_removal_and_random_epochs, ListSetup)
{
    // The mempool's REORG reason reaches the list as REORG: a message spending a coinbase that is just mature leaves
    // when the tip is disconnected and the coinbase is immature again. And each switch on chooses its epoch at
    // random: two lists' epochs differ, and neither is a small count.
    std::shared_ptr<MempoolView> view = StartView();
    const std::shared_ptr<MempoolView> other = StartView();
    const uint64_t epochs[]{view->getMempoolSnapshot()->epoch, other->getMempoolSnapshot()->epoch};
    BOOST_CHECK(epochs[0] != epochs[1]);
    for (const uint64_t epoch : epochs) BOOST_CHECK(epoch > (uint64_t{1} << 24));
    other->Stop();

    const CTransactionRef coinbase = m_coinbase_txns[m_coinbase_txns.size() - COINBASE_MATURITY];
    const TestCoin young{COutPoint(coinbase->GetHash(), 0), coinbase->vout[0].nValue};
    const CMutableTransaction tx = Spend({young}, {CTxOut(0, OpReturn("immature again")), CTxOut(young.value - 10000, m_script)});
    BOOST_REQUIRE(Submit(tx));
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) { return EntryOf(s, tx.GetHash()) != nullptr; }));
    {
        BlockValidationState state;
        CBlockIndex* tip = WITH_LOCK(cs_main, return ::ChainActive().Tip());
        BOOST_REQUIRE(InvalidateBlock(state, Params(), tip));
    }
    BOOST_REQUIRE(WaitForList(*view, [&](const MempoolSnapshotRef& s) { return !EntryOf(s, tx.GetHash()); }));
    const MempoolSnapshotRef s = view->getMempoolSnapshot();
    BOOST_REQUIRE(!s->removals->empty());
    BOOST_CHECK(s->removals->back().txid == tx.GetHash());
    BOOST_CHECK(s->removals->back().reason == MempoolRemovalReason::REORG);
    view->Stop();
}

BOOST_FIXTURE_TEST_CASE(list_with_the_record_off_and_stopped, ListSetup)
{
    // The list is kept while the record is off (the tab's choice in ferrite-qt-fext): a message joins it. The record's
    // stop() stops it: the snapshot is null from then on.
    Options options;
    options.record = false;
    options.mempool = true;
    RecordTestHooks hooks;
    hooks.backfill_gate = [](int32_t) { return false; };
    auto record = std::make_shared<Record>(GetDataDir() / "record", options, std::move(hooks));
    record->load();
    record->start(m_node.mempool.get());
    BOOST_REQUIRE(WaitUntil([&] { return record->getMempoolSnapshot() != nullptr; }));
    BOOST_CHECK(record->getStatus().state == State::OFF);
    const CMutableTransaction tx = Message("record off");
    BOOST_REQUIRE(Submit(tx));
    BOOST_REQUIRE(WaitUntil([&] { return EntryOf(record->getMempoolSnapshot(), tx.GetHash()) != nullptr; }));
    record->stop();
    BOOST_CHECK(!record->getMempoolSnapshot());
    std::this_thread::sleep_for(MEMPOOL_INTERVAL * 2);
    BOOST_CHECK(!record->getMempoolSnapshot());
}

BOOST_AUTO_TEST_SUITE_END()
