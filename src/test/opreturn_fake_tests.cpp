// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/**
 * The tests of opreturn::test::FakeRecord (test/util/opreturn.h), the record that the tests of the record's readers
 * use in place of the real one. The tests of a reader are only as good as the fake: each case here makes one state
 * of the record with the fake's calls, in the order the record takes its steps, and checks that a reader then sees
 * what interfaces/opreturn.h promises it:
 *
 * - data before visibility: a snapshot shows a height only once the rows of its block are there;
 * - the removal counter: it is raised before rows stop being visible, so a reader can tell that what it read with
 *   an older snapshot no longer holds;
 * - one chain: every visible height holds exactly the rows of the block at that height on the record's chain;
 * - the hand-over on a block: an unconfirmed transaction leaves the list as CONFIRMED only once the record's
 *   snapshot shows its rows, so its outputs are always in one of the two lists, except for the two cases the
 *   interface names (MINED, and a reorganisation);
 * - the bounds of the snapshots, and listeners that may call the record back;
 * - failures stay inside: a failed read costs one call, and no member of the interface throws.
 *
 * Every case also reads as an example: the calls that make a state, line by line, for the tests of a page.
 * Single-threaded unless a case says otherwise; nothing here depends on time.
 */

#include <test/util/opreturn.h>

#include <crypto/common.h>
#include <interfaces/handler.h>
#include <interfaces/opreturn.h>
#include <opreturn/coverage.h>
#include <opreturn/format.h>
#include <opreturn/options.h>
#include <script/script.h>
#include <sync.h>
#include <uint256.h>
#include <util/string.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace opreturn;
using opreturn::test::FakeRecord;

namespace {

constexpr uint64_t MIB{uint64_t{1} << 20};

//! A 32-byte id made from a number, with a last byte that tells ids of different kinds apart and is never 0.
uint256 MakeId(uint32_t n, uint8_t kind)
{
    uint256 id;
    WriteLE32(id.begin(), n);
    *(id.end() - 1) = kind;
    return id;
}

uint256 Txid(uint32_t n) { return MakeId(n, 0x7a); }
uint256 BlockId(uint32_t n) { return MakeId(n, 0xb1); }

std::vector<unsigned char> TextScript(const std::string& text)
{
    return test::OneDataPush(std::vector<unsigned char>(text.begin(), text.end()));
}

//! A script of `size` bytes, each the opcode `op`.
CScript Filled(size_t size, opcodetype op)
{
    const std::vector<unsigned char> bytes(size, uint8_t(op));
    return CScript(bytes.begin(), bytes.end());
}

RecordChange Change(uint8_t kinds, HeightRange added = {0, -1}, HeightRange removed = {0, -1}, uint32_t new_rows = 0)
{
    RecordChange change;
    change.kinds = kinds;
    change.added = added;
    change.removed = removed;
    change.new_rows = new_rows;
    return change;
}

/**
 * The node's chain as the test makes it: for each height that has been given a block, its hash, its time and the
 * txids of its rows, in row order (one transaction per row). The checks compare what a reader sees with it.
 */
struct Chain {
    struct Block {
        uint256 hash;
        uint32_t time{0};
        std::vector<uint256> txids;
    };
    std::map<int32_t, Block> blocks;

    uint256 HashAt(int32_t height) const
    {
        const auto it = blocks.find(height);
        return it != blocks.end() ? it->second.hash : FakeRecord::BlockHash(height);
    }
    uint32_t TimeAt(int32_t height) const
    {
        const auto it = blocks.find(height);
        return it != blocks.end() ? it->second.time : 0;
    }
};

//! The block time the tests give height h, unless they give another.
uint32_t TimeOf(int32_t height) { return 1700000000 + 60 * uint32_t(height); }

/**
 * The record writes the block at `height`: its rows go into the fake (row n is transaction n + 1 of the block, the
 * coinbase being 0) and its hash and time into both the fake and the chain. What a reader sees changes only with
 * the snapshot the caller publishes next.
 */
void WriteBlock(FakeRecord& record, Chain& chain, int32_t height, const std::vector<uint256>& txids,
                const uint256& hash, uint32_t time)
{
    for (uint32_t n = 0; n < txids.size(); ++n) {
        RowView row;
        row.key = {height, n};
        row.txpos = n + 1;
        row.tx.txid = txids[n];
        row.tx.n_rows = 1;
        record.AddView(row, TextScript("block " + ToString(height) + " row " + ToString(n)));
    }
    record.SetBlock(height, hash, time);
    chain.blocks[height] = Chain::Block{hash, time, txids};
}

void WriteBlock(FakeRecord& record, Chain& chain, int32_t height, const std::vector<uint256>& txids)
{
    WriteBlock(record, chain, height, txids, BlockId(uint32_t(height)), TimeOf(height));
}

//! Writes blocks lo to hi, with two rows each.
void WriteBlocks(FakeRecord& record, Chain& chain, int32_t lo, int32_t hi)
{
    for (int32_t h = lo; h <= hi; ++h) WriteBlock(record, chain, h, {Txid(uint32_t(100 * h)), Txid(uint32_t(100 * h + 1))});
}

//! The keys of every row a snapshot shows, in chain order (one readRows call that holds them all).
std::vector<RowKey> ReadAll(FakeRecord& record, const VisibilityRef& snapshot)
{
    RowRequest request;
    request.visibility = snapshot;
    request.max_rows = std::numeric_limits<size_t>::max();
    request.max_bytes = std::numeric_limits<size_t>::max();
    const RowBatch batch = record.readRows(request);
    BOOST_CHECK(batch.end && !batch.failed);
    if (snapshot) BOOST_CHECK_EQUAL(batch.generation, snapshot->generation);
    std::vector<RowKey> keys;
    for (const RowView& row : batch.rows) keys.push_back(row.key);
    return keys;
}

//! A reader's operation: the snapshot it took and the rows it read with it.
struct Operation {
    VisibilityRef snapshot;
    std::vector<RowKey> keys;
};

Operation Read(FakeRecord& record)
{
    Operation op;
    op.snapshot = record.getVisibility();
    op.keys = ReadAll(record, op.snapshot);
    return op;
}

//! The check a reader makes after its last read: what it read is the state its snapshot describes.
bool StillHolds(FakeRecord& record, const Operation& op)
{
    return record.getRemovals() == op.snapshot->removals;
}

/**
 * What every snapshot a record gives holds, and the status agreeing with it:
 * - coverage and gaps are never null; the coverage is canonical, with at most MAX_COVERAGE_RANGES ranges;
 * - the gaps are exactly the uncovered heights from the floor (or 0) up to the tip, in height order, at most
 *   MAX_GAP_RANGES; two neighbours have different reasons or a covered height between them;
 * - the tip hash is null exactly while there is no tip;
 * - getStatus() reports the snapshot's tip, floor, coverage and generation; RUNNING only while no gap is PENDING
 *   and BACKFILLING only while one is; backfill_height the highest pending height; oldest_visible the lowest
 *   visible height; a fail reason only while FAILED; the read errors counted.
 */
void CheckShape(FakeRecord& record, const std::string& step)
{
    BOOST_TEST_MESSAGE("check: " + step);
    const VisibilityRef v = record.getVisibility();
    const RecordStatus status = record.getStatus();
    BOOST_REQUIRE_MESSAGE(v && v->coverage && v->gaps, step);
    BOOST_CHECK_MESSAGE(IsCanonical(*v->coverage) && v->coverage->size() <= MAX_COVERAGE_RANGES, step);
    BOOST_CHECK_MESSAGE(v->gaps->size() <= MAX_GAP_RANGES, step);

    HeightSet coverage;
    BOOST_REQUIRE(HeightSet::FromRanges(*v->coverage, coverage));
    std::vector<HeightRange> uncovered;
    if (v->live_tip >= 0) uncovered = coverage.Missing({std::max(v->floor, 0), v->live_tip});
    HeightSet gap_heights;
    int32_t highest_pending{-1};
    for (size_t i = 0; i < v->gaps->size(); ++i) {
        const GapRange& gap = (*v->gaps)[i];
        BOOST_CHECK_MESSAGE(gap.lo <= gap.hi, step);
        if (i > 0) {
            const GapRange& before = (*v->gaps)[i - 1];
            BOOST_CHECK_MESSAGE(before.hi < gap.lo, step + ": gaps in height order");
            BOOST_CHECK_MESSAGE(before.reason != gap.reason || before.hi + 1 < gap.lo, step + ": neighbours joined");
        }
        gap_heights.Add({gap.lo, gap.hi});
        if (gap.reason == GapReason::PENDING) highest_pending = std::max(highest_pending, gap.hi);
    }
    BOOST_CHECK_MESSAGE(gap_heights.Ranges() == uncovered, step + ": the gaps are the uncovered heights");
    BOOST_CHECK_MESSAGE((v->live_tip < 0) == v->live_tip_hash.IsNull(), step);

    BOOST_CHECK_MESSAGE(status.live_tip == v->live_tip && status.live_tip_hash == v->live_tip_hash, step);
    BOOST_CHECK_MESSAGE(status.floor == v->floor && status.coverage == v->coverage, step);
    BOOST_CHECK_MESSAGE(status.generation == v->generation, step);
    BOOST_CHECK_MESSAGE(status.backfill_height == highest_pending, step + ": backfill_height");
    if (status.state == State::RUNNING) BOOST_CHECK_MESSAGE(highest_pending == -1, step + ": RUNNING with a pending gap");
    if (status.state == State::BACKFILLING) BOOST_CHECK_MESSAGE(highest_pending >= 0, step + ": BACKFILLING without one");
    int32_t oldest{-1};
    for (const HeightRange& range : *v->coverage) {
        const int32_t lowest = std::max({range.lo, v->floor, 0});
        if (lowest > range.hi) continue;
        if (lowest <= v->live_tip) oldest = lowest;
        break;
    }
    BOOST_CHECK_MESSAGE(status.oldest_visible == oldest, step + ": oldest_visible");
    BOOST_CHECK_MESSAGE((status.state == State::FAILED) == (status.reason != FailReason::NONE), step);
    BOOST_CHECK_MESSAGE(status.read_errors == record.ReadErrors(), step);
}

/**
 * What a reader reads with the current snapshot, against the chain: every visible height holds exactly the rows of
 * the chain's block at that height and no row lies elsewhere (data before visibility, one chain); readBlock gives
 * that block's hash and time; the tip hash is the chain's block at the tip; oldest_visible_time is its block's time.
 */
void CheckReads(FakeRecord& record, const Chain& chain, const std::string& step)
{
    const VisibilityRef v = record.getVisibility();
    std::map<int32_t, std::vector<uint256>> read;
    RowRequest request;
    request.visibility = v;
    request.max_rows = std::numeric_limits<size_t>::max();
    request.max_bytes = std::numeric_limits<size_t>::max();
    const RowBatch batch = record.readRows(request);
    BOOST_CHECK_MESSAGE(batch.end && !batch.failed, step);
    for (const RowView& row : batch.rows) {
        BOOST_CHECK_MESSAGE(v->IsVisible(row.key.height), step + ": a row at a height the snapshot does not show");
        read[row.key.height].push_back(row.tx.txid);
    }
    for (const auto& block : chain.blocks) {
        const int32_t height = block.first;
        if (!v->IsVisible(height)) continue;
        BOOST_CHECK_MESSAGE(read[height] == block.second.txids, step + ": rows of height " + ToString(height));
        BlockView view;
        if (block.second.txids.empty()) continue;
        BOOST_CHECK_MESSAGE(record.readBlock(height, view, v) == ReadResult::FOUND, step);
        BOOST_CHECK_MESSAGE(view.hash == block.second.hash && view.time == block.second.time, step);
    }
    for (const auto& height : read) {
        BOOST_CHECK_MESSAGE(chain.blocks.count(height.first), step + ": rows of a block not on the chain");
    }
    if (v->live_tip >= 0) BOOST_CHECK_MESSAGE(v->live_tip_hash == chain.HashAt(v->live_tip), step + ": tip hash");
    const RecordStatus status = record.getStatus();
    if (status.oldest_visible >= 0) {
        BOOST_CHECK_MESSAGE(status.oldest_visible_time == chain.TimeAt(status.oldest_visible), step);
    }
}

/**
 * What every snapshot of the list of unconfirmed outputs holds: no null entry, at most MEMPOOL_MAX_TXS +
 * MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN of them and MEMPOOL_REMOVALS_KEPT removals, a non-zero epoch, entries with an output, a first
 * time seen, the fields of `confirming` that go together and no block time, sequence numbers up to the snapshot's,
 * removals in order above what it forgot with a block hash exactly for CONFIRMED and MINED, and the outputs counted
 * and at most MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS.
 */
void CheckList(FakeRecord& record, const std::string& step)
{
    const MempoolSnapshotRef list = record.getMempoolSnapshot();
    if (!list) return;
    BOOST_REQUIRE_MESSAGE(list->removals, step);
    BOOST_CHECK_MESSAGE(list->epoch != 0, step);
    BOOST_CHECK_MESSAGE(list->entries.size() <= MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN, step);
    BOOST_CHECK_MESSAGE(list->removals->size() <= MEMPOOL_REMOVALS_KEPT, step);
    uint64_t outputs{0};
    std::set<uint256> txids;
    for (const std::shared_ptr<const MempoolEntry>& entry : list->entries) {
        BOOST_REQUIRE_MESSAGE(entry, step);
        BOOST_CHECK_MESSAGE(!entry->outputs.empty() && entry->first_seen != 0 && entry->tx.block_time == 0, step);
        BOOST_CHECK_MESSAGE(entry->sequence > 0 && entry->sequence <= list->sequence, step);
        BOOST_CHECK_MESSAGE(txids.insert(entry->tx.txid).second, step + ": a transaction twice in the list");
        if (entry->confirming) {
            BOOST_CHECK_MESSAGE(entry->confirming_height >= 0 && !entry->confirming_hash.IsNull(), step);
        } else {
            BOOST_CHECK_MESSAGE(entry->confirming_height == -1 && entry->confirming_hash.IsNull(), step);
        }
        outputs += entry->outputs.size();
    }
    BOOST_CHECK_MESSAGE(outputs == list->outputs, step);
    BOOST_CHECK_MESSAGE(list->outputs <= MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS, step);
    uint64_t last{list->forgotten_up_to};
    for (const MempoolRemoval& removal : *list->removals) {
        BOOST_CHECK_MESSAGE(removal.sequence > last && removal.sequence <= list->sequence, step);
        last = removal.sequence;
        const bool in_block = removal.reason == MempoolRemovalReason::CONFIRMED ||
                              removal.reason == MempoolRemovalReason::MINED;
        BOOST_CHECK_MESSAGE(in_block != removal.block_hash.IsNull(), step);
    }
}

//! Every check above, for one step of a case.
void Check(FakeRecord& record, const Chain& chain, const std::string& step)
{
    CheckShape(record, step);
    CheckReads(record, chain, step);
    CheckList(record, step);
}

//! An unconfirmed transaction with `outputs` OP_RETURN outputs.
MempoolEntry Unconfirmed(const uint256& txid, uint32_t outputs = 1)
{
    MempoolEntry entry;
    entry.tx.txid = txid;
    entry.tx.n_rows = outputs;
    for (uint32_t i = 0; i < outputs; ++i) {
        MempoolOutput output;
        output.vout = i;
        output.script_prefix = TextScript("unconfirmed " + ToString(i));
        output.script_size = uint32_t(output.script_prefix.size());
        entry.outputs.push_back(output);
    }
    return entry;
}

//! The same transaction, held by a block of the active chain that the record has not written yet.
MempoolEntry Confirming(MempoolEntry entry, int32_t height, const uint256& hash)
{
    entry.confirming = true;
    entry.confirming_height = height;
    entry.confirming_hash = hash;
    return entry;
}

std::shared_ptr<const MempoolEntry> EntryOf(const MempoolSnapshotRef& list, const uint256& txid)
{
    if (!list) return nullptr;
    for (const std::shared_ptr<const MempoolEntry>& entry : list->entries) {
        if (entry->tx.txid == txid) return entry;
    }
    return nullptr;
}

//! In how many of the two lists the transaction's outputs are now: the list's current snapshot, the record's.
int ListsHolding(FakeRecord& record, const uint256& txid)
{
    TxKey key;
    const bool listed = EntryOf(record.getMempoolSnapshot(), txid) != nullptr;
    const bool recorded = record.findTransaction(txid, key, nullptr) == ReadResult::FOUND;
    return int{listed} + int{recorded};
}

/**
 * How often a reader that keeps the rule for the two lists shows the transaction: it takes the list's snapshot
 * first and the record's second, shows the rows the record's snapshot holds, and shows an entry of the list as
 * unconfirmed only while findTransaction does not find it in that snapshot.
 */
int TimesShown(FakeRecord& record, const uint256& txid)
{
    const MempoolSnapshotRef list = record.getMempoolSnapshot();
    const VisibilityRef v = record.getVisibility();
    TxKey key;
    const bool recorded = record.findTransaction(txid, key, v) == ReadResult::FOUND;
    const bool listed = EntryOf(list, txid) != nullptr;
    return int{recorded} + int{listed && !recorded};
}

//! What the listeners of a fake heard; any thread may call them.
class Heard
{
    mutable Mutex m_mutex;
    std::vector<RecordChange> m_changes GUARDED_BY(m_mutex);
    int m_mempool GUARDED_BY(m_mutex){0};
    std::unique_ptr<interfaces::Handler> m_changed;
    std::unique_ptr<interfaces::Handler> m_mempool_changed;

public:
    explicit Heard(FakeRecord& record)
    {
        m_changed = record.handleChanged([this](const RecordChange& change) {
            LOCK(m_mutex);
            m_changes.push_back(change);
        });
        m_mempool_changed = record.handleMempoolChanged([this] {
            LOCK(m_mutex);
            ++m_mempool;
        });
    }
    std::vector<RecordChange> Changes() const { return WITH_LOCK(m_mutex, return m_changes); }
    int Mempool() const { return WITH_LOCK(m_mutex, return m_mempool); }
};

//! The fake as the record is after a while: blocks 0 to `tip` written and shown (block 0 has no rows).
void RunUpTo(FakeRecord& record, Chain& chain, int32_t tip)
{
    WriteBlock(record, chain, 0, {});
    WriteBlocks(record, chain, 1, tip);
    record.Show({{0, tip}});
}

/**
 * A page that keeps the reader rules of interfaces/opreturn.h, reduced to what they are about: the confirmed rows of
 * its window (key and txid; the window reaches the newest end and holds every row), its gap rows, and the entries it
 * shows as unconfirmed. It stands in for the FEXT tab's page and loader in the cases below, so that each recipe is
 * checked against a reader that holds what it read, not only against the record's current snapshots.
 *
 * - Its listeners and the `done` of its requests only post to a relay, which the page clears when it goes (the
 *   page's own rule for lifetimes); the relay is shared with them, never the page itself.
 * - HandlePosted() takes what was posted, as the GUI thread's event loop does; for each notification, of either
 *   kind, it runs one job of the loader and applies its result.
 * - A job: the list's snapshot first, then the record's (V); the window brought up to V (when V's removal counter
 *   is new, rows at heights V no longer shows dropped and every height it still holds rows of read again; the
 *   heights of a removed range and of every gap row read again; the rows after the newest key read up to V's tip;
 *   the gap rows made again from V); each entry looked up in V; the removal check after the last look-up, the
 *   whole job made again when it fails (three times at most).
 * - A result is applied only when the removal check, made a second time where it is applied, still passes;
 *   otherwise it is dropped and the job asked again. A result older than the one applied last (a lower generation
 *   of V, or in the same epoch a lower sequence of the list) is dropped: the newer one holds what it would bring.
 * - StartJob() runs a job on a loader thread that holds the record for the length of the job, and posts its result.
 * - Made with `shortcut`, it keeps a read position (the tip it has read to, as a page must once a filter hides rows)
 *   and reads its newest end from there; when the removal counter is new it may skip reading its rows again while
 *   readBlock of its highest held height still gives the hash it read them from, and it then reads its newest end
 *   from the position after that height.
 */
class RulePage
{
public:
    //! What one job read: with which snapshot, what the page drops and adds, and the two lists.
    struct Result {
        bool valid{false};                //!< false: the job's removal check failed three times
        VisibilityRef snapshot;           //!< V
        bool drop_not_shown{false};       //!< drop the keys at heights V does not show (V's counter is new)
        std::vector<HeightRange> reread;  //!< heights whose keys are replaced by the rows read there
        std::map<RowKey, uint256> rows;   //!< the rows read: key and txid
        std::vector<GapRange> gaps;       //!< the gap rows, made again from V
        std::set<uint256> unconfirmed;    //!< the entries shown as unconfirmed
        uint64_t list_epoch{0};           //!< of the list's snapshot the job took; 0: the list was off
        uint64_t list_sequence{0};
        int32_t anchor_height{-1};        //!< with the shortcut: the highest height of the rows held, and its hash
        uint256 anchor_hash;
        int32_t read_to{-1};              //!< V's tip: where the page has read to
        int failed{0};                    //!< reads that failed although the removal check passed
    };

    explicit RulePage(std::shared_ptr<FakeRecord> record, bool shortcut = false)
        : m_record(std::move(record)), m_relay(std::make_shared<Relay>()), m_shortcut(shortcut)
    {
        const std::shared_ptr<Relay> relay = m_relay;
        m_on_change = m_record->handleChanged([relay](const RecordChange& change) { relay->Post(change); });
        m_on_list = m_record->handleMempoolChanged([relay] { relay->Post(RecordChange{}); });
        RunAndApply({0, -1});
    }
    ~RulePage()
    {
        // The relay goes dead first: a call that is on its way finds no page. Then the handles are released.
        WITH_LOCK(m_relay->mutex, m_relay->alive = false);
        m_on_change.reset();
        m_on_list.reset();
        m_request.reset();
    }
    RulePage(const RulePage&) = delete;
    RulePage& operator=(const RulePage&) = delete;

    //! Handles every notification posted so far, oldest first, and then every result a loader thread posted.
    void HandlePosted()
    {
        for (;;) {
            std::deque<RecordChange> changes;
            std::deque<Result> results;
            {
                LOCK(m_relay->mutex);
                changes.swap(m_relay->changes);
                results.swap(m_relay->results);
            }
            if (changes.empty() && results.empty()) return;
            for (const RecordChange& change : changes) {
                RunAndApply(change.kinds & RecordChange::ROWS_REMOVED ? change.removed : HeightRange{0, -1});
            }
            for (const Result& result : results) {
                if (!Apply(result)) RunAndApply({0, -1});
            }
        }
    }

    //! Runs one job on a loader thread of its own, which holds the record while the job runs and posts the result.
    std::thread StartJob()
    {
        Input input = MakeInput({0, -1});
        return std::thread([record = m_record, relay = m_relay, input] {
            Result result = Job(*record, input);
            LOCK(relay->mutex);
            if (relay->alive) relay->results.push_back(std::move(result));
        });
    }

    //! Opens an unconfirmed transaction: the answer is posted, and counted by Answers().
    void Open(const uint256& txid)
    {
        const std::shared_ptr<Relay> relay = m_relay;
        m_request = m_record->requestMempoolTransaction(txid, SCRIPT_HEAD_SIZE, 1 << 16, [relay](bool found, TxView) {
            LOCK(relay->mutex);
            if (relay->alive) relay->answers.push_back(found);
        });
    }
    std::vector<bool> Answers() const { return WITH_LOCK(m_relay->mutex, return m_relay->answers); }

    //! How often the page shows the transaction: its confirmed rows, and its entry when shown as unconfirmed.
    int TimesShown(const uint256& txid) const
    {
        int shown = int(m_unconfirmed.count(txid));
        for (const auto& row : m_rows) shown += row.second == txid;
        return shown;
    }
    const std::map<RowKey, uint256>& Rows() const { return m_rows; }
    const std::vector<GapRange>& Gaps() const { return m_gaps; }
    //! How often the page showed "could not be read".
    int Errors() const { return m_errors; }

private:
    //! What the posted calls carry to the page; shared with the listeners, `done` and the loader threads.
    struct Relay {
        Mutex mutex;
        bool alive GUARDED_BY(mutex){true};
        std::deque<RecordChange> changes GUARDED_BY(mutex); //!< a notification of the list has no kinds
        std::deque<Result> results GUARDED_BY(mutex);
        std::vector<bool> answers GUARDED_BY(mutex);

        void Post(const RecordChange& change)
        {
            LOCK(mutex);
            if (alive) changes.push_back(change);
        }
    };
    //! What a job takes from the page when it begins.
    struct Input {
        std::map<RowKey, uint256> rows;
        std::vector<GapRange> gaps;
        uint64_t handled_removals{0};
        HeightRange removed{0, -1};
        bool shortcut{false};
        int32_t anchor_height{-1};
        uint256 anchor_hash;
        int32_t read_to{-1};
    };

    Input MakeInput(HeightRange removed) const
    {
        return Input{m_rows, m_gaps, m_handled_removals, removed, m_shortcut, m_anchor_height, m_anchor_hash, m_read_to};
    }

    //! Reads the visible rows of a range of heights, after `from`, into `rows`; false when a read failed.
    static bool ReadRange(FakeRecord& record, const VisibilityRef& v, RowKey from, HeightRange heights,
                          std::map<RowKey, uint256>& rows)
    {
        RowRequest request;
        request.from = from;
        request.heights = heights;
        request.max_rows = std::numeric_limits<size_t>::max();
        request.max_bytes = std::numeric_limits<size_t>::max();
        request.visibility = v;
        const RowBatch batch = record.readRows(request);
        for (const RowView& row : batch.rows) rows[row.key] = row.tx.txid;
        return !batch.failed;
    }

    static Result Job(FakeRecord& record, const Input& input)
    {
        for (int attempt = 0; attempt < 3; ++attempt) {
            Result result;
            const MempoolSnapshotRef list = record.getMempoolSnapshot();
            const VisibilityRef v = record.getVisibility();
            result.snapshot = v;
            std::map<RowKey, uint256> kept = input.rows;
            result.drop_not_shown = v->removals != input.handled_removals;
            // Where the newest end is read from: after the newest key, or, for a page with a read position, from it.
            RowKey position{input.read_to, std::numeric_limits<uint32_t>::max()};
            if (result.drop_not_shown) {
                for (auto it = kept.begin(); it != kept.end();) it = v->IsVisible(it->first.height) ? std::next(it) : kept.erase(it);
                bool unchanged = false;
                if (input.shortcut && !kept.empty() && kept.rbegin()->first.height == input.anchor_height) {
                    BlockView block;
                    unchanged = record.readBlock(input.anchor_height, block, v) == ReadResult::FOUND && block.hash == input.anchor_hash;
                }
                if (unchanged) {
                    // The shortcut: every block up to the highest held height is unchanged (one chain); a block above
                    // it may be new, so the newest end is read from after that height, not from the old position.
                    position = RowKey{input.anchor_height, std::numeric_limits<uint32_t>::max()};
                } else {
                    // A height that is still shown may have been written again: read every held height again.
                    if (!kept.empty()) result.reread.push_back({kept.begin()->first.height, kept.rbegin()->first.height});
                    position = ROW_KEY_BEFORE_ALL;
                }
            }
            if (input.removed.lo <= input.removed.hi) result.reread.push_back(input.removed);
            for (const GapRange& gap : input.gaps) result.reread.push_back({gap.lo, gap.hi});
            bool read_ok = true;
            for (const HeightRange& heights : result.reread) {
                kept.erase(kept.lower_bound({heights.lo, 0}), kept.upper_bound({heights.hi, std::numeric_limits<uint32_t>::max()}));
                const RowKey from{heights.lo - 1, std::numeric_limits<uint32_t>::max()};
                read_ok &= ReadRange(record, v, from, heights, result.rows);
            }
            kept.insert(result.rows.begin(), result.rows.end());
            RowKey newest = kept.empty() ? ROW_KEY_BEFORE_ALL : kept.rbegin()->first;
            if (input.shortcut && newest < position) newest = position;
            read_ok &= ReadRange(record, v, newest, {0, std::numeric_limits<int32_t>::max()}, result.rows);
            result.gaps = *v->gaps;
            result.read_to = v->live_tip;
            if (input.shortcut) {
                kept.insert(result.rows.begin(), result.rows.end());
                result.anchor_height = kept.empty() ? -1 : kept.rbegin()->first.height;
                BlockView block;
                if (result.anchor_height >= 0 && record.readBlock(result.anchor_height, block, v) == ReadResult::FOUND) {
                    result.anchor_hash = block.hash;
                }
            }
            if (list) {
                result.list_epoch = list->epoch;
                result.list_sequence = list->sequence;
                for (const std::shared_ptr<const MempoolEntry>& entry : list->entries) {
                    TxKey key;
                    // A look-up that fails counts as not found: better a row twice than not at all.
                    if (record.findTransaction(entry->tx.txid, key, v) != ReadResult::FOUND) {
                        result.unconfirmed.insert(entry->tx.txid);
                    }
                }
            }
            // The removal check after the last look-up; when it fails, the whole job is made again.
            if (record.getRemovals() != v->removals) continue;
            result.valid = true;
            result.failed = read_ok ? 0 : 1;
            return result;
        }
        return Result{};
    }

    //! Applies a result, after the removal check made again here. False when the check drops it (the job is then
    //! asked again); true when it was applied, or dropped as older than the result applied last.
    bool Apply(const Result& result)
    {
        if (!result.valid || m_record->getRemovals() != result.snapshot->removals) return false;
        const bool older = result.snapshot->generation < m_applied_generation ||
                           (result.list_epoch != 0 && result.list_epoch == m_applied_list_epoch &&
                            result.list_sequence < m_applied_list_sequence);
        if (older) return true;
        m_applied_generation = result.snapshot->generation;
        m_applied_list_epoch = result.list_epoch;
        m_applied_list_sequence = result.list_sequence;
        if (result.drop_not_shown) {
            for (auto it = m_rows.begin(); it != m_rows.end();) {
                it = result.snapshot->IsVisible(it->first.height) ? std::next(it) : m_rows.erase(it);
            }
        }
        for (const HeightRange& heights : result.reread) {
            m_rows.erase(m_rows.lower_bound({heights.lo, 0}), m_rows.upper_bound({heights.hi, std::numeric_limits<uint32_t>::max()}));
        }
        for (const auto& row : result.rows) m_rows[row.first] = row.second;
        m_gaps = result.gaps;
        m_unconfirmed = result.unconfirmed;
        m_handled_removals = result.snapshot->removals;
        m_anchor_height = result.anchor_height;
        m_anchor_hash = result.anchor_hash;
        m_read_to = result.read_to;
        m_errors += result.failed;
        return true;
    }

    void RunAndApply(HeightRange removed)
    {
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (Apply(Job(*m_record, MakeInput(removed)))) return;
        }
    }

    std::shared_ptr<FakeRecord> m_record;
    std::shared_ptr<Relay> m_relay;
    std::unique_ptr<interfaces::Handler> m_on_change;
    std::unique_ptr<interfaces::Handler> m_on_list;
    std::unique_ptr<interfaces::Handler> m_request;
    std::map<RowKey, uint256> m_rows;
    std::vector<GapRange> m_gaps;
    std::set<uint256> m_unconfirmed;
    uint64_t m_handled_removals{0};
    const bool m_shortcut;
    //! With the shortcut: the highest height of the rows held and its block's hash, and the tip read to.
    int32_t m_anchor_height{-1};
    uint256 m_anchor_hash;
    int32_t m_read_to{-1};
    //! Of the result applied last: the generation of its snapshot, and the epoch and sequence of its list.
    uint64_t m_applied_generation{0};
    uint64_t m_applied_list_epoch{0};
    uint64_t m_applied_list_sequence{0};
    int m_errors{0};
};

} // namespace

BOOST_AUTO_TEST_SUITE(opreturn_fake_tests)

BOOST_AUTO_TEST_CASE(opening_then_running)
{
    // A record being opened shows nothing and every read finds nothing; once it runs, the heights it shows read.
    FakeRecord record;
    Chain chain;
    record.SetState(State::OPENING);
    Check(record, chain, "opening");
    BOOST_CHECK(record.getStatus().state == State::OPENING);
    BOOST_CHECK(record.getVisibility()->coverage->empty() && record.getVisibility()->live_tip == -1);
    BOOST_CHECK(ReadAll(record, nullptr).empty());
    RowView row;
    BOOST_CHECK(record.readRow({1, 0}, row, nullptr) == ReadResult::NOT_FOUND);

    RunUpTo(record, chain, 3);
    record.SetState(State::RUNNING);
    Check(record, chain, "running");
    const RecordStatus status = record.getStatus();
    BOOST_CHECK(status.state == State::RUNNING);
    BOOST_CHECK_EQUAL(status.live_tip, 3);
    BOOST_CHECK_EQUAL(status.oldest_visible, 0);
    BOOST_CHECK_EQUAL(status.rows, 6U);
    BOOST_CHECK(!status.node_known); // set by the test with EditStatus, as init and the node do for the record
}

BOOST_AUTO_TEST_CASE(block_arrives)
{
    // The rows are written first and shown second: until the new snapshot, no reader sees the height, and a reader
    // that read before it keeps a true result (nothing was removed). The listener hears the block with the
    // generation of the snapshot that shows it.
    FakeRecord record;
    Chain chain;
    RunUpTo(record, chain, 3);
    Heard heard(record);
    const Operation before = Read(record);

    const uint256 hash = BlockId(4444);
    WriteBlock(record, chain, 4, {Txid(40), Txid(41)}, hash, 1700001000);
    BlockView block;
    BOOST_CHECK(!record.getVisibility()->IsVisible(4));
    BOOST_CHECK(record.readBlock(4, block, nullptr) == ReadResult::NOT_FOUND);
    BOOST_CHECK(heard.Changes().empty());

    record.Show({{0, 4}}, -1, 4);
    BOOST_CHECK(record.getVisibility()->generation > before.snapshot->generation);
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {4, 4}, {0, -1}, 2));
    Check(record, chain, "block 4 arrived");
    const std::vector<RecordChange> changes = heard.Changes();
    BOOST_REQUIRE_EQUAL(changes.size(), 1U);
    BOOST_CHECK_EQUAL(int{changes[0].kinds}, RecordChange::ROWS_ADDED | RecordChange::STATUS);
    BOOST_CHECK(changes[0].added == HeightRange({4, 4}));
    BOOST_CHECK_EQUAL(changes[0].new_rows, 2U);
    BOOST_CHECK_EQUAL(changes[0].generation, record.getVisibility()->generation);
    BOOST_CHECK(record.getVisibility()->live_tip_hash == hash);
    BOOST_REQUIRE(record.readBlock(4, block, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(block.hash == hash && block.time == 1700001000 && block.height == 4);
    BOOST_CHECK_EQUAL(block.nrows, 2U);
    BOOST_CHECK_EQUAL(block.ntx, 2U);

    BOOST_CHECK(StillHolds(record, before));
    BOOST_CHECK(ReadAll(record, before.snapshot) == before.keys);
}

BOOST_AUTO_TEST_CASE(backfill)
{
    // The record began at the node's tip, 10, and reads the older blocks downwards. While a height is pending the
    // state reads BACKFILLING and backfill_height is the highest pending height; with the node in its initial
    // download the backfill waits and the state stays BACKFILLING; once nothing is pending the state reads RUNNING.
    // The listener hears each step as ROWS_ADDED with no new rows, and no reader's result is made stale.
    FakeRecord record;
    Chain chain;
    WriteBlock(record, chain, 0, {});
    WriteBlocks(record, chain, 8, 10);
    record.Show({{8, 10}}, -1, 10);
    Heard heard(record);
    const Operation before = Read(record);
    Check(record, chain, "backfill begins");
    RecordStatus status = record.getStatus();
    BOOST_CHECK(status.state == State::BACKFILLING);
    BOOST_CHECK_EQUAL(status.backfill_height, 7);
    BOOST_CHECK_EQUAL(record.getVisibility()->GapHeights(GapReason::PENDING), 8U);

    // Waiting for the node's initial download: the node's facts change, the record makes no progress.
    record.EditStatus([](RecordStatus& s) {
        s.node_known = true;
        s.initial_download = true;
        s.node_tip = 10;
        s.header_tip = 5000;
    });
    record.Notify(Change(RecordChange::STATUS));
    Check(record, chain, "waiting for the initial download");
    status = record.getStatus();
    BOOST_CHECK(status.state == State::BACKFILLING && status.initial_download);
    BOOST_CHECK_EQUAL(status.header_tip, 5000);
    BOOST_CHECK_EQUAL(status.backfill_height, 7);

    record.EditStatus([](RecordStatus& s) { s.initial_download = false; });
    WriteBlocks(record, chain, 5, 7);
    record.Show({{5, 10}}, -1, 10);
    record.Notify(Change(RecordChange::ROWS_ADDED, {5, 7}));
    Check(record, chain, "backfill read 5 to 7");
    BOOST_CHECK_EQUAL(record.getStatus().backfill_height, 4);
    BOOST_CHECK(record.getStatus().state == State::BACKFILLING);

    WriteBlocks(record, chain, 1, 4);
    record.Show({{0, 10}}, -1, 10);
    record.Notify(Change(RecordChange::ROWS_ADDED, {0, 4}));
    Check(record, chain, "backfill done");
    status = record.getStatus();
    BOOST_CHECK(status.state == State::RUNNING);
    BOOST_CHECK_EQUAL(status.backfill_height, -1);
    BOOST_CHECK_EQUAL(status.oldest_visible, 0);

    for (const RecordChange& change : heard.Changes()) BOOST_CHECK_EQUAL(change.new_rows, 0U);
    BOOST_CHECK(StillHolds(record, before));
    BOOST_CHECK(ReadAll(record, before.snapshot) == before.keys);
}

BOOST_AUTO_TEST_CASE(gap_of_each_reason)
{
    // Each uncovered height carries the reason the record gave it: pruned, unreadable and skipped heights are not
    // pending, so a record with only those reads RUNNING. A run of one reason is one gap; where the reason changes
    // inside a run, the gap is split. Heights below the floor are in no gap.
    FakeRecord record;
    Chain chain;
    WriteBlock(record, chain, 0, {});
    for (const int32_t h : {4, 6, 9, 10}) WriteBlock(record, chain, h, {Txid(uint32_t(h))});
    record.SetGapReason({2, 3}, GapReason::PRUNED);
    record.SetGapReason({5, 5}, GapReason::UNREADABLE);
    record.SetGapReason({7, 7}, GapReason::SKIPPED);
    record.SetGapReason({8, 8}, GapReason::UNREADABLE);
    record.Show({{0, 0}, {4, 4}, {6, 6}, {9, 10}}, -1, 10);
    Check(record, chain, "gaps of each reason, one pending");
    const std::vector<GapRange> expected{{1, 1, GapReason::PENDING}, {2, 3, GapReason::PRUNED},
                                         {5, 5, GapReason::UNREADABLE}, {7, 7, GapReason::SKIPPED},
                                         {8, 8, GapReason::UNREADABLE}};
    BOOST_CHECK(*record.getVisibility()->gaps == expected);
    BOOST_CHECK(record.getStatus().state == State::BACKFILLING);
    BOOST_CHECK_EQUAL(record.getStatus().backfill_height, 1);

    // Height 1 turns out pruned too: the run 1 to 3 becomes one gap.
    record.SetGapReason({1, 1}, GapReason::PRUNED);
    record.Show({{0, 0}, {4, 4}, {6, 6}, {9, 10}}, -1, 10);
    Check(record, chain, "no pending gap");
    const VisibilityRef v = record.getVisibility();
    BOOST_CHECK(v->gaps->front() == GapRange({1, 3, GapReason::PRUNED}));
    BOOST_CHECK_EQUAL(v->gaps->size(), 4U);
    BOOST_CHECK(record.getStatus().state == State::RUNNING);
    BOOST_CHECK_EQUAL(record.getStatus().backfill_height, -1);
    BOOST_CHECK_EQUAL(v->GapHeights(GapReason::PRUNED), 3U);
    BOOST_CHECK_EQUAL(v->GapHeights(GapReason::UNREADABLE), 2U);
    BOOST_CHECK_EQUAL(v->GapHeights(GapReason::SKIPPED), 1U);
    BOOST_CHECK_EQUAL(v->GapHeights(GapReason::PENDING), 0U);

    // Trimmed history: the floor rises to 5, and the heights below it, still covered until their rows are erased,
    // are in no gap and do not read. The oldest visible height is the first covered one at or above the floor.
    record.RaiseRemovals();
    record.Show({{0, 0}, {4, 4}, {6, 6}, {9, 10}}, 5, 10);
    Check(record, chain, "floor at 5");
    BOOST_CHECK(record.getVisibility()->gaps->front() == GapRange({5, 5, GapReason::UNREADABLE}));
    BOOST_CHECK_EQUAL(record.getStatus().oldest_visible, 6);
    BOOST_CHECK_EQUAL(record.getStatus().floor, 5);
    RowView row;
    BOOST_CHECK(record.readRow({4, 0}, row, nullptr) == ReadResult::NOT_FOUND);
}

BOOST_AUTO_TEST_CASE(size_limit_reached)
{
    // The files pass the limit: the record raises the removal counter, erases the oldest heights, publishes the
    // snapshot with the higher floor and then tells the listeners which heights went. A reader that read before
    // finds its result stale, and indeed its old snapshot no longer reads the rows it had.
    FakeRecord record;
    Chain chain;
    RunUpTo(record, chain, 10);
    Heard heard(record);
    record.EditStatus([](RecordStatus& s) {
        s.cap_bytes = 100 * MIB;
        s.size_bytes = 120 * MIB;
    });
    const Operation before = Read(record);

    record.RaiseRemovals();
    BOOST_CHECK(!StillHolds(record, before)); // raised before any row goes
    record.EraseRows({0, 3});
    record.Show({{4, 10}}, 4, 10);
    record.EditStatus([](RecordStatus& s) { s.size_bytes = 90 * MIB; });
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::STATUS, {0, -1}, {0, 3}));
    for (int32_t h = 0; h <= 3; ++h) chain.blocks.erase(h);
    Check(record, chain, "trimmed to 4");

    const RecordStatus status = record.getStatus();
    BOOST_CHECK_EQUAL(status.floor, 4);
    BOOST_CHECK_EQUAL(status.oldest_visible, 4);
    BOOST_CHECK_EQUAL(status.cap_bytes, 100 * MIB);
    BOOST_CHECK_EQUAL(status.size_bytes, 90 * MIB);
    BOOST_CHECK(status.state == State::RUNNING);
    BOOST_CHECK(record.getVisibility()->gaps->empty());
    BOOST_CHECK(!StillHolds(record, before));
    BOOST_CHECK(ReadAll(record, before.snapshot) != before.keys);
    RowView row;
    BOOST_CHECK(record.readRow({2, 0}, row, nullptr) == ReadResult::NOT_FOUND);
    const std::vector<RecordChange> changes = heard.Changes();
    BOOST_REQUIRE_EQUAL(changes.size(), 1U);
    BOOST_CHECK(changes[0].removed == HeightRange({0, 3}));
}

BOOST_AUTO_TEST_CASE(user_lowers_the_limit)
{
    // setMaxSize answers as the record does: false out of range and before init has loaded the record (shown by
    // node_known), true otherwise with cap_bytes changed at once. It removes nothing by itself: the trim is the
    // test's next step (size_limit_reached). Every call is listed in Requests().
    FakeRecord record;
    Chain chain;
    RunUpTo(record, chain, 5);
    Heard heard(record);
    const uint64_t generation = record.getVisibility()->generation;

    BOOST_CHECK(!record.setMaxSize(200 * MIB)); // init has not loaded the record yet
    record.EditStatus([](RecordStatus& s) { s.node_known = true; });
    BOOST_CHECK(!record.setMaxSize(uint64_t(MIN_MAX_SIZE_MIB) * MIB - 1));
    BOOST_CHECK(!record.setMaxSize(uint64_t(MAX_MAX_SIZE_MIB) * MIB + 1));
    BOOST_CHECK_EQUAL(record.getStatus().cap_bytes, 0U);
    BOOST_CHECK(record.setMaxSize(uint64_t(MAX_MAX_SIZE_MIB) * MIB));
    BOOST_CHECK(record.setMaxSize(0));
    BOOST_CHECK(record.setMaxSize(uint64_t(MIN_MAX_SIZE_MIB) * MIB));
    BOOST_CHECK_EQUAL(record.getStatus().cap_bytes, uint64_t(MIN_MAX_SIZE_MIB) * MIB);

    const std::vector<FakeRecord::Request> requests = record.Requests();
    BOOST_REQUIRE_EQUAL(requests.size(), 6U);
    for (const FakeRecord::Request& request : requests) BOOST_CHECK(request.kind == FakeRecord::Request::Kind::MAX_SIZE);
    BOOST_CHECK_EQUAL(requests[0].bytes, 200 * MIB);
    BOOST_CHECK_EQUAL(requests[4].bytes, 0U);
    BOOST_CHECK_EQUAL(record.getVisibility()->generation, generation);
    BOOST_CHECK(heard.Changes().empty());

    record.SetState(State::STOPPED);
    BOOST_CHECK(!record.setMaxSize(200 * MIB)); // a stopped record's switches do nothing
    BOOST_CHECK_EQUAL(record.getStatus().cap_bytes, uint64_t(MIN_MAX_SIZE_MIB) * MIB);
}

BOOST_AUTO_TEST_CASE(disk_guard_trips_and_clears)
{
    // Paused for disk space, the record writes nothing: its tip stays behind the node's while what it wrote stays
    // readable. When the space is back it runs again, and the blocks it missed are a pending gap it reads.
    FakeRecord record;
    Chain chain;
    RunUpTo(record, chain, 5);
    Heard heard(record);
    record.SetState(State::PAUSED_LOW_DISK);
    record.EditStatus([](RecordStatus& s) {
        s.disk_needed_bytes = 2048 * MIB;
        s.node_known = true;
        s.node_tip = 8;
    });
    record.Notify(Change(RecordChange::STATUS));
    Check(record, chain, "paused");
    RecordStatus status = record.getStatus();
    BOOST_CHECK(status.state == State::PAUSED_LOW_DISK);
    BOOST_CHECK_EQUAL(status.disk_needed_bytes, 2048 * MIB);
    BOOST_CHECK(status.live_tip < status.node_tip);
    RowView row;
    BOOST_CHECK(record.readRow({5, 1}, row, nullptr) == ReadResult::FOUND);

    record.SetState(State::RUNNING);
    record.Show({{0, 5}}, -1, 8);
    record.Notify(Change(RecordChange::STATUS));
    Check(record, chain, "cleared, 6 to 8 pending");
    status = record.getStatus();
    BOOST_CHECK(status.state == State::BACKFILLING);
    BOOST_CHECK_EQUAL(status.backfill_height, 8);

    WriteBlocks(record, chain, 6, 8);
    record.Show({{0, 8}}, -1, 8);
    record.Notify(Change(RecordChange::ROWS_ADDED, {6, 8}));
    Check(record, chain, "caught up");
    BOOST_CHECK(record.getStatus().state == State::RUNNING);
    BOOST_CHECK_EQUAL(heard.Changes().size(), 3U);
}

BOOST_AUTO_TEST_CASE(disk_guard_clears_with_blocks_that_waited)
{
    // The usual way a pause ends: the blocks the node connected while the record was paused waited in its queue
    // (they were not left out), and once the space is back the record writes them as connected blocks, counted in
    // new_rows; no gap is left. (The gap of the case before arises only when the queue was full, or the record was
    // stopped while paused.)
    FakeRecord record;
    Chain chain;
    RunUpTo(record, chain, 5);
    Heard heard(record);
    record.SetState(State::PAUSED_LOW_DISK);
    record.EditStatus([](RecordStatus& s) {
        s.node_known = true;
        s.node_tip = 7;
    });
    record.Notify(Change(RecordChange::STATUS));
    Check(record, chain, "paused, 6 and 7 wait");
    BOOST_CHECK(record.getStatus().live_tip < record.getStatus().node_tip);

    record.SetState(State::RUNNING);
    WriteBlocks(record, chain, 6, 7);
    record.Show({{0, 7}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {6, 7}, {0, -1}, 4));
    Check(record, chain, "written as connected blocks");
    const RecordStatus status = record.getStatus();
    BOOST_CHECK(status.state == State::RUNNING);
    BOOST_CHECK_EQUAL(status.live_tip, 7);
    BOOST_CHECK(record.getVisibility()->gaps->empty());
    BOOST_REQUIRE_EQUAL(heard.Changes().size(), 2U);
    BOOST_CHECK_EQUAL(heard.Changes()[1].new_rows, 4U);
}

BOOST_AUTO_TEST_CASE(failed_reads_and_failed_record)
{
    // A read that fails costs that call alone: it returns FAILED (or a batch with `failed` holding the rows read
    // before it), read_errors counts it and the state stays RUNNING. A failed record keeps what it wrote readable.
    // A fail reason goes with FAILED only.
    FakeRecord record;
    Chain chain;
    RunUpTo(record, chain, 3);
    record.FailRow({2, 0});
    RowView row;
    BOOST_CHECK(record.readRow({2, 0}, row, nullptr) == ReadResult::FAILED);
    BOOST_CHECK_EQUAL(record.getStatus().read_errors, 1U);
    BOOST_CHECK(record.getStatus().state == State::RUNNING);
    RowRequest request;
    const RowBatch batch = record.readRows(request);
    BOOST_CHECK(batch.failed && !batch.end);
    BOOST_REQUIRE_EQUAL(batch.rows.size(), 2U);
    BOOST_CHECK(batch.rows.back().key == RowKey({1, 1}));
    BOOST_CHECK_EQUAL(record.getStatus().read_errors, 2U);
    BOOST_CHECK(record.readRow({2, 1}, row, nullptr) == ReadResult::FOUND);

    record.FailScript({3, 0});
    std::vector<unsigned char> script;
    BOOST_CHECK(record.readScript({3, 0}, 0, 100, script, nullptr) == ReadResult::FAILED);
    BOOST_CHECK(record.readRow({3, 0}, row, nullptr) == ReadResult::FOUND);
    BOOST_CHECK_EQUAL(record.getStatus().read_errors, 3U);
    CheckShape(record, "failed reads");

    record.SetState(State::FAILED, FailReason::READ_FAILED);
    record.Notify(Change(RecordChange::STATUS));
    CheckShape(record, "failed record");
    const RecordStatus status = record.getStatus();
    BOOST_CHECK(status.state == State::FAILED && status.reason == FailReason::READ_FAILED);
    BOOST_CHECK(record.readRow({1, 0}, row, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(record.readScript({1, 0}, 0, 100, script, nullptr) == ReadResult::FOUND);

    BOOST_CHECK_THROW(record.SetState(State::FAILED), std::invalid_argument);
    BOOST_CHECK_THROW(record.SetState(State::RUNNING, FailReason::WRITE_FAILED), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(switched_off_and_on)
{
    // The switch is only asked for: nothing changes inside the call. Then the record closes its files: the removal
    // counter is raised, the snapshot is empty and the state OFF, and the listener hears STATUS without a range of
    // removed rows, so a reader learns it from the counter. A page that keeps the reader rules then holds no row and
    // shows an unconfirmed message that arrives. Switched on again, the files kept their rows, and the blocks the
    // node connected meanwhile are pending.
    const auto shared = std::make_shared<FakeRecord>();
    FakeRecord& record = *shared;
    Chain chain;
    RunUpTo(record, chain, 4);
    record.SetMempool(true);
    RulePage page(shared);
    Heard heard(record);
    const VisibilityRef shown = record.getVisibility();
    const Operation before = Read(record);

    record.setRecordEnabled(false);
    BOOST_REQUIRE_EQUAL(record.Requests().size(), 1U);
    BOOST_CHECK(record.Requests()[0].kind == FakeRecord::Request::Kind::RECORD_ENABLED && !record.Requests()[0].enabled);
    BOOST_CHECK(record.getVisibility() == shown);
    BOOST_CHECK(record.getStatus().state == State::RUNNING);
    BOOST_CHECK(heard.Changes().empty());

    record.RaiseRemovals();
    record.Show({});
    record.SetState(State::OFF);
    record.Notify(Change(RecordChange::STATUS));
    Check(record, chain, "off");
    BOOST_CHECK(record.getStatus().state == State::OFF);
    BOOST_CHECK(record.getVisibility()->live_tip == -1 && record.getVisibility()->live_tip_hash.IsNull());
    BOOST_CHECK(ReadAll(record, nullptr).empty());
    BOOST_CHECK(!StillHolds(record, before));
    BOOST_REQUIRE_EQUAL(heard.Changes().size(), 1U);
    BOOST_CHECK_EQUAL(int{heard.Changes()[0].kinds}, RecordChange::STATUS);
    page.HandlePosted();
    BOOST_CHECK(page.Rows().empty());
    const uint256 arrived = Txid(4242);
    record.PutUnconfirmed(Unconfirmed(arrived));
    record.PublishMempool();
    page.HandlePosted();
    BOOST_CHECK_EQUAL(page.TimesShown(arrived), 1);

    record.setRecordEnabled(true);
    record.SetState(State::OPENING);
    record.Notify(Change(RecordChange::STATUS));
    Check(record, chain, "opening again");
    record.Show({{0, 4}}, -1, 6);
    record.SetState(State::RUNNING);
    record.Notify(Change(RecordChange::STATUS));
    Check(record, chain, "on again");
    BOOST_CHECK(record.getStatus().state == State::BACKFILLING);
    BOOST_CHECK_EQUAL(record.getStatus().backfill_height, 6);
    BOOST_CHECK(ReadAll(record, nullptr) == before.keys);
    page.HandlePosted();
    BOOST_CHECK_EQUAL(page.Rows().size(), before.keys.size());
}

BOOST_AUTO_TEST_CASE(rebuild)
{
    // The rebuild is only asked for. Then the record does it in the steps it takes: it raises the counter and
    // publishes an empty snapshot (no tip), opens a new record, erases every row and starts again at the node's tip,
    // whose block is the same as before: the snapshot has that tip with every height pending, and the backfill reads
    // the blocks again.
    FakeRecord record;
    Chain chain;
    RunUpTo(record, chain, 4);
    const Operation before = Read(record);
    record.requestRebuild();
    BOOST_REQUIRE_EQUAL(record.Requests().size(), 1U);
    BOOST_CHECK(record.Requests()[0].kind == FakeRecord::Request::Kind::REBUILD);
    BOOST_CHECK(ReadAll(record, nullptr) == before.keys);

    record.RaiseRemovals();
    record.Show({});
    record.Notify(Change(RecordChange::STATUS));
    Check(record, chain, "the old record closed");
    BOOST_CHECK(!StillHolds(record, before));
    BOOST_CHECK_EQUAL(record.getVisibility()->live_tip, -1);
    record.SetState(State::OPENING);
    record.Notify(Change(RecordChange::STATUS));
    record.EraseRows({0, 4});
    record.Show({}, -1, 4);
    record.SetState(State::RUNNING);
    record.Notify(Change(RecordChange::STATUS));
    Check(record, chain, "rebuilt, nothing read yet");
    RecordStatus status = record.getStatus();
    BOOST_CHECK(status.state == State::BACKFILLING);
    BOOST_CHECK_EQUAL(status.backfill_height, 4);
    BOOST_CHECK_EQUAL(status.rows, 0U);
    BOOST_CHECK(status.live_tip_hash == BlockId(4)); // the block facts stay: they are the chain's
    BOOST_CHECK(ReadAll(record, nullptr).empty());
    BOOST_CHECK(!StillHolds(record, before));

    WriteBlocks(record, chain, 3, 4);
    record.Show({{3, 4}}, -1, 4);
    record.Notify(Change(RecordChange::ROWS_ADDED, {3, 4}));
    Check(record, chain, "rebuild read 3 and 4");
    WriteBlock(record, chain, 0, {});
    WriteBlocks(record, chain, 1, 2);
    record.Show({{0, 4}}, -1, 4);
    record.Notify(Change(RecordChange::ROWS_ADDED, {0, 2}));
    Check(record, chain, "rebuilt");
    status = record.getStatus();
    BOOST_CHECK(status.state == State::RUNNING);
    BOOST_CHECK(ReadAll(record, nullptr) == before.keys);
}

BOOST_AUTO_TEST_CASE(node_facts_change_without_notification)
{
    // While the record is off or failed, the node's facts change without a notification: a reader finds them only
    // by asking getStatus(). EditStatus cannot change what the fake derives from its snapshot and counts itself.
    for (const State state : {State::OFF, State::FAILED}) {
        FakeRecord record;
        Heard heard(record);
        record.SetState(state, state == State::FAILED ? FailReason::WRITE_FAILED : FailReason::NONE);
        record.EditStatus([](RecordStatus& s) {
            s.node_known = true;
            s.node_tip = 100;
            s.node_tip_hash = BlockId(100);
            s.header_tip = 120;
            s.initial_download = true;
            s.pruned = true;
            s.explicit_options = EXPLICIT_RECORD | EXPLICIT_MEMPOOL;
            s.txs = 7;
            s.blocks = 3;
            // The fields the fake keeps itself:
            s.state = State::RUNNING;
            s.reason = FailReason::NONE;
            s.live_tip = 99;
            s.floor = 5;
            s.coverage = nullptr;
            s.backfill_height = 50;
            s.oldest_visible = 1;
            s.rows = 8;
            s.read_errors = 9;
            s.generation = 42;
        });
        const RecordStatus status = record.getStatus();
        BOOST_CHECK(status.node_known && status.initial_download && status.pruned);
        BOOST_CHECK_EQUAL(status.node_tip, 100);
        BOOST_CHECK(status.node_tip_hash == BlockId(100));
        BOOST_CHECK_EQUAL(status.header_tip, 120);
        BOOST_CHECK_EQUAL(int{status.explicit_options}, EXPLICIT_RECORD | EXPLICIT_MEMPOOL);
        BOOST_CHECK_EQUAL(status.txs, 7U);
        BOOST_CHECK_EQUAL(status.blocks, 3U);
        BOOST_CHECK(status.state == state);
        BOOST_CHECK_EQUAL(status.live_tip, -1);
        BOOST_CHECK(status.coverage && status.coverage->empty());
        BOOST_CHECK_EQUAL(status.rows, 0U);
        BOOST_CHECK_EQUAL(status.read_errors, 0U);
        BOOST_CHECK_EQUAL(status.generation, record.getVisibility()->generation);
        CheckShape(record, "facts changed");
        BOOST_CHECK(heard.Changes().empty());
    }
}

BOOST_AUTO_TEST_CASE(unconfirmed_arrive_and_fee_known)
{
    // The list is switched on empty, in a new epoch. Entries a test puts are seen by readers only with the next
    // snapshot; each change has the next sequence number. A new entry for the same transaction (its fee is known)
    // keeps its place and the earlier of the two first times seen, and the entries that did not change are the same
    // objects.
    FakeRecord record;
    Chain chain;
    Heard heard(record);
    BOOST_CHECK(!record.getMempoolSnapshot());
    record.SetMempool(true);
    BOOST_CHECK_EQUAL(heard.Mempool(), 1);
    const MempoolSnapshotRef empty = record.getMempoolSnapshot();
    BOOST_REQUIRE(empty && empty->removals);
    BOOST_CHECK(empty->entries.empty() && empty->removals->empty());
    BOOST_CHECK(empty->epoch != 0);
    BOOST_CHECK_EQUAL(empty->sequence, 0U);
    CheckList(record, "switched on");

    record.PutUnconfirmed(Unconfirmed(Txid(1)));
    BOOST_CHECK(record.getMempoolSnapshot() == empty);
    BOOST_CHECK_EQUAL(heard.Mempool(), 1);
    record.PutUnconfirmed(Unconfirmed(Txid(2), 2));
    record.PublishMempool();
    BOOST_CHECK_EQUAL(heard.Mempool(), 2);
    const MempoolSnapshotRef first = record.getMempoolSnapshot();
    Check(record, chain, "two arrived");
    BOOST_REQUIRE_EQUAL(first->entries.size(), 2U);
    BOOST_CHECK(first->entries[0]->tx.txid == Txid(1) && first->entries[1]->tx.txid == Txid(2));
    BOOST_CHECK_EQUAL(first->entries[0]->sequence, 1U);
    BOOST_CHECK_EQUAL(first->sequence, 2U);
    BOOST_CHECK_EQUAL(first->outputs, 3U);
    BOOST_CHECK(first->epoch == empty->epoch);

    MempoolEntry fee_known = *first->entries[0];
    fee_known.tx.fee = 1500;
    fee_known.tx.paid_by_kind = PaidByKind::SCRIPT;
    fee_known.first_seen = first->entries[0]->first_seen + 60; // the list keeps the earliest time it learned
    record.PutUnconfirmed(fee_known);
    record.PublishMempool();
    const MempoolSnapshotRef second = record.getMempoolSnapshot();
    Check(record, chain, "fee known");
    BOOST_REQUIRE_EQUAL(second->entries.size(), 2U);
    BOOST_CHECK(second->entries[0]->tx.txid == Txid(1));
    BOOST_CHECK(second->entries[0] != first->entries[0]);
    BOOST_CHECK_EQUAL(second->entries[0]->tx.fee, 1500);
    BOOST_CHECK_EQUAL(second->entries[0]->sequence, 3U);
    BOOST_CHECK_EQUAL(second->entries[0]->first_seen, first->entries[0]->first_seen);
    BOOST_CHECK(second->entries[1] == first->entries[1]);
    BOOST_CHECK_EQUAL(second->sequence, 3U);
    BOOST_CHECK_EQUAL(first->entries[0]->tx.fee, -1); // an earlier snapshot never changes

    // A look-up that finds an earlier time than the list's (the mempool took the transaction before a restart).
    MempoolEntry pooled_earlier = *second->entries[0];
    pooled_earlier.first_seen = first->entries[0]->first_seen - 3600;
    record.PutUnconfirmed(pooled_earlier);
    record.PublishMempool();
    Check(record, chain, "an earlier time");
    BOOST_CHECK_EQUAL(record.getMempoolSnapshot()->entries[0]->first_seen, first->entries[0]->first_seen - 3600);
}

BOOST_AUTO_TEST_CASE(own_message)
{
    // markOwn is remembered, also while the list is off, for the last MEMPOOL_MAX_OWN txids: the entry of a
    // transaction it named has `own`, and no other entry has it, whatever the test put.
    FakeRecord record;
    record.markOwn(Txid(5));
    BOOST_REQUIRE_EQUAL(record.Requests().size(), 1U);
    BOOST_CHECK(record.Requests()[0].kind == FakeRecord::Request::Kind::MARK_OWN);
    BOOST_CHECK(record.Requests()[0].txid == Txid(5));
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(Txid(5)));
    MempoolEntry claimed = Unconfirmed(Txid(6));
    claimed.own = true;
    record.PutUnconfirmed(claimed);
    record.PublishMempool();
    CheckList(record, "own");
    BOOST_CHECK(EntryOf(record.getMempoolSnapshot(), Txid(5))->own);
    BOOST_CHECK(!EntryOf(record.getMempoolSnapshot(), Txid(6))->own);

    for (uint32_t i = 0; i < MEMPOOL_MAX_OWN; ++i) record.markOwn(Txid(1000 + i));
    record.PutUnconfirmed(Unconfirmed(Txid(5)));
    record.PutUnconfirmed(Unconfirmed(Txid(1000)));
    record.PublishMempool();
    BOOST_CHECK(!EntryOf(record.getMempoolSnapshot(), Txid(5))->own); // forgotten, the oldest of 101
    BOOST_CHECK(EntryOf(record.getMempoolSnapshot(), Txid(1000))->own);
}

BOOST_AUTO_TEST_CASE(hand_over_on_a_block)
{
    // An unconfirmed transaction is mined. The list marks its entry `confirming`; the record writes the block and
    // shows it; only then does the list let it go as CONFIRMED. At every step its outputs are in one of the two
    // lists, and a reader that keeps the rule for the two lists shows it exactly once. The same holds when the
    // record shows the block while the list has not yet seen it mined. The fake refuses CONFIRMED too early.
    FakeRecord record;
    Chain chain;
    RunUpTo(record, chain, 4);
    record.SetMempool(true);
    const uint256 tx = Txid(77);
    const auto step = [&](const std::string& name, int lists) {
        Check(record, chain, name);
        BOOST_CHECK_MESSAGE(ListsHolding(record, tx) == lists, name);
        BOOST_CHECK_MESSAGE(TimesShown(record, tx) == 1, name);
    };

    record.PutUnconfirmed(Unconfirmed(tx));
    record.PublishMempool();
    step("unconfirmed", 1);
    const uint256 hash = BlockId(5);
    record.PutUnconfirmed(Confirming(Unconfirmed(tx), 5, hash));
    record.PublishMempool();
    step("confirming", 1);
    BOOST_CHECK_THROW(record.RemoveUnconfirmed(tx, MempoolRemovalReason::CONFIRMED, hash), std::logic_error);
    WriteBlock(record, chain, 5, {tx}, hash, TimeOf(5));
    step("written, not shown", 1);
    record.Show({{0, 5}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}, {0, -1}, 1));
    step("shown in both", 2);
    BOOST_CHECK_THROW(record.RemoveUnconfirmed(tx, MempoolRemovalReason::CONFIRMED, BlockId(555)), std::logic_error);
    record.RemoveUnconfirmed(tx, MempoolRemovalReason::CONFIRMED, hash);
    step("removed, not published", 2);
    record.PublishMempool();
    step("confirmed", 1);
    const MempoolSnapshotRef list = record.getMempoolSnapshot();
    BOOST_REQUIRE_EQUAL(list->removals->size(), 1U);
    BOOST_CHECK(list->removals->back().txid == tx && list->removals->back().block_hash == hash);
    BOOST_CHECK(list->removals->back().reason == MempoolRemovalReason::CONFIRMED);

    // The list one step behind: the record shows block 6 while the list still holds the entry unconfirmed.
    const uint256 late = Txid(78);
    record.PutUnconfirmed(Unconfirmed(late));
    record.PublishMempool();
    WriteBlock(record, chain, 6, {late});
    record.Show({{0, 6}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {6, 6}, {0, -1}, 1));
    Check(record, chain, "list behind");
    BOOST_CHECK_EQUAL(ListsHolding(record, late), 2);
    BOOST_CHECK_EQUAL(TimesShown(record, late), 1);
    record.PutUnconfirmed(Confirming(Unconfirmed(late), 6, BlockId(6)));
    record.PublishMempool();
    BOOST_CHECK_EQUAL(TimesShown(record, late), 1);
    record.RemoveUnconfirmed(late, MempoolRemovalReason::CONFIRMED, BlockId(6));
    record.PublishMempool();
    Check(record, chain, "list caught up");
    BOOST_CHECK_EQUAL(ListsHolding(record, late), 1);
    BOOST_CHECK_EQUAL(TimesShown(record, late), 1);
}

BOOST_AUTO_TEST_CASE(mined_while_the_record_is_behind)
{
    // The record has not written the block MEMPOOL_CONFIRM_WAIT after the list saw it mined: the transaction
    // leaves as MINED and is in neither list until the record writes the block. The fake refuses MINED for a
    // block the record shows.
    FakeRecord record;
    Chain chain;
    RunUpTo(record, chain, 4);
    record.SetMempool(true);
    const uint256 tx = Txid(9);
    const uint256 hash = BlockId(5);
    record.PutUnconfirmed(Confirming(Unconfirmed(tx), 5, hash));
    record.PublishMempool();
    record.RemoveUnconfirmed(tx, MempoolRemovalReason::MINED, hash);
    record.PublishMempool();
    Check(record, chain, "mined");
    BOOST_CHECK_EQUAL(ListsHolding(record, tx), 0);
    BOOST_CHECK_EQUAL(TimesShown(record, tx), 0);
    const MempoolRemoval& removal = record.getMempoolSnapshot()->removals->back();
    BOOST_CHECK(removal.reason == MempoolRemovalReason::MINED && removal.block_hash == hash && removal.txid == tx);

    const uint256 shown = Txid(10);
    record.PutUnconfirmed(Confirming(Unconfirmed(shown), 5, hash));
    WriteBlock(record, chain, 5, {shown}, hash, TimeOf(5));
    record.Show({{0, 5}});
    BOOST_CHECK_THROW(record.RemoveUnconfirmed(shown, MempoolRemovalReason::MINED, hash), std::logic_error);
}

BOOST_AUTO_TEST_CASE(every_removal_reason)
{
    // A transaction leaves the list for each reason: the removal names it with the next sequence number, a block
    // hash for CONFIRMED and MINED only, and FULL is counted in `dropped` as the test sets it.
    FakeRecord record;
    Chain chain;
    RunUpTo(record, chain, 4);
    const uint256 hash = BlockId(5);
    WriteBlock(record, chain, 5, {Txid(0)}, hash, TimeOf(5));
    record.Show({{0, 5}});
    record.SetMempool(true);
    const std::vector<MempoolRemovalReason> reasons{
        MempoolRemovalReason::CONFIRMED, MempoolRemovalReason::MINED,  MempoolRemovalReason::REPLACED,
        MempoolRemovalReason::CONFLICT,  MempoolRemovalReason::EXPIRED, MempoolRemovalReason::SIZE_LIMIT,
        MempoolRemovalReason::REORG,     MempoolRemovalReason::FULL,    MempoolRemovalReason::GONE};
    for (uint32_t i = 0; i < reasons.size(); ++i) record.PutUnconfirmed(Unconfirmed(Txid(i)));
    record.PublishMempool();
    for (uint32_t i = 0; i < reasons.size(); ++i) {
        const bool in_block = reasons[i] == MempoolRemovalReason::CONFIRMED || reasons[i] == MempoolRemovalReason::MINED;
        // Txid(0) is in block 5, which the record shows; MINED is for a block it does not show.
        const uint256 block = reasons[i] == MempoolRemovalReason::MINED ? BlockId(6) : hash;
        BOOST_CHECK_THROW(record.RemoveUnconfirmed(Txid(i), reasons[i], in_block ? uint256() : hash), std::invalid_argument);
        record.RemoveUnconfirmed(Txid(i), reasons[i], in_block ? block : uint256());
    }
    record.SetDropped(1);
    record.PublishMempool();
    Check(record, chain, "every reason");
    const MempoolSnapshotRef list = record.getMempoolSnapshot();
    BOOST_CHECK(list->entries.empty());
    BOOST_CHECK_EQUAL(list->dropped, 1U);
    BOOST_REQUIRE_EQUAL(list->removals->size(), reasons.size());
    for (uint32_t i = 0; i < reasons.size(); ++i) {
        const MempoolRemoval& removal = (*list->removals)[i];
        BOOST_CHECK(removal.txid == Txid(i) && removal.reason == reasons[i]);
        BOOST_CHECK_EQUAL(removal.sequence, reasons.size() + i + 1);
    }
    BOOST_CHECK_THROW(record.RemoveUnconfirmed(Txid(1), MempoolRemovalReason::GONE), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(list_switched_off)
{
    // The switch is only asked for. Switched off, the list is null and its listeners hear it; switched on again it
    // starts empty in a new epoch. A switch to the state the list is in changes nothing, and the list cannot change
    // while it is off.
    FakeRecord record;
    Heard heard(record);
    record.SetMempool(true);
    const uint64_t epoch = record.getMempoolSnapshot()->epoch;
    record.PutUnconfirmed(Unconfirmed(Txid(1)));
    record.PublishMempool();
    const MempoolSnapshotRef held = record.getMempoolSnapshot();

    record.setMempoolEnabled(false);
    BOOST_REQUIRE_EQUAL(record.Requests().size(), 1U);
    BOOST_CHECK(record.Requests()[0].kind == FakeRecord::Request::Kind::MEMPOOL_ENABLED && !record.Requests()[0].enabled);
    BOOST_CHECK(record.getMempoolSnapshot() == held);
    BOOST_CHECK_EQUAL(heard.Mempool(), 2);

    record.SetMempool(false);
    BOOST_CHECK(!record.getMempoolSnapshot());
    BOOST_CHECK_EQUAL(heard.Mempool(), 3);
    record.SetMempool(false);
    BOOST_CHECK_EQUAL(heard.Mempool(), 3);
    BOOST_CHECK_THROW(record.PutUnconfirmed(Unconfirmed(Txid(2))), std::logic_error);
    BOOST_CHECK_THROW(record.PublishMempool(), std::logic_error);

    record.SetMempool(true);
    const MempoolSnapshotRef again = record.getMempoolSnapshot();
    BOOST_REQUIRE(again);
    BOOST_CHECK(again->entries.empty() && again->sequence == 0);
    BOOST_CHECK(again->epoch != epoch && again->epoch != 0);
    BOOST_CHECK_EQUAL(heard.Mempool(), 4);
}

BOOST_AUTO_TEST_CASE(reorganisation_returns_a_message)
{
    // Block 5 leaves the chain and its transaction goes back to the mempool. The record raises its counter, erases
    // the height and shows the chain without it; the list holds the transaction again, as a new entry when it had
    // left as CONFIRMED, or as its old entry with `confirming` false. The two sides come in either order: the
    // transaction can be in both lists for a moment (shown once all the same) or in neither. Then another block 5
    // arrives, with its own hash.
    for (const bool record_first : {true, false}) {
        for (const bool had_left : {true, false}) {
            const std::string name = std::string(record_first ? "record first" : "list first") +
                                     (had_left ? ", confirmed before" : ", still confirming");
            FakeRecord record;
            Chain chain;
            RunUpTo(record, chain, 4);
            record.SetMempool(true);
            const uint256 tx = Txid(55);
            const uint256 hash = BlockId(5);
            record.PutUnconfirmed(Confirming(Unconfirmed(tx), 5, hash));
            record.PutUnconfirmed(Unconfirmed(Txid(54)));
            record.PublishMempool();
            WriteBlock(record, chain, 5, {tx}, hash, TimeOf(5));
            record.Show({{0, 5}});
            if (had_left) {
                record.RemoveUnconfirmed(tx, MempoolRemovalReason::CONFIRMED, hash);
                record.PublishMempool();
            }
            const MempoolSnapshotRef before_list = record.getMempoolSnapshot();
            const Operation before = Read(record);

            const auto record_side = [&] {
                record.RaiseRemovals();
                record.EraseRows({5, 5});
                record.Show({{0, 4}}, -1, 4);
                record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::STATUS, {0, -1}, {5, 5}));
                chain.blocks.erase(5);
            };
            const auto list_side = [&] {
                record.PutUnconfirmed(Unconfirmed(tx));
                record.PublishMempool();
            };
            if (record_first) {
                record_side();
                Check(record, chain, name + ": record side");
                BOOST_CHECK_MESSAGE(ListsHolding(record, tx) == (had_left ? 0 : 1), name);
                list_side();
            } else {
                list_side();
                Check(record, chain, name + ": list side");
                BOOST_CHECK_MESSAGE(ListsHolding(record, tx) == 2, name);
                BOOST_CHECK_MESSAGE(TimesShown(record, tx) == 1, name);
                record_side();
            }
            Check(record, chain, name + ": both sides");
            BOOST_CHECK_MESSAGE(ListsHolding(record, tx) == 1 && TimesShown(record, tx) == 1, name);
            BOOST_CHECK_MESSAGE(!StillHolds(record, before), name);
            const MempoolSnapshotRef list = record.getMempoolSnapshot();
            const std::shared_ptr<const MempoolEntry> entry = EntryOf(list, tx);
            BOOST_REQUIRE(entry);
            BOOST_CHECK(!entry->confirming && entry->sequence > before_list->sequence);
            // A new entry comes last; the old one, no longer confirming, keeps its place.
            BOOST_CHECK_MESSAGE((list->entries.back()->tx.txid == tx) == had_left, name);

            const uint256 other = BlockId(5005);
            WriteBlock(record, chain, 5, {tx}, other, TimeOf(5) + 1);
            record.Show({{0, 5}});
            record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}, {0, -1}, 1));
            Check(record, chain, name + ": the other block 5");
            BlockView block;
            BOOST_REQUIRE(record.readBlock(5, block, nullptr) == ReadResult::FOUND);
            BOOST_CHECK(block.hash == other && record.getVisibility()->live_tip_hash == other);
            BOOST_CHECK_THROW(record.RemoveUnconfirmed(tx, MempoolRemovalReason::CONFIRMED, hash), std::logic_error);
            record.RemoveUnconfirmed(tx, MempoolRemovalReason::CONFIRMED, other);
            record.PublishMempool();
            BOOST_CHECK_MESSAGE(ListsHolding(record, tx) == 1 && TimesShown(record, tx) == 1, name);
        }
    }
}

BOOST_AUTO_TEST_CASE(unconfirmed_transaction_requests)
{
    // A request never answers inside the call. AnswerRequests answers it as the record's thread does: the view
    // cut to the two limits as readTransaction cuts (each row's script to max_row_script; spent scripts kept apart
    // in input order while they fit max_spent_script, and none after the first that does not), with the key
    // {-1, 0}, no block, and no fee when a spent coin is unavailable. Not found for a transaction the mempool does
    // not hold and while the list is off; a withdrawn request is not answered.
    FakeRecord record;
    record.SetMempool(true);
    const uint256 tx = Txid(31);
    TxView view;
    view.key = {7, 3};
    view.txid = tx;
    view.block_hash = BlockId(7);
    view.block_time = 123;
    view.fee = 500;
    const auto spent = [&](size_t size, SpentState state) {
        TxInView in;
        in.spent_state = state;
        if (state == SpentState::KNOWN) in.spent.out.scriptPubKey = Filled(size, OP_TRUE);
        view.vin.push_back(in);
    };
    spent(100, SpentState::KNOWN); // kept apart; fits
    spent(30, SpentState::KNOWN);  // inline: always given
    spent(200, SpentState::KNOWN); // does not fit
    spent(80, SpentState::KNOWN);  // would fit, but comes after one that did not
    spent(0, SpentState::UNAVAILABLE);
    TxOutView row;
    row.is_row = true;
    row.script = Filled(300, OP_RETURN);
    TxOutView pay;
    pay.script = Filled(50, OP_TRUE);
    view.vout = {row, pay};
    record.SetMempoolTransaction(tx, view);

    std::vector<std::pair<bool, TxView>> answers;
    const auto done = [&](bool found, TxView answer) { answers.emplace_back(found, std::move(answer)); };
    std::unique_ptr<interfaces::Handler> asked = record.requestMempoolTransaction(tx, 100, 250, done);
    BOOST_CHECK(answers.empty());
    BOOST_CHECK_EQUAL(record.AnswerRequests(), 1U);
    BOOST_REQUIRE_EQUAL(answers.size(), 1U);
    BOOST_REQUIRE(answers[0].first);
    const TxView& got = answers[0].second;
    BOOST_CHECK(got.key == TxKey({-1, 0}) && got.block_hash.IsNull() && got.block_time == 0);
    BOOST_CHECK_EQUAL(got.fee, -1);
    BOOST_REQUIRE_EQUAL(got.vin.size(), 5U);
    BOOST_CHECK_EQUAL(got.vin[0].spent.out.scriptPubKey.size(), 100U);
    BOOST_CHECK_EQUAL(got.vin[1].spent.out.scriptPubKey.size(), 30U);
    BOOST_CHECK(got.vin[2].spent.out.scriptPubKey.empty() && got.vin[2].spent_script_size == 200);
    BOOST_CHECK(got.vin[3].spent.out.scriptPubKey.empty() && got.vin[3].spent_script_size == 80);
    BOOST_CHECK_EQUAL(got.vout[0].script.size(), 100U);
    BOOST_CHECK_EQUAL(got.vout[0].script_size, 300U);
    BOOST_CHECK_EQUAL(got.vout[1].script.size(), 50U);
    BOOST_CHECK_EQUAL(record.AnswerRequests(), 0U); // answered once

    asked = record.requestMempoolTransaction(Txid(32), 100, 250, done);
    BOOST_CHECK_EQUAL(record.AnswerRequests(), 1U);
    BOOST_CHECK(!answers.back().first);

    asked = record.requestMempoolTransaction(tx, 100, 250, done);
    asked.reset(); // the window closed before the answer
    BOOST_CHECK_EQUAL(record.AnswerRequests(), 0U);
    BOOST_CHECK_EQUAL(answers.size(), 2U);

    asked = record.requestMempoolTransaction(tx, 100, 250, done);
    record.SetMempool(false);
    BOOST_CHECK_EQUAL(record.AnswerRequests(), 1U);
    BOOST_CHECK(!answers.back().first);

    // An exception of `done` is dropped.
    record.SetMempool(true);
    asked = record.requestMempoolTransaction(tx, 100, 250, [](bool, TxView) { throw std::runtime_error("done"); });
    BOOST_CHECK_EQUAL(record.AnswerRequests(), 1U);
}

BOOST_AUTO_TEST_CASE(removals_forgotten)
{
    // A reader that holds an earlier snapshot of the same epoch, not older than what the new one forgot, brings it
    // up to date from the new entries and removals. One that holds an older snapshot cannot: a removal it would need
    // is forgotten, and the snapshot says so (its sequence is below forgotten_up_to); it takes the entries whole.
    FakeRecord record;
    record.SetMempool(true);
    for (uint32_t i = 1; i <= 3; ++i) record.PutUnconfirmed(Unconfirmed(Txid(i)));
    record.PublishMempool();
    const MempoolSnapshotRef s1 = record.getMempoolSnapshot();
    record.RemoveUnconfirmed(Txid(1), MempoolRemovalReason::EXPIRED);
    record.PublishMempool();
    const MempoolSnapshotRef s2 = record.getMempoolSnapshot();
    record.RemoveUnconfirmed(Txid(2), MempoolRemovalReason::EXPIRED);
    record.ForgetRemovals(s2->sequence);
    record.PublishMempool();
    const MempoolSnapshotRef s3 = record.getMempoolSnapshot();
    CheckList(record, "forgotten");
    BOOST_CHECK_EQUAL(s3->forgotten_up_to, s2->sequence);
    BOOST_REQUIRE_EQUAL(s3->removals->size(), 1U);
    BOOST_CHECK(s3->removals->front().txid == Txid(2));

    // Brings the txids of `held` up to date from `now` by the changes after `held`'s sequence.
    const auto update = [](const MempoolSnapshot& held, const MempoolSnapshot& now) {
        std::set<uint256> txids;
        for (const auto& entry : held.entries) txids.insert(entry->tx.txid);
        for (const MempoolRemoval& removal : *now.removals) {
            if (removal.sequence > held.sequence) txids.erase(removal.txid);
        }
        for (const auto& entry : now.entries) txids.insert(entry->tx.txid);
        return txids;
    };
    const std::set<uint256> whole{Txid(3)};
    BOOST_CHECK(s3->epoch == s2->epoch && s2->sequence >= s3->forgotten_up_to);
    BOOST_CHECK(update(*s2, *s3) == whole);
    BOOST_CHECK(s1->sequence < s3->forgotten_up_to);
    BOOST_CHECK(update(*s1, *s3) != whole); // why such a reader must take the entries whole

    BOOST_CHECK_THROW(record.ForgetRemovals(s3->sequence + 1), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(program_quits)
{
    // Releasing the handles ends the listening: Listeners() counts down to 0, and a released listener is never
    // called. A handle released after the fake is gone does nothing.
    std::unique_ptr<interfaces::Handler> outliving;
    {
        FakeRecord record;
        int changed{0};
        int mempool{0};
        std::unique_ptr<interfaces::Handler> on_change = record.handleChanged([&](const RecordChange&) { ++changed; });
        std::unique_ptr<interfaces::Handler> on_list = record.handleMempoolChanged([&] { ++mempool; });
        BOOST_CHECK_EQUAL(record.Listeners(), 2U);
        on_change->disconnect();
        BOOST_CHECK_EQUAL(record.Listeners(), 1U);
        on_list.reset();
        BOOST_CHECK_EQUAL(record.Listeners(), 0U);
        record.Notify(Change(RecordChange::STATUS));
        record.SetMempool(true);
        BOOST_CHECK_EQUAL(changed, 0);
        BOOST_CHECK_EQUAL(mempool, 0);
        outliving = record.handleChanged([](const RecordChange&) {});
    }
    outliving.reset();
}

BOOST_AUTO_TEST_CASE(switches_are_listed_not_made)
{
    // Every switch, markOwn and setStartOptions is listed in Requests() with its argument, in order, and the fake
    // makes none of them: state, snapshot and list stay as they were, and no listener hears anything.
    FakeRecord record;
    Chain chain;
    RunUpTo(record, chain, 2);
    Heard heard(record);
    const VisibilityRef shown = record.getVisibility();
    Options options;
    options.record = true;
    options.max_size_bytes = 300 * MIB;
    options.explicit_options = EXPLICIT_MEMPOOL;
    record.setStartOptions(options);
    record.setRecordEnabled(false);
    record.setMempoolEnabled(true);
    record.requestRebuild();
    record.markOwn(Txid(1));
    BOOST_CHECK(!record.setMaxSize(300 * MIB)); // node_known is false

    const std::vector<FakeRecord::Request> requests = record.Requests();
    using Kind = FakeRecord::Request::Kind;
    BOOST_REQUIRE_EQUAL(requests.size(), 6U);
    BOOST_CHECK(requests[0].kind == Kind::START_OPTIONS && requests[0].options.record);
    BOOST_CHECK_EQUAL(requests[0].options.max_size_bytes, 300 * MIB);
    BOOST_CHECK_EQUAL(int{requests[0].options.explicit_options}, EXPLICIT_MEMPOOL);
    BOOST_CHECK(requests[1].kind == Kind::RECORD_ENABLED && !requests[1].enabled);
    BOOST_CHECK(requests[2].kind == Kind::MEMPOOL_ENABLED && requests[2].enabled);
    BOOST_CHECK(requests[3].kind == Kind::REBUILD);
    BOOST_CHECK(requests[4].kind == Kind::MARK_OWN && requests[4].txid == Txid(1));
    BOOST_CHECK(requests[5].kind == Kind::MAX_SIZE && requests[5].bytes == 300 * MIB);

    BOOST_CHECK(record.getStatus().state == State::RUNNING);
    BOOST_CHECK(record.getVisibility() == shown);
    BOOST_CHECK(!record.getMempoolSnapshot());
    BOOST_CHECK(heard.Changes().empty() && heard.Mempool() == 0);
    BOOST_CHECK(!record.waitForTip(0));
}

BOOST_AUTO_TEST_CASE(reads_of_transactions_blocks_and_times)
{
    // readTransaction, readBlock, findTransaction and findHeightForTime answer for the heights the snapshot shows,
    // with the block facts of SetBlock, as the record's do. findHeightForTime keeps its contract also where block
    // times go back.
    FakeRecord record;
    Chain chain;
    WriteBlock(record, chain, 1, {Txid(1)}, BlockId(1), 1000);
    WriteBlock(record, chain, 2, {Txid(2), Txid(3)}, BlockId(2), 1100);
    WriteBlock(record, chain, 3, {Txid(4)}, BlockId(3), 1050); // a block time that goes back
    record.SetBlock(4, BlockId(4), 1200);                       // no rows
    WriteBlock(record, chain, 5, {Txid(5)}, BlockId(5), 1300);
    record.Show({{1, 5}});
    Check(record, chain, "five blocks");

    BlockView block;
    BOOST_REQUIRE(record.readBlock(2, block, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(block.hash == BlockId(2) && block.time == 1100 && block.nrows == 2 && block.ntx == 2);
    BOOST_CHECK(record.readBlock(4, block, nullptr) == ReadResult::NOT_FOUND);
    BOOST_CHECK(record.readBlock(6, block, nullptr) == ReadResult::NOT_FOUND);

    TxKey key;
    BOOST_REQUIRE(record.findTransaction(Txid(3), key, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(key == TxKey({2, 2}));
    BOOST_CHECK(record.findTransaction(Txid(99), key, nullptr) == ReadResult::NOT_FOUND);

    TxView tx;
    tx.key = {2, 2};
    tx.txid = Txid(3);
    tx.fee = 250;
    TxInView in;
    in.spent_state = SpentState::KNOWN;
    in.spent.out.scriptPubKey = Filled(120, OP_TRUE);
    tx.vin = {in, in};
    TxOutView row;
    row.is_row = true;
    row.script = Filled(5000, OP_RETURN);
    tx.vout = {row};
    record.AddTransaction(tx);
    TxView got;
    BOOST_REQUIRE(record.readTransaction({2, 2}, 4096, 120, got, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(got.key == TxKey({2, 2}) && got.block_hash == BlockId(2) && got.block_time == 1100);
    BOOST_CHECK_EQUAL(got.fee, 250);
    BOOST_CHECK_EQUAL(got.vout[0].script.size(), 4096U);
    BOOST_CHECK_EQUAL(got.vout[0].script_size, 5000U);
    BOOST_CHECK_EQUAL(got.vin[0].spent.out.scriptPubKey.size(), 120U);
    BOOST_CHECK(got.vin[1].spent.out.scriptPubKey.empty() && got.vin[1].spent_script_size == 120);

    // The contract of findHeightForTime, for every time around the blocks' times, with two snapshots.
    const auto check_times = [&](const VisibilityRef& v, const std::vector<int32_t>& with_rows) {
        for (int64_t time = 900; time <= 1400; time += 10) {
            int32_t height{-1};
            const ReadResult result = record.findHeightForTime(time, height, v);
            if (chain.TimeAt(with_rows.back()) < time) {
                BOOST_CHECK(result == ReadResult::NOT_FOUND);
                continue;
            }
            BOOST_REQUIRE(result == ReadResult::FOUND);
            const auto it = std::find(with_rows.begin(), with_rows.end(), height);
            BOOST_REQUIRE(it != with_rows.end());
            BOOST_CHECK(chain.TimeAt(height) >= time);
            if (it != with_rows.begin()) BOOST_CHECK(chain.TimeAt(*std::prev(it)) < time);
        }
    };
    check_times(record.getVisibility(), {1, 2, 3, 5});
    int32_t height{-1};
    BOOST_CHECK(record.findHeightForTime(1060, height, nullptr) == ReadResult::FOUND && height == 2);

    record.RaiseRemovals();
    record.Show({{1, 3}}, -1, 4);
    check_times(record.getVisibility(), {1, 2, 3});
    BOOST_CHECK(record.findHeightForTime(1200, height, nullptr) == ReadResult::NOT_FOUND);
    record.RaiseRemovals();
    record.Show({{1, 1}, {3, 4}});
    BOOST_CHECK(record.readTransaction({2, 2}, 4096, 120, got, nullptr) == ReadResult::NOT_FOUND);
    BOOST_CHECK(record.findTransaction(Txid(3), key, nullptr) == ReadResult::NOT_FOUND);
    record.Show({{1, 4}});
    record.RaiseRemovals();
    record.EraseRows({2, 2});
    BOOST_CHECK(record.readTransaction({2, 2}, 4096, 120, got, nullptr) == ReadResult::NOT_FOUND);

    // A height SetBlock never named has the hash BlockHash(height): never null, and different for each height.
    BOOST_CHECK(!FakeRecord::BlockHash(0).IsNull() && FakeRecord::BlockHash(0) != FakeRecord::BlockHash(1));
    record.RaiseRemovals();
    record.Show({{0, 0}});
    CheckShape(record, "a tip SetBlock never named");
    BOOST_CHECK(record.getVisibility()->live_tip_hash == FakeRecord::BlockHash(0));
}

BOOST_AUTO_TEST_CASE(transactions_found_by_their_rows_as_they_are)
{
    // findTransaction, and the check of a CONFIRMED removal of the list, find a transaction by the rows that name it
    // now: a row written again with another transaction names only that one, an erased row none, and of rows of one
    // transaction at two heights (a block and the one that replaced it) the lowest the snapshot shows is found.
    FakeRecord record;
    Chain chain;
    WriteBlock(record, chain, 1, {Txid(1), Txid(2)});
    WriteBlock(record, chain, 2, {Txid(3)});
    record.Show({{1, 2}});
    TxKey key;
    BOOST_REQUIRE(record.findTransaction(Txid(2), key, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(key == TxKey({1, 2}));

    RowView again;
    again.key = {1, 1};
    again.txpos = 2;
    again.tx.txid = Txid(4);
    again.tx.n_rows = 1;
    record.AddView(again, TextScript("block 1 row 1, written again"));
    BOOST_CHECK(record.findTransaction(Txid(2), key, nullptr) == ReadResult::NOT_FOUND);
    BOOST_REQUIRE(record.findTransaction(Txid(4), key, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(key == TxKey({1, 2}));
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(Txid(2), 1));
    record.PutUnconfirmed(Unconfirmed(Txid(4), 1));
    BOOST_CHECK_THROW(record.RemoveUnconfirmed(Txid(2), MempoolRemovalReason::CONFIRMED, BlockId(1)), std::logic_error);
    record.RemoveUnconfirmed(Txid(4), MempoolRemovalReason::CONFIRMED, BlockId(1));

    WriteBlock(record, chain, 3, {Txid(3)});
    record.Show({{1, 3}});
    BOOST_REQUIRE(record.findTransaction(Txid(3), key, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(key == TxKey({2, 1}));
    record.Show({{1, 1}, {3, 3}});
    BOOST_REQUIRE(record.findTransaction(Txid(3), key, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(key == TxKey({3, 1}));
    record.RaiseRemovals();
    record.EraseRows({2, 2});
    record.Show({{1, 3}});
    BOOST_REQUIRE(record.findTransaction(Txid(3), key, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(key == TxKey({3, 1}));
    record.RaiseRemovals();
    record.EraseRows({3, 3});
    record.Show({{1, 3}});
    BOOST_CHECK(record.findTransaction(Txid(3), key, nullptr) == ReadResult::NOT_FOUND);
}

BOOST_AUTO_TEST_CASE(listeners_may_call_back)
{
    // A listener and a request's `done` are called without a lock of the fake held, so they may call its cheap
    // members (the interface allows a listener to switch the record or ask for a rebuild); what they throw is
    // dropped. Every call is made on a thread of the fake's own, never on the thread that asked for it, as the
    // record's calls come from its own threads. Each call back is made on a helper thread and waited for at most ten
    // seconds, so that a fake that held its lock fails here instead of blocking the run.
    FakeRecord record;
    record.SetMempool(true);
    std::vector<std::thread> helpers;
    std::vector<bool> returned;
    std::vector<std::thread::id> threads;
    const auto listen = [&] {
        threads.push_back(std::this_thread::get_id());
        const auto finished = std::make_shared<std::promise<void>>();
        std::future<void> done = finished->get_future();
        helpers.emplace_back([&record, finished] {
            record.getStatus();
            record.getVisibility();
            record.getRemovals();
            record.getMempoolSnapshot();
            record.setRecordEnabled(true);
            record.requestRebuild();
            record.markOwn(Txid(1));
            record.Requests();
            record.Listeners();
            finished->set_value();
        });
        returned.push_back(done.wait_for(std::chrono::seconds{10}) == std::future_status::ready);
        throw std::runtime_error("a listener's exception");
    };
    std::unique_ptr<interfaces::Handler> on_change = record.handleChanged([&](const RecordChange&) { listen(); });
    std::unique_ptr<interfaces::Handler> on_list = record.handleMempoolChanged(listen);
    std::unique_ptr<interfaces::Handler> asked = record.requestMempoolTransaction(Txid(2), 0, 0, [&](bool, TxView) { listen(); });

    BOOST_CHECK_NO_THROW(record.Notify(Change(RecordChange::STATUS)));
    BOOST_CHECK_NO_THROW(record.PublishMempool());
    BOOST_CHECK_NO_THROW(record.AnswerRequests());
    std::thread::id other_id;
    std::thread other([&] {
        other_id = std::this_thread::get_id();
        record.Notify(Change(RecordChange::STATUS));
    });
    other.join();
    for (std::thread& helper : helpers) helper.join();
    BOOST_REQUIRE_EQUAL(returned.size(), 4U);
    for (const bool r : returned) BOOST_CHECK(r);
    // (A thread that has ended may lend its id to a later one, so each call is compared with the thread that was
    // running when it was made.)
    for (size_t i = 0; i < 3; ++i) BOOST_CHECK(threads[i] != std::this_thread::get_id());
    BOOST_CHECK(threads[3] != other_id && threads[3] != std::this_thread::get_id());
}

BOOST_AUTO_TEST_CASE(bounds_are_never_passed)
{
    // The fake refuses to publish what the record never publishes: a coverage of more than MAX_COVERAGE_RANGES
    // ranges, more than MAX_GAP_RANGES gaps, a list of more than MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN
    // transactions or a snapshot of it with more than MEMPOOL_REMOVALS_KEPT removals. Exactly at each bound it publishes.
    static_assert(MAX_GAP_RANGES == 12003, "the bound of the gap list");
    FakeRecord record;
    std::vector<HeightRange> ranges;
    for (int32_t i = 0; i < int32_t(MAX_COVERAGE_RANGES); ++i) ranges.push_back({2 * i, 2 * i});
    record.Show(ranges);
    CheckShape(record, "most ranges");
    BOOST_CHECK_EQUAL(record.getVisibility()->gaps->size(), MAX_COVERAGE_RANGES - 1);
    ranges.push_back({2 * int32_t(MAX_COVERAGE_RANGES), 2 * int32_t(MAX_COVERAGE_RANGES)});
    BOOST_CHECK_THROW(record.Show(ranges), std::invalid_argument);

    // Gaps of alternating reasons, one height each, up to the bound and one past it.
    for (int32_t h = 0; h <= int32_t(MAX_GAP_RANGES); ++h) {
        record.SetGapReason({h, h}, h % 2 ? GapReason::SKIPPED : GapReason::UNREADABLE);
    }
    record.Show({}, -1, int32_t(MAX_GAP_RANGES) - 1);
    BOOST_CHECK_EQUAL(record.getVisibility()->gaps->size(), MAX_GAP_RANGES);
    BOOST_CHECK_THROW(record.Show({}, -1, int32_t(MAX_GAP_RANGES)), std::invalid_argument);

    record.SetMempool(true);
    const uint32_t most = uint32_t(MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW + MEMPOOL_MAX_OWN);
    std::deque<uint256> listed; // what the list holds, oldest first
    for (uint32_t i = 0; i < most; ++i) {
        record.PutUnconfirmed(Unconfirmed(Txid(i)));
        listed.push_back(Txid(i));
    }
    record.PutUnconfirmed(Unconfirmed(Txid(0))); // a new entry for one it holds
    BOOST_CHECK_THROW(record.PutUnconfirmed(Unconfirmed(Txid(most))), std::logic_error);
    record.PublishMempool();
    CheckList(record, "the most entries");

    // MEMPOOL_REMOVALS_KEPT removals publish; one more does not until the oldest is forgotten.
    uint32_t next = most;
    for (size_t removed = 0; removed < MEMPOOL_REMOVALS_KEPT; ++removed) {
        record.RemoveUnconfirmed(listed.front(), MempoolRemovalReason::GONE);
        listed.pop_front();
        record.PutUnconfirmed(Unconfirmed(Txid(next)));
        listed.push_back(Txid(next++));
    }
    record.PublishMempool();
    CheckList(record, "the most removals");
    record.RemoveUnconfirmed(listed.front(), MempoolRemovalReason::GONE);
    BOOST_CHECK_THROW(record.PublishMempool(), std::logic_error);
    record.ForgetRemovals(record.getMempoolSnapshot()->removals->front().sequence);
    record.PublishMempool();
    CheckList(record, "the oldest removal forgotten");
}

BOOST_AUTO_TEST_CASE(confirmed_through_a_hole)
{
    // The record missed block 5 (a hole below its tip 6) and reads it later, while the list holds the transaction of
    // that block as confirming. The list lets the transaction go once the record shows the block, and its
    // notification is handled before the record's: the page shows the message once at every step, because a job
    // reads the gap rows that the snapshot covers now, whichever notification asked for it.
    const auto record = std::make_shared<FakeRecord>();
    Chain chain;
    WriteBlock(*record, chain, 0, {});
    WriteBlocks(*record, chain, 1, 4);
    WriteBlock(*record, chain, 6, {Txid(600)});
    record->Show({{0, 4}, {6, 6}});
    record->SetMempool(true);
    RulePage page(record);
    const uint256 tx = Txid(77);
    const uint256 hash = BlockId(5);
    record->PutUnconfirmed(Confirming(Unconfirmed(tx), 5, hash));
    record->PublishMempool();
    page.HandlePosted();
    BOOST_CHECK_EQUAL(page.TimesShown(tx), 1);

    WriteBlock(*record, chain, 5, {tx}, hash, TimeOf(5));
    record->Show({{0, 6}});
    record->RemoveUnconfirmed(tx, MempoolRemovalReason::CONFIRMED, hash);
    record->PublishMempool();
    page.HandlePosted();
    Check(*record, chain, "the list's notification first");
    BOOST_CHECK_EQUAL(page.TimesShown(tx), 1);
    record->Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}));
    page.HandlePosted();
    BOOST_CHECK_EQUAL(page.TimesShown(tx), 1);
    BOOST_CHECK(page.Gaps().empty());
}

BOOST_AUTO_TEST_CASE(recorded_before_the_list_heard)
{
    // The record writes and shows the block before the list has heard of it; the list then marks the entry
    // confirming and keeps it for up to MEMPOOL_CONFIRM_WAIT while its rows are visible. It is in both lists, and
    // the look-up of the rule for the two lists shows it once.
    const auto record = std::make_shared<FakeRecord>();
    Chain chain;
    RunUpTo(*record, chain, 4);
    record->SetMempool(true);
    const uint256 tx = Txid(88);
    record->PutUnconfirmed(Unconfirmed(tx));
    record->PublishMempool();
    RulePage page(record);
    WriteBlock(*record, chain, 5, {tx});
    record->Show({{0, 5}});
    record->Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}, {0, -1}, 1));
    page.HandlePosted();
    record->PutUnconfirmed(Confirming(Unconfirmed(tx), 5, BlockId(5)));
    record->PublishMempool();
    page.HandlePosted();
    Check(*record, chain, "confirming while visible");
    BOOST_CHECK_EQUAL(ListsHolding(*record, tx), 2);
    BOOST_CHECK(EntryOf(record->getMempoolSnapshot(), tx)->confirming);
    BOOST_CHECK_EQUAL(page.TimesShown(tx), 1);
}

BOOST_AUTO_TEST_CASE(removal_between_two_reads_of_a_job)
{
    // A reorganisation returns a confirmed transaction to the mempool, and the record takes its block out between
    // the job's row read and its look-up. The removal check after the last look-up fails, the whole job is made
    // again, and the page shows the message once: as unconfirmed, without the row of the block that left.
    const auto record = std::make_shared<FakeRecord>();
    Chain chain;
    RunUpTo(*record, chain, 4);
    const uint256 tx = Txid(77);
    WriteBlock(*record, chain, 5, {tx});
    record->Show({{0, 5}});
    record->SetMempool(true);
    RulePage page(record);
    BOOST_CHECK_EQUAL(page.TimesShown(tx), 1);

    record->PutUnconfirmed(Unconfirmed(tx));
    int reads = 0;
    record->BeforeRead([&](const VisibilityRef&) {
        if (++reads != 2) return; // the job's second read is its first look-up
        record->RaiseRemovals();
        record->EraseRows({5, 5});
        record->Show({{0, 4}});
    });
    record->PublishMempool();
    page.HandlePosted();
    record->BeforeRead(nullptr);
    chain.blocks.erase(5);
    BOOST_CHECK_EQUAL(page.TimesShown(tx), 1);
    BOOST_CHECK(page.Rows().rbegin()->first.height == 4);
    record->Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::STATUS, {0, -1}, {5, 5}));
    page.HandlePosted();
    Check(*record, chain, "after the record's notification");
    BOOST_CHECK_EQUAL(page.TimesShown(tx), 1);
}

BOOST_AUTO_TEST_CASE(result_after_its_removal_was_handled)
{
    // A loader job reads block 5 and its check passes; before its result is applied, block 5 is replaced and the
    // page handles that notification. The removal check made again where the result is applied drops the older
    // result, so the rows of the block that left do not come back.
    const auto record = std::make_shared<FakeRecord>();
    Chain chain;
    RunUpTo(*record, chain, 4);
    RulePage page(record);
    const uint256 left = Txid(50);
    WriteBlock(*record, chain, 5, {left, Txid(51)});
    record->Show({{0, 5}});
    std::thread loader = page.StartJob();
    loader.join(); // its result waits to be applied

    record->RaiseRemovals();
    record->EraseRows({5, 5});
    record->Show({{0, 4}});
    const uint256 kept = Txid(55);
    WriteBlock(*record, chain, 5, {kept}, BlockId(5005), TimeOf(5));
    record->Show({{0, 5}});
    record->Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}, {5, 5}, 1));
    page.HandlePosted();
    Check(*record, chain, "replaced block");
    BOOST_CHECK_EQUAL(page.TimesShown(left), 0);
    BOOST_CHECK_EQUAL(page.TimesShown(Txid(51)), 0);
    BOOST_CHECK_EQUAL(page.TimesShown(kept), 1);
}

BOOST_AUTO_TEST_CASE(reorganisation_heard_as_one_notification)
{
    // The record normally joins the removal of a block and its replacement into one notification: removed and
    // added are the same height. The page drops the old block's rows and reads the new block's.
    const auto record = std::make_shared<FakeRecord>();
    Chain chain;
    RunUpTo(*record, chain, 5);
    RulePage page(record);
    const uint256 old_tx = Txid(500);
    BOOST_CHECK_EQUAL(page.TimesShown(old_tx), 1);
    record->RaiseRemovals();
    record->EraseRows({5, 5});
    record->Show({{0, 4}});
    const uint256 new_tx = Txid(5005);
    WriteBlock(*record, chain, 5, {new_tx}, BlockId(5005), TimeOf(5));
    record->Show({{0, 5}});
    record->Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}, {5, 5}, 1));
    page.HandlePosted();
    Check(*record, chain, "one notification");
    BOOST_CHECK_EQUAL(page.TimesShown(old_tx), 0);
    BOOST_CHECK_EQUAL(page.TimesShown(new_tx), 1);
    BOOST_CHECK(page.Rows().size() == ReadAll(*record, nullptr).size());
}

BOOST_AUTO_TEST_CASE(several_steps_in_one_notification)
{
    // Two blocks connected and a batch of the backfill, joined into one notification: `added` is the hull from the
    // lowest height read to the tip and new_rows counts the connected blocks' rows only. The page ends with exactly
    // the rows the record shows.
    const auto record = std::make_shared<FakeRecord>();
    Chain chain;
    WriteBlock(*record, chain, 0, {});
    WriteBlocks(*record, chain, 4, 6);
    record->Show({{4, 6}}, -1, 6);
    RulePage page(record);
    Heard heard(*record);
    WriteBlocks(*record, chain, 1, 3);
    WriteBlocks(*record, chain, 7, 8);
    record->Show({{0, 8}});
    record->Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {0, 8}, {0, -1}, 4));
    page.HandlePosted();
    Check(*record, chain, "joined steps");
    std::vector<RowKey> held;
    for (const auto& row : page.Rows()) held.push_back(row.first);
    BOOST_CHECK(held == ReadAll(*record, nullptr));
    BOOST_REQUIRE_EQUAL(heard.Changes().size(), 1U);
    BOOST_CHECK_EQUAL(heard.Changes()[0].new_rows, 4U);
    BOOST_CHECK(page.Gaps().empty());
}

BOOST_AUTO_TEST_CASE(removal_that_looks_like_a_failed_read)
{
    // A read fails because the record is taking its height out (the keys disagree for a moment). The removal check
    // fails too, so the page repeats the job and shows no error. A read that fails while nothing is removed is
    // shown as "could not be read".
    const auto record = std::make_shared<FakeRecord>();
    Chain chain;
    RunUpTo(*record, chain, 4);
    RulePage page(record);
    WriteBlock(*record, chain, 5, {Txid(5)});
    record->Show({{0, 5}});
    record->FailRow({5, 0});
    bool first = true;
    record->BeforeRead([&](const VisibilityRef&) {
        if (!first) return;
        first = false;
        record->RaiseRemovals(); // the batch that takes 5 out is under way; FailRow stands for the read that meets it
        record->Show({{0, 4}});
    });
    record->Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}, {0, -1}, 1));
    page.HandlePosted();
    record->BeforeRead(nullptr);
    BOOST_CHECK_EQUAL(page.Errors(), 0);
    BOOST_CHECK_EQUAL(page.TimesShown(Txid(5)), 0);

    WriteBlock(*record, chain, 6, {Txid(6)});
    record->FailRow({6, 0});
    record->Show({{0, 4}, {6, 6}});
    record->Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {6, 6}, {0, -1}, 1));
    page.HandlePosted();
    BOOST_CHECK_EQUAL(page.Errors(), 1);
}

BOOST_AUTO_TEST_CASE(pending_gap_turns_out_pruned)
{
    // The last steps of a backfill on a pruned node only classify: a pending gap becomes PRUNED and the record sends
    // STATUS alone. The page makes its gap rows again on every notification, so it no longer says "not read yet".
    const auto record = std::make_shared<FakeRecord>();
    Chain chain;
    WriteBlocks(*record, chain, 3, 5);
    record->Show({{3, 5}}, -1, 5);
    RulePage page(record);
    const std::vector<GapRange> pending{{0, 2, GapReason::PENDING}};
    BOOST_CHECK(page.Gaps() == pending);
    record->SetGapReason({0, 2}, GapReason::PRUNED);
    record->Show({{3, 5}}, -1, 5);
    record->Notify(Change(RecordChange::STATUS));
    page.HandlePosted();
    Check(*record, chain, "pruned");
    const std::vector<GapRange> pruned{{0, 2, GapReason::PRUNED}};
    BOOST_CHECK(page.Gaps() == pruned);
    BOOST_CHECK(record->getStatus().state == State::RUNNING);
}

BOOST_AUTO_TEST_CASE(reads_fail_once_and_work_again)
{
    // FailNext makes the next calls of one read fail, as a failure the worker's own read does not confirm: each
    // fails once, is counted, and works when tried again. Repair undoes FailRow and FailScript. A failed look-up of
    // the rule for the two lists counts as not found: the message is shown twice for a moment, never lost.
    const auto record = std::make_shared<FakeRecord>();
    Chain chain;
    RunUpTo(*record, chain, 3);
    TxView tx;
    tx.key = {2, 1};
    tx.txid = Txid(200);
    record->AddTransaction(tx);
    using Read = FakeRecord::Read;
    for (const Read read : {Read::ROWS, Read::ROW, Read::SCRIPT, Read::TRANSACTION, Read::BLOCK,
                            Read::FIND_TRANSACTION, Read::HEIGHT_FOR_TIME}) {
        const uint64_t errors = record->ReadErrors();
        record->FailNext(read);
        for (int attempt = 0; attempt < 2; ++attempt) {
            const bool fails = attempt == 0;
            RowView row;
            std::vector<unsigned char> script;
            TxView view;
            BlockView block;
            TxKey key;
            int32_t height;
            switch (read) {
            case Read::ROWS: {
                const RowBatch batch = record->readRows(RowRequest{});
                BOOST_CHECK(batch.failed == fails && (fails ? batch.rows.empty() : batch.rows.size() == 6));
                break;
            }
            case Read::ROW: BOOST_CHECK((record->readRow({1, 0}, row, nullptr) == ReadResult::FAILED) == fails); break;
            case Read::SCRIPT: BOOST_CHECK((record->readScript({1, 0}, 0, 10, script, nullptr) == ReadResult::FAILED) == fails); break;
            case Read::TRANSACTION: BOOST_CHECK((record->readTransaction({2, 1}, 100, 100, view, nullptr) == ReadResult::FAILED) == fails); break;
            case Read::BLOCK: BOOST_CHECK((record->readBlock(2, block, nullptr) == ReadResult::FAILED) == fails); break;
            case Read::FIND_TRANSACTION: BOOST_CHECK((record->findTransaction(Txid(200), key, nullptr) == ReadResult::FAILED) == fails); break;
            case Read::HEIGHT_FOR_TIME: BOOST_CHECK((record->findHeightForTime(0, height, nullptr) == ReadResult::FAILED) == fails); break;
            }
        }
        BOOST_CHECK_EQUAL(record->ReadErrors(), errors + 1);
    }
    BOOST_CHECK(record->getStatus().state == State::RUNNING);

    record->FailRow({1, 0});
    record->FailScript({1, 1});
    RowView row;
    std::vector<unsigned char> script;
    BOOST_CHECK(record->readRow({1, 0}, row, nullptr) == ReadResult::FAILED);
    BOOST_CHECK(record->readScript({1, 1}, 0, 10, script, nullptr) == ReadResult::FAILED);
    record->Repair({1, 0});
    record->Repair({1, 1});
    BOOST_CHECK(record->readRow({1, 0}, row, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(record->readScript({1, 1}, 0, 10, script, nullptr) == ReadResult::FOUND);

    // A look-up that fails: the confirmed message is also shown as unconfirmed until the next job.
    RulePage page(record);
    record->SetMempool(true);
    page.HandlePosted();
    const uint256 tx3 = Txid(300);
    record->PutUnconfirmed(Confirming(Unconfirmed(tx3), 3, BlockId(3)));
    record->FailNext(Read::FIND_TRANSACTION);
    record->PublishMempool();
    page.HandlePosted();
    BOOST_CHECK_EQUAL(page.TimesShown(tx3), 2);
    BOOST_CHECK_EQUAL(page.Errors(), 0);
    record->Notify(Change(RecordChange::STATUS));
    page.HandlePosted();
    BOOST_CHECK_EQUAL(page.TimesShown(tx3), 1);
}

BOOST_AUTO_TEST_CASE(page_goes_while_a_call_is_on_its_way)
{
    // A notification and an answer are on their way when the page goes: the fake has taken the functions it calls,
    // the page is destroyed in BeforeCalls, and the calls are still made, on the fake's own thread, as the record
    // makes a call that had begun. The page's relay drops them; nothing touches the page that is gone.
    const auto record = std::make_shared<FakeRecord>();
    Chain chain;
    RunUpTo(*record, chain, 2);
    record->SetMempool(true);
    auto page = std::make_unique<RulePage>(record);
    int calls = 0;
    const auto counted = record->handleChanged([&](const RecordChange&) { ++calls; });
    record->BeforeCalls([&] { page.reset(); });
    BOOST_CHECK_EQUAL(record->Listeners(), 3U);
    record->Notify(Change(RecordChange::STATUS));
    BOOST_CHECK(!page);
    BOOST_CHECK_EQUAL(calls, 1);
    BOOST_CHECK_EQUAL(record->Listeners(), 1U);

    page = std::make_unique<RulePage>(record);
    page->Open(Txid(1));
    record->BeforeCalls([&] { page.reset(); });
    BOOST_CHECK_EQUAL(record->AnswerRequests(), 1U); // answered although its window closed meanwhile
    BOOST_CHECK(!page);

    // Released before the fake took it, a listener is not called.
    int released_calls = 0;
    record->handleChanged([&](const RecordChange&) { ++released_calls; })->disconnect();
    record->Notify(Change(RecordChange::STATUS));
    BOOST_CHECK_EQUAL(calls, 2);
    BOOST_CHECK_EQUAL(released_calls, 0);

    // Released by an earlier call of the same set, a listener is not called either: its call had not begun.
    std::unique_ptr<interfaces::Handler> second;
    int second_calls = 0;
    const auto first = record->handleChanged([&](const RecordChange&) { second.reset(); });
    second = record->handleChanged([&](const RecordChange&) { ++second_calls; });
    record->Notify(Change(RecordChange::STATUS));
    BOOST_CHECK(!second);
    BOOST_CHECK_EQUAL(second_calls, 0);
    BOOST_CHECK_EQUAL(calls, 3);
}

BOOST_AUTO_TEST_CASE(page_goes_while_the_loader_reads)
{
    // The page goes while its loader thread is inside a read. The loader holds the record for the length of its
    // job, so the read ends normally even when the page and the test have let go of the record, and its result
    // goes to the dead relay. The record goes with the loader's last reference.
    auto record = std::make_shared<FakeRecord>();
    Chain chain;
    RunUpTo(*record, chain, 3);
    auto page = std::make_unique<RulePage>(record);
    std::promise<void> entered;
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    bool first = true;
    record->BeforeRead([&entered, released, &first](const VisibilityRef&) {
        if (!first) return;
        first = false;
        entered.set_value();
        released.wait();
    });
    std::thread loader = page->StartJob();
    entered.get_future().wait();
    page.reset();
    const std::weak_ptr<FakeRecord> weak = record;
    record.reset();
    BOOST_CHECK(!weak.expired()); // the loader still holds it
    release.set_value();
    loader.join();
    BOOST_CHECK(weak.expired());
}

BOOST_AUTO_TEST_CASE(closed_files_read_nothing)
{
    // While the state is OFF or STOPPED reads find nothing, whatever snapshot they are given, and the move to either
    // raises the removal counter first, as the record does before it closes its files: a reader that read with an
    // older snapshot learns that its result no longer holds. FAILED keeps what was written readable.
    FakeRecord record;
    Chain chain;
    RunUpTo(record, chain, 3);
    const Operation before = Read(record);
    record.SetState(State::FAILED, FailReason::WRITE_FAILED);
    BOOST_CHECK(StillHolds(record, before));
    BOOST_CHECK(ReadAll(record, before.snapshot) == before.keys);
    record.SetState(State::OFF);
    BOOST_CHECK(!StillHolds(record, before));
    BOOST_CHECK(ReadAll(record, before.snapshot).empty());
    RowView row;
    std::vector<unsigned char> script;
    BlockView block;
    TxKey key;
    int32_t height;
    BOOST_CHECK(record.readRow({1, 0}, row, before.snapshot) == ReadResult::NOT_FOUND);
    BOOST_CHECK(record.readScript({1, 0}, 0, 10, script, before.snapshot) == ReadResult::NOT_FOUND);
    BOOST_CHECK(record.readBlock(1, block, before.snapshot) == ReadResult::NOT_FOUND);
    BOOST_CHECK(record.findTransaction(Txid(100), key, before.snapshot) == ReadResult::NOT_FOUND);
    BOOST_CHECK(record.findHeightForTime(0, height, before.snapshot) == ReadResult::NOT_FOUND);
    const uint64_t removals = record.getRemovals();
    record.SetState(State::STOPPED);
    BOOST_CHECK_EQUAL(record.getRemovals(), removals); // already closed
    BOOST_CHECK(ReadAll(record, before.snapshot).empty());
    record.SetState(State::RUNNING);
    BOOST_CHECK(ReadAll(record, before.snapshot) == before.keys);

    // A row marked to fail at a height the snapshot does not show is not read, so it does not fail.
    record.FailRow({3, 0});
    record.RaiseRemovals();
    record.Show({{0, 2}});
    const uint64_t errors = record.ReadErrors();
    BOOST_CHECK(record.readRow({3, 0}, row, nullptr) == ReadResult::NOT_FOUND);
    BOOST_CHECK(record.readScript({3, 0}, 0, 10, script, nullptr) == ReadResult::NOT_FOUND);
    BOOST_CHECK_EQUAL(record.ReadErrors(), errors);
}

BOOST_AUTO_TEST_CASE(ignored_switches)
{
    // A switch the record would ignore is listed with `ignored`: before init has loaded the record (node_known
    // false), once it has stopped, the record switch of a failed record, a size limit setMaxSize refuses, and start
    // options once init has loaded the record. markOwn is never ignored. The node is known once the test says so.
    FakeRecord record;
    using Kind = FakeRecord::Request::Kind;
    const auto all = [&record] {
        record.setStartOptions(Options{});
        record.setRecordEnabled(true);
        record.setMempoolEnabled(true);
        record.setMaxSize(0);
        record.requestRebuild();
        record.markOwn(Txid(1));
    };
    const auto ignored = [&record](size_t from) {
        std::map<Kind, bool> by_kind;
        const std::vector<FakeRecord::Request> requests = record.Requests();
        for (size_t i = from; i < requests.size(); ++i) by_kind[requests[i].kind] = requests[i].ignored;
        return by_kind;
    };
    all();
    std::map<Kind, bool> got = ignored(0);
    BOOST_CHECK(!got[Kind::START_OPTIONS] && got[Kind::RECORD_ENABLED] && got[Kind::MEMPOOL_ENABLED]);
    BOOST_CHECK(got[Kind::MAX_SIZE] && got[Kind::REBUILD] && !got[Kind::MARK_OWN]);

    record.EditStatus([](RecordStatus& s) { s.node_known = true; });
    all();
    got = ignored(6);
    BOOST_CHECK(got[Kind::START_OPTIONS] && !got[Kind::RECORD_ENABLED] && !got[Kind::MEMPOOL_ENABLED]);
    BOOST_CHECK(!got[Kind::MAX_SIZE] && !got[Kind::REBUILD] && !got[Kind::MARK_OWN]);
    BOOST_CHECK(!record.setMaxSize(1)); // out of range
    BOOST_CHECK(record.Requests().back().ignored);

    record.SetState(State::FAILED, FailReason::READ_FAILED);
    all();
    got = ignored(13);
    BOOST_CHECK(got[Kind::RECORD_ENABLED] && !got[Kind::MEMPOOL_ENABLED] && !got[Kind::REBUILD]);

    record.SetState(State::STOPPED, FailReason::NONE);
    all();
    got = ignored(19);
    BOOST_CHECK(got[Kind::START_OPTIONS] && got[Kind::RECORD_ENABLED] && got[Kind::MEMPOOL_ENABLED]);
    BOOST_CHECK(got[Kind::MAX_SIZE] && got[Kind::REBUILD] && !got[Kind::MARK_OWN]);
}

BOOST_AUTO_TEST_CASE(pinned_details)
{
    // Details a reader relies on: every snapshot has a higher generation and a batch names the generation of the
    // snapshot it read with; a new operation after a removal reads with a snapshot that carries the new counter; a
    // batch stops at max_bytes of script and holds at least one row; readBlock counts a transaction with two rows
    // once; a txid named to markOwn again counts as the last named; and the list refuses a confirming entry without
    // its block, a script head longer than SCRIPT_HEAD_SIZE, and a confirming entry that leaves as EXPIRED.
    FakeRecord record;
    Chain chain;
    RunUpTo(record, chain, 3);
    const uint64_t generation = record.getVisibility()->generation;
    record.Show({{0, 3}});
    BOOST_CHECK(record.getVisibility()->generation > generation);
    RowRequest request;
    request.visibility = record.getVisibility();
    BOOST_CHECK_EQUAL(record.readRows(request).generation, record.getVisibility()->generation);

    record.RaiseRemovals();
    record.Show({{0, 3}});
    BOOST_CHECK(StillHolds(record, Read(record)));

    // Each row's script is 15 bytes ("block h row n" in one push) and no row has a paying script.
    RowRequest small;
    small.max_bytes = 30;
    const RowBatch two = record.readRows(small);
    BOOST_CHECK_EQUAL(two.rows.size(), 2U);
    BOOST_CHECK(!two.end);
    small.max_bytes = 1;
    BOOST_CHECK_EQUAL(record.readRows(small).rows.size(), 1U);

    RowView row;
    row.key = {4, 0};
    row.txpos = 1;
    row.tx.txid = Txid(400);
    record.AddView(row, TextScript("first"));
    row.key = {4, 1};
    record.AddView(row, TextScript("second"));
    record.Show({{0, 4}});
    BlockView block;
    BOOST_REQUIRE(record.readBlock(4, block, nullptr) == ReadResult::FOUND);
    BOOST_CHECK_EQUAL(block.nrows, 2U);
    BOOST_CHECK_EQUAL(block.ntx, 1U);

    for (uint32_t i = 0; i < MEMPOOL_MAX_OWN; ++i) record.markOwn(Txid(i));
    record.markOwn(Txid(0)); // named again: now the last named
    record.markOwn(Txid(1000));
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(Txid(0)));
    record.PutUnconfirmed(Unconfirmed(Txid(1)));
    record.PublishMempool();
    BOOST_CHECK(EntryOf(record.getMempoolSnapshot(), Txid(0))->own);
    BOOST_CHECK(!EntryOf(record.getMempoolSnapshot(), Txid(1))->own);

    MempoolEntry blockless = Unconfirmed(Txid(2));
    blockless.confirming = true;
    BOOST_CHECK_THROW(record.PutUnconfirmed(blockless), std::invalid_argument);
    MempoolEntry long_head = Unconfirmed(Txid(3));
    long_head.outputs[0].script_prefix.assign(SCRIPT_HEAD_SIZE + 1, OP_RETURN);
    BOOST_CHECK_THROW(record.PutUnconfirmed(long_head), std::invalid_argument);
    record.PutUnconfirmed(Confirming(Unconfirmed(Txid(4)), 9, BlockId(9)));
    BOOST_CHECK_THROW(record.RemoveUnconfirmed(Txid(4), MempoolRemovalReason::EXPIRED), std::invalid_argument);
    record.RemoveUnconfirmed(Txid(4), MempoolRemovalReason::FULL);
}

BOOST_AUTO_TEST_CASE(block_replaced_while_the_list_hands_over)
{
    // Block 5 is replaced at the same height: its transaction A returns to the list, and the new block's
    // transaction B, which the list held, is let go as CONFIRMED. The list's notification is handled before the
    // record's, so the job knows only that the removal counter is new: it reads again every height it holds rows of,
    // and shows each transaction once, before the record's notification and after it.
    const auto record = std::make_shared<FakeRecord>();
    Chain chain;
    RunUpTo(*record, chain, 4);
    const uint256 a = Txid(55);
    const uint256 b = Txid(56);
    WriteBlock(*record, chain, 5, {a});
    record->Show({{0, 5}});
    record->SetMempool(true);
    record->PutUnconfirmed(Unconfirmed(b));
    record->PublishMempool();
    RulePage page(record);
    BOOST_CHECK_EQUAL(page.TimesShown(a), 1);
    BOOST_CHECK_EQUAL(page.TimesShown(b), 1);

    record->RaiseRemovals();
    record->EraseRows({5, 5});
    record->Show({{0, 4}});
    const uint256 other = BlockId(5005);
    WriteBlock(*record, chain, 5, {b}, other, TimeOf(5));
    record->Show({{0, 5}});
    record->PutUnconfirmed(Unconfirmed(a));
    record->RemoveUnconfirmed(b, MempoolRemovalReason::CONFIRMED, other);
    record->PublishMempool();
    page.HandlePosted();
    Check(*record, chain, "the list's notification first");
    BOOST_CHECK_EQUAL(page.TimesShown(a), 1);
    BOOST_CHECK_EQUAL(page.TimesShown(b), 1);
    record->Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}, {5, 5}, 1));
    page.HandlePosted();
    BOOST_CHECK_EQUAL(page.TimesShown(a), 1);
    BOOST_CHECK_EQUAL(page.TimesShown(b), 1);
}

BOOST_AUTO_TEST_CASE(older_result_after_a_newer_one)
{
    // A loader job ends and its result waits; meanwhile a message arrives in the list and the record covers its hole
    // at 5, and the page handles both notifications. The waiting result was made with older snapshots: applied, it
    // would put back the gap row and drop the message. It is dropped, because results are applied in the order
    // their jobs took their snapshots.
    const auto record = std::make_shared<FakeRecord>();
    Chain chain;
    WriteBlock(*record, chain, 0, {});
    WriteBlocks(*record, chain, 1, 4);
    WriteBlock(*record, chain, 6, {Txid(600)});
    record->Show({{0, 4}, {6, 6}});
    record->SetMempool(true);
    RulePage page(record);
    page.HandlePosted();
    std::thread loader = page.StartJob();
    loader.join(); // its result waits to be applied

    const uint256 message = Txid(4242);
    record->PutUnconfirmed(Unconfirmed(message));
    record->PublishMempool();
    WriteBlock(*record, chain, 5, {Txid(500)});
    record->Show({{0, 6}});
    record->Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}));
    page.HandlePosted();
    Check(*record, chain, "the waiting result handled last");
    BOOST_CHECK_EQUAL(page.TimesShown(message), 1);
    BOOST_CHECK(page.Gaps().empty());
    BOOST_CHECK_EQUAL(page.TimesShown(Txid(500)), 1);
}

BOOST_AUTO_TEST_CASE(index_fails_while_it_removes_rows)
{
    // The record raises the removal counter for a batch that would erase rows, and fails before the batch reaches
    // the files. The snapshot it publishes when it fails carries the counter's value, so a reader's check passes
    // again: it holds the rows the record wrote (they stay readable) and shows an unconfirmed message that arrives.
    const auto record = std::make_shared<FakeRecord>();
    Chain chain;
    RunUpTo(*record, chain, 4);
    record->SetMempool(true);
    RulePage page(record);
    const size_t held = page.Rows().size();
    BOOST_REQUIRE(held > 0);

    record->RaiseRemovals();
    record->SetState(State::FAILED, FailReason::WRITE_FAILED);
    record->Notify(Change(RecordChange::STATUS));
    Check(*record, chain, "failed during a removal");
    BOOST_CHECK_EQUAL(record->getVisibility()->removals, record->getRemovals());
    page.HandlePosted();
    BOOST_CHECK_EQUAL(page.Rows().size(), held);
    BOOST_CHECK(StillHolds(*record, Read(*record)));
    const uint256 arrived = Txid(4243);
    record->PutUnconfirmed(Unconfirmed(arrived));
    record->PublishMempool();
    page.HandlePosted();
    BOOST_CHECK_EQUAL(page.TimesShown(arrived), 1);
}

BOOST_AUTO_TEST_CASE(shortcut_reads_from_after_its_newest_row)
{
    // A page that uses the shortcut of the rule for keeping up to date holds rows up to 3 and has read to the tip 6
    // (4 to 6 have no rows). A reorganisation replaces 4 to 6, and the new block 5 holds a message. The list's
    // notification is handled first: block 3 is unchanged, so the page skips reading its rows again, and reads its
    // newest end from after height 3, not from its old position at 6: the message is shown once.
    const auto record = std::make_shared<FakeRecord>();
    Chain chain;
    RunUpTo(*record, chain, 3);
    for (int32_t h = 4; h <= 6; ++h) WriteBlock(*record, chain, h, {});
    record->Show({{0, 6}});
    record->SetMempool(true);
    RulePage page(record, /*shortcut=*/true);
    page.HandlePosted();

    record->RaiseRemovals();
    record->EraseRows({4, 6});
    record->Show({{0, 3}});
    const uint256 message = Txid(5005);
    WriteBlock(*record, chain, 4, {}, BlockId(4004), TimeOf(4));
    WriteBlock(*record, chain, 5, {message}, BlockId(5005), TimeOf(5));
    WriteBlock(*record, chain, 6, {}, BlockId(6006), TimeOf(6));
    record->Show({{0, 6}});
    record->PutUnconfirmed(Unconfirmed(Txid(9)));
    record->PublishMempool();
    page.HandlePosted();
    Check(*record, chain, "the list's notification first");
    BOOST_CHECK_EQUAL(page.TimesShown(message), 1);
    record->Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED | RecordChange::STATUS, {4, 6}, {4, 6}, 1));
    page.HandlePosted();
    BOOST_CHECK_EQUAL(page.TimesShown(message), 1);
    std::vector<RowKey> held;
    for (const auto& row : page.Rows()) held.push_back(row.first);
    BOOST_CHECK(held == ReadAll(*record, nullptr));
}

BOOST_AUTO_TEST_CASE(list_at_its_bound_of_outputs)
{
    // The list at the bound of its outputs that the interface states, MEMPOOL_MAX_OUTPUTS +
    // MEMPOOL_MAX_NEW_OUTPUTS: MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW transactions (the most it holds but for markOwn's),
    // four outputs each. Then one output more than the index ever publishes, which the fake does not refuse, so that a test can
    // check how a reader handles a snapshot past the bound.
    static_assert((MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW) * 4 == MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS,
                  "four outputs a transaction reach the bound exactly");
    FakeRecord record;
    record.SetMempool(true);
    const uint32_t most = uint32_t(MEMPOOL_MAX_TXS + MEMPOOL_MAX_NEW);
    for (uint32_t i = 0; i < most; ++i) record.PutUnconfirmed(Unconfirmed(Txid(i), 4));
    record.PublishMempool();
    CheckList(record, "at the bound");
    BOOST_CHECK_EQUAL(record.getMempoolSnapshot()->outputs, MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS);
    BOOST_CHECK_EQUAL(record.getMempoolSnapshot()->entries.size(), most);

    record.PutUnconfirmed(Unconfirmed(Txid(0), 5));
    record.PublishMempool();
    BOOST_CHECK_EQUAL(record.getMempoolSnapshot()->outputs, MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS + 1);
}

BOOST_AUTO_TEST_SUITE_END()
