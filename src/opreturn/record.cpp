// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <opreturn/record.h>

#include <chain.h>
#include <chainparams.h>
#include <clientversion.h>
#include <consensus/merkle.h>
#include <consensus/validation.h>
#include <dbwrapper.h>
#include <interfaces/handler.h>
#include <memusage.h>
#include <node/ui_interface.h>
#include <opreturn/log.h>
#include <opreturn/names.h>
#include <opreturn/script.h>
#include <policy/policy.h>
#include <primitives/block.h>
#include <streams.h>
#include <undo.h>
#include <util/system.h>
#include <util/threadnames.h>
#include <util/time.h>
#include <validation.h>
#include <validationinterface.h>

#include <boost/signals2/signal.hpp>

#include <algorithm>
#include <ios>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <utility>

namespace opreturn {
namespace {

using Clock = std::chrono::steady_clock;

//! While the record takes the node's initial block download to go on, the worker asks the node again this often.
constexpr std::chrono::seconds DOWNLOAD_LOOK_INTERVAL{1};

//! The bytes of a key or a value as the database holds them (a value without its obfuscation).
struct RawBytes {
    std::vector<unsigned char> bytes;

    template <typename Stream>
    void Serialize(Stream& s) const
    {
        if (!bytes.empty()) s.write((const char*)bytes.data(), bytes.size());
    }
    template <typename Stream>
    void Unserialize(Stream& s)
    {
        bytes.resize(s.size());
        if (!bytes.empty()) s.read((char*)bytes.data(), bytes.size());
    }
};

template <typename K>
std::vector<unsigned char> KeyBytes(const K& key)
{
    CDataStream stream(SER_DISK, CLIENT_VERSION);
    stream << key;
    return {stream.begin(), stream.end()};
}

//! Decodes stored bytes as the whole of a value of type T; throws std::ios_base::failure.
template <typename T>
void Decode(const std::vector<unsigned char>& bytes, T& value)
{
    CDataStream stream(bytes, SER_DISK, CLIENT_VERSION);
    stream >> Whole<T>(value);
}

//! Thrown when a read of the record's database fails, or finds the record's keys disagreeing with each other.
struct ReadError {
};

//! The most failed reads the worker is asked to confirm at a time.
constexpr size_t MAX_CONFIRMS{64};

const CBlockIndex* CommonAncestor(const CBlockIndex* a, const CBlockIndex* b)
{
    if (!a || !b) return nullptr;
    if (a->nHeight > b->nHeight) {
        a = a->GetAncestor(b->nHeight);
    } else if (b->nHeight > a->nHeight) {
        b = b->GetAncestor(a->nHeight);
    }
    while (a != b && a && b) {
        a = a->pprev;
        b = b->pprev;
    }
    return a == b ? a : nullptr;
}

//! The locator of a block: its hash and those of ancestors at growing distances, down to the genesis block.
CBlockLocator LocatorOf(const CBlockIndex* index)
{
    std::vector<uint256> have;
    int step = 1;
    while (index) {
        have.push_back(index->GetBlockHash());
        if (index->nHeight == 0) break;
        index = index->GetAncestor(std::max(index->nHeight - step, 0));
        if (have.size() > 10) step *= 2;
    }
    return CBlockLocator(have);
}

void Extend(HeightRange& range, int32_t lo, int32_t hi)
{
    if (lo > hi) return;
    if (range.lo > range.hi) {
        range = {lo, hi};
    } else {
        range.lo = std::min(range.lo, lo);
        range.hi = std::max(range.hi, hi);
    }
}

std::shared_ptr<const Visibility> EmptyVisibility(uint64_t generation, uint64_t removals)
{
    auto visibility = std::make_shared<Visibility>();
    visibility->coverage = std::make_shared<const std::vector<HeightRange>>();
    visibility->gaps = std::make_shared<const std::vector<GapRange>>();
    visibility->generation = generation;
    visibility->removals = removals;
    return visibility;
}

RowView ToView(const RowKey& key, Row& row, size_t max_script, const TxBrief& brief)
{
    RowView view;
    view.key = key;
    view.txpos = row.txpos;
    view.vout = row.vout;
    view.flags = row.flags;
    view.value = row.value;
    view.script_size = row.script_size;
    view.data_size = row.data_size;
    if (row.head.size() > max_script) row.head.resize(max_script);
    view.script_prefix = std::move(row.head);
    view.tx = brief;
    return view;
}

//! The range of `set` that holds `height`; null when none does.
const HeightRange* RangeHolding(const HeightSet& set, int32_t height)
{
    const std::vector<HeightRange>& ranges = set.Ranges();
    const auto it = std::lower_bound(ranges.begin(), ranges.end(), height,
                                     [](const HeightRange& range, int32_t h) { return range.hi < h; });
    return it != ranges.end() && it->lo <= height ? &*it : nullptr;
}

//! The lowest height of `set` above `height`.
Optional<int32_t> LowestAbove(const HeightSet& set, int32_t height)
{
    const std::vector<HeightRange>& ranges = set.Ranges();
    const auto it = std::upper_bound(ranges.begin(), ranges.end(), height,
                                     [](int32_t h, const HeightRange& range) { return h < range.lo; });
    if (it != ranges.end()) return it->lo;
    return nullopt;
}

/**
 * The gaps of `window`: its heights that `coverage` does not hold, each with its reason, which is UNREADABLE for a
 * height in `unreadable`, else SKIPPED for one in `skipped`, else PRUNED for one in `pruned`, else PENDING; runs
 * of one reason are joined. Cost: two binary searches of each set for every range it returns.
 */
std::vector<GapRange> MakeGaps(const HeightSet& coverage, const HeightSet& unreadable, const HeightSet& skipped,
                               const HeightSet& pruned, HeightRange window)
{
    const HeightSet* const sets[]{&unreadable, &skipped, &pruned};
    const GapReason reasons[]{GapReason::UNREADABLE, GapReason::SKIPPED, GapReason::PRUNED};
    std::vector<GapRange> gaps;
    for (const HeightRange& run : coverage.Missing(window)) {
        int64_t at = run.lo;
        while (at <= run.hi) {
            const int32_t height = int32_t(at);
            int32_t end = run.hi;
            GapReason reason = GapReason::PENDING;
            for (size_t i = 0; i < 3; ++i) {
                if (const HeightRange* held = RangeHolding(*sets[i], height)) {
                    reason = reasons[i];
                    end = std::min(end, held->hi);
                    break;
                }
                // A height of a set that comes first in the order above ends the stretch of a later reason.
                if (const Optional<int32_t> next = LowestAbove(*sets[i], height)) end = std::min(end, *next - 1);
            }
            if (!gaps.empty() && gaps.back().reason == reason && int64_t{gaps.back().hi} + 1 == at) {
                gaps.back().hi = end;
            } else {
                gaps.push_back({height, end, reason});
            }
            at = int64_t{end} + 1;
        }
    }
    return gaps;
}

//! The size of the files in a directory (not in its subdirectories); 0 for what cannot be read. One look at each
//! file: about 50,000 for a record of 100 GiB, whose table files hold about 2 MiB each.
uint64_t DirectorySize(const fs::path& path)
{
    uint64_t size = 0;
    boost::system::error_code error;
    for (fs::directory_iterator it(path, error), end; !error && it != end; it.increment(error)) {
        boost::system::error_code file_error;
        if (!fs::is_regular_file(it->path(), file_error)) continue;
        const uintmax_t file_size = fs::file_size(it->path(), file_error);
        // A file that the database deletes while it is looked at counts nothing.
        if (!file_error) size += file_size;
    }
    return size;
}

} // namespace

bool ReadTxRows(const CTransaction& tx, uint32_t pos, int commitment, uint32_t first_row, TxRows& out, bool whole)
{
    std::vector<uint32_t> outputs;
    for (size_t i = 0; i < tx.vout.size(); ++i) {
        if (int(i) != commitment && IsOpReturn(tx.vout[i].scriptPubKey)) outputs.push_back(uint32_t(i));
    }
    if (outputs.empty()) return false;

    TxRecord record;
    record.txid = tx.GetHash();
    record.version = tx.nVersion;
    record.locktime = tx.nLockTime;
    record.size = uint32_t(tx.GetTotalSize());
    record.weight = uint32_t(GetTransactionWeight(tx));
    record.vsize = uint32_t(GetVirtualTransactionSize(tx));
    const bool coinbase = tx.IsCoinBase();
    if (coinbase) record.tx_flags |= TX_COINBASE;
    if (tx.IsHogEx()) record.tx_flags |= TX_HOGEX;
    if (tx.HasMWEBTx()) record.tx_flags |= TX_HAS_MWEB;
    if (tx.HasWitness()) record.tx_flags |= TX_HAS_WITNESS;
    if (outputs.size() > 1) record.tx_flags |= TX_MULTI_OPRETURN;
    for (const CTxOut& txout : tx.vout) {
        if (txout.scriptPubKey.IsMWEBPegin()) record.tx_flags |= TX_HAS_PEGIN;
    }
    if (!coinbase && !tx.vin.empty()) record.tx_flags |= TX_SPENT_PENDING;
    for (const CTxIn& txin : tx.vin) {
        if (!whole) break;
        TxInRecord in;
        in.prevout = txin.prevout;
        in.script_sig = txin.scriptSig;
        in.sequence = txin.nSequence;
        in.spent_state = coinbase ? SpentState::NONE : SpentState::PENDING;
        record.vin.push_back(std::move(in));
    }
    size_t next_row = 0;
    for (size_t i = 0; i < tx.vout.size() && whole; ++i) {
        const bool is_row = next_row < outputs.size() && outputs[next_row] == i;
        record.vout.push_back(TxOutRecord::FromOutput(tx.vout[i], is_row, is_row ? first_row + uint32_t(next_row) : 0));
        if (is_row) ++next_row;
    }
    if (tx.HasMWEBTx()) {
        record.n_pegin = uint32_t(tx.mweb_tx.GetPegIns().size());
        record.n_pegout = uint32_t(tx.mweb_tx.GetPegOuts().size());
        record.n_kernel = uint32_t(tx.mweb_tx.m_transaction->GetKernels().size());
    }

    TxBrief brief;
    brief.txid = record.txid;
    brief.tx_flags = record.tx_flags;
    brief.paid_by_kind = coinbase ? PaidByKind::COINBASE : tx.IsHogEx() ? PaidByKind::HOGEX : PaidByKind::PENDING;
    brief.vsize = record.vsize;
    brief.n_in = uint32_t(tx.vin.size());
    brief.n_out = uint32_t(tx.vout.size());
    brief.n_rows = uint32_t(outputs.size());

    std::vector<Row> rows;
    for (size_t j = 0; j < outputs.size(); ++j) {
        const CScript& script = tx.vout[outputs[j]].scriptPubKey;
        const ParsedScript parsed = ParseOpReturn(script, PARSE_FACTS);
        Row row;
        row.txpos = pos;
        row.vout = outputs[j];
        row.first_delta = uint32_t(j);
        row.flags = parsed.flags;
        row.value = tx.vout[outputs[j]].nValue;
        row.script_size = uint32_t(script.size());
        row.data_size = uint32_t(parsed.data_size);
        const Span<const unsigned char> head = ScriptHead(script);
        row.head.assign(head.begin(), head.end());
        if (j == 0) row.brief = brief;
        rows.push_back(std::move(row));
    }
    out.record = std::move(record);
    out.rows = std::move(rows);
    return true;
}

std::shared_ptr<BlockRows> ReadBlockRows(const CBlock& block, const uint256& hash)
{
    std::shared_ptr<BlockRows> out;
    std::vector<bool> matches(block.vtx.size(), false);
    uint32_t n = 0;
    for (size_t pos = 0; pos < block.vtx.size(); ++pos) {
        const CTransaction& tx = *block.vtx[pos];
        TxRows tx_rows;
        if (!ReadTxRows(tx, uint32_t(pos), pos == 0 ? WitnessCommitmentIndex(tx) : -1, n, tx_rows)) continue;
        if (!out) out = std::make_shared<BlockRows>();
        matches[pos] = true;
        tx_rows.rows.front().brief.block_time = block.nTime;
        if (!tx.IsCoinBase() && !tx.vin.empty()) out->pending = true;
        n += uint32_t(tx_rows.rows.size());
        for (Row& row : tx_rows.rows) {
            const CScript& script = tx.vout[row.vout].scriptPubKey;
            if (script.size() > SCRIPT_HEAD_SIZE) {
                out->long_scripts.emplace_back(script.begin(), script.end());
            } else {
                out->long_scripts.emplace_back();
            }
            out->rows.push_back(std::move(row));
        }
        out->txs.emplace_back(uint32_t(pos), std::move(tx_rows.record));
    }
    if (!out) return nullptr;
    out->hash = hash;
    out->time = block.nTime;
    out->ntx = uint32_t(block.vtx.size());
    std::vector<uint256> txids;
    txids.reserve(block.vtx.size());
    for (const CTransactionRef& tx : block.vtx) txids.push_back(tx->GetHash());
    out->proof = CPartialMerkleTree(txids, matches);
    // The memory the copy takes, which the queue's bound counts: its structures, the room its vectors hold, and what
    // its scripts take besides.
    size_t bytes = sizeof(BlockRows) + memusage::DynamicUsage(out->rows) + memusage::DynamicUsage(out->long_scripts) +
                   memusage::DynamicUsage(out->txs) + ::GetSerializeSize(out->proof, PROTOCOL_VERSION);
    for (const Row& row : out->rows) bytes += memusage::DynamicUsage(row.head) + memusage::DynamicUsage(row.brief.paid_by);
    for (const std::vector<unsigned char>& script : out->long_scripts) bytes += memusage::DynamicUsage(script);
    for (const auto& tx : out->txs) {
        bytes += memusage::DynamicUsage(tx.second.vin) + memusage::DynamicUsage(tx.second.vout);
        for (const TxInRecord& in : tx.second.vin) bytes += memusage::DynamicUsage(in.script_sig);
        for (const TxOutRecord& o : tx.second.vout) bytes += memusage::DynamicUsage(o.out.scriptPubKey);
    }
    out->bytes = bytes;
    return out;
}

void ResolveSpentCoins(TxRecord& tx, TxBrief& brief, const std::vector<Coin>* coins)
{
    if (coins && coins->size() != tx.vin.size()) coins = nullptr;
    bool all_known = true;
    for (size_t i = 0; i < tx.vin.size(); ++i) {
        TxInRecord& in = tx.vin[i];
        if (in.spent_state == SpentState::PENDING) {
            // A coin whose script the record cannot store was never spent: such an input cannot be in a block.
            if (coins && (*coins)[i].out.scriptPubKey.size() <= MAX_SCRIPT_SIZE && MoneyRange((*coins)[i].out.nValue)) {
                const Coin& coin = (*coins)[i];
                in.spent_state = SpentState::KNOWN;
                if (coin.out.scriptPubKey.size() > SPENT_SCRIPT_INLINE_SIZE) {
                    // Kept under a key of its own: the record holds the coin without its script.
                    in.coin = Coin(CTxOut(coin.out.nValue, CScript()), int(coin.nHeight), coin.fCoinBase, coin.fPegout);
                    in.script_apart = uint32_t(coin.out.scriptPubKey.size());
                } else {
                    in.coin = coin;
                    in.script_apart = 0;
                }
            } else {
                in.spent_state = SpentState::UNAVAILABLE;
                in.coin.Clear();
                in.script_apart = 0;
            }
        }
        if (in.spent_state != SpentState::KNOWN) all_known = false;
    }
    // The script of the coin input i spends: from the coins given, which hold the scripts the record does not.
    const auto spent_script = [&](size_t i) -> const CScript& {
        return coins ? (*coins)[i].out.scriptPubKey : tx.vin[i].coin.out.scriptPubKey;
    };
    tx.tx_flags &= ~TX_SPENT_PENDING;
    brief.tx_flags = tx.tx_flags;
    const bool coinbase = tx.tx_flags & TX_COINBASE;
    const bool hogex = tx.tx_flags & TX_HOGEX;
    // A script kept apart is in `coins` only. Without them (for coins known before this call), the paying script the
    // brief has stays, and the other payees are not counted.
    const bool scripts_missing = !coins && std::any_of(tx.vin.begin(), tx.vin.end(), [](const TxInRecord& in) {
        return in.spent_state == SpentState::KNOWN && in.script_apart > 0;
    });
    const CScript kept = !coins && !tx.vin.empty() && tx.vin[0].script_apart > 0 ? brief.paid_by : CScript();
    brief.paid_by.clear();
    if (coinbase) {
        brief.paid_by_kind = PaidByKind::COINBASE;
    } else if (hogex) {
        brief.paid_by_kind = PaidByKind::HOGEX;
    } else if (!tx.vin.empty() && tx.vin[0].spent_state == SpentState::KNOWN) {
        brief.paid_by_kind = PaidByKind::SCRIPT;
        brief.paid_by = tx.vin[0].script_apart > 0 && !coins ? kept : spent_script(0);
    } else {
        brief.paid_by_kind = PaidByKind::UNAVAILABLE;
    }
    brief.fee = -1;
    brief.n_other = N_OTHER_UNKNOWN;
    brief.other_value = 0;
    if (!all_known || coinbase || hogex) return;

    CAmount in_value = 0;
    // The spent scripts, without copies: a transaction can spend coins whose scripts are many times its size.
    const auto less = [](const CScript* a, const CScript* b) { return *a < *b; };
    std::set<const CScript*, decltype(less)> spent_scripts(less);
    for (size_t i = 0; i < tx.vin.size(); ++i) {
        in_value += tx.vin[i].coin.out.nValue;
        if (!MoneyRange(in_value)) return;
        spent_scripts.insert(&spent_script(i));
    }
    CAmount out_value = 0;
    uint32_t n_other = 0;
    CAmount other_value = 0;
    for (const TxOutRecord& o : tx.vout) {
        out_value += o.out.nValue;
        if (!MoneyRange(out_value)) return;
        if (o.kind == TxOutRecord::Kind::ROW || IsOpReturn(o.out.scriptPubKey)) continue;
        if (spent_scripts.count(&o.out.scriptPubKey)) continue;
        ++n_other;
        other_value += o.out.nValue;
    }
    // The fee of a transaction that moves coins into MWEB is not computed here, so that it agrees with the fee of
    // the same transaction while it is unconfirmed.
    if (!(tx.tx_flags & (TX_HAS_MWEB | TX_HAS_PEGIN)) && in_value >= out_value) brief.fee = in_value - out_value;
    if (scripts_missing) return;
    brief.n_other = uint8_t(std::min<uint32_t>(n_other, N_OTHER_UNKNOWN - 1));
    brief.other_value = MoneyRange(other_value) ? other_value : 0;
}

size_t CompactionPiecesStep(std::vector<HeightRange>& left, uint64_t max_bytes, const std::function<uint64_t(HeightRange)>& estimate,
                            size_t max_estimates, std::vector<HeightRange>& pieces)
{
    // The ranges still to look at, the lowest last: each is a piece when it is small enough or a single height, and is
    // halved otherwise. log2(heights) halvings at most, and one estimate for each range looked at.
    size_t estimates = 0;
    while (!left.empty()) {
        const HeightRange range = left.back();
        if (range.lo != range.hi && estimates >= max_estimates) break;
        left.pop_back();
        if (range.lo == range.hi || (++estimates, estimate(range) <= max_bytes)) {
            pieces.push_back(range);
            continue;
        }
        const int32_t mid = int32_t(range.lo + (int64_t{range.hi} - range.lo) / 2);
        left.push_back({mid + 1, range.hi});
        left.push_back({range.lo, mid});
    }
    return estimates;
}

std::vector<HeightRange> CompactionPieces(HeightRange heights, uint64_t max_bytes, const std::function<uint64_t(HeightRange)>& estimate)
{
    std::vector<HeightRange> pieces;
    std::vector<HeightRange> left;
    if (heights.lo <= heights.hi) left.push_back(heights);
    CompactionPiecesStep(left, max_bytes, estimate, std::numeric_limits<size_t>::max(), pieces);
    return pieces;
}

void WorkerHold::Close()
{
    LOCK(m_mutex);
    m_closed = true;
}

void WorkerHold::Open()
{
    {
        LOCK(m_mutex);
        m_closed = false;
    }
    m_cv.notify_all();
}

bool WorkerHold::WaitUntilHeld(std::chrono::milliseconds timeout)
{
    WAIT_LOCK(m_mutex, lock);
    return m_cv.wait_for(lock, timeout, [&]() EXCLUSIVE_LOCKS_REQUIRED(m_mutex) { return m_waiting; });
}

uint64_t WorkerHold::Passes()
{
    LOCK(m_mutex);
    return m_passes;
}

bool WorkerHold::WaitUntilPasses(uint64_t count, std::chrono::milliseconds timeout)
{
    WAIT_LOCK(m_mutex, lock);
    return m_cv.wait_for(lock, timeout, [&]() EXCLUSIVE_LOCKS_REQUIRED(m_mutex) { return m_passes >= count; });
}

void WorkerHold::Pass()
{
    WAIT_LOCK(m_mutex, lock);
    ++m_passes;
    m_cv.notify_all();
    if (!m_closed) return;
    m_waiting = true;
    m_cv.notify_all();
    m_cv.wait(lock, [&]() EXCLUSIVE_LOCKS_REQUIRED(m_mutex) { return !m_closed; });
    m_waiting = false;
}

//! One block the node connected or disconnected, queued for the worker.
struct Record::Item {
    enum class Kind : uint8_t { CONNECT, DISCONNECT, DROPPED };
    Kind kind{Kind::CONNECT};
    const CBlockIndex* index{nullptr};
    std::shared_ptr<const BlockRows> rows; //!< a connected block with rows
    size_t bytes{0};
};

//! An older block that the backfill read and has not written yet.
struct Record::BackfillRead {
    //! What became of the block's undo data, which the backfill reads for a block whose transactions with rows
    //! spend coins.
    enum class Undo : uint8_t {
        NOT_NEEDED, //!< no transaction with rows spends a coin
        READ,       //!< read: `undo` holds it
        MISSING,    //!< the node deleted it (pruning): the coins are not available
        UNREADABLE, //!< it could not be read: the coins are looked up again at the next start
    };
    int32_t height{-1};
    const CBlockIndex* index{nullptr}; //!< the block read: the ancestor of the record's tip block when it was read
    std::shared_ptr<BlockRows> rows;   //!< null for a block without rows
    Undo undo_state{Undo::NOT_NEEDED};
    std::unique_ptr<CBlockUndo> undo;
};

//! What only the worker uses.
struct Record::WorkerState {
    std::shared_ptr<CDBWrapper> db;
    //! What the record stores about itself ('V'); its flags say whether a trim's clean-up is owed.
    RecordMeta meta;
    HeightSet coverage;
    int32_t floor{-1};
    //! The heights the record stores as unreadable ('C'): found unreadable in this run or in an earlier one and not
    //! covered since. At most MAX_UNREADABLE_RANGES ranges.
    HeightSet unreadable;
    Stats stats;
    const CBlockIndex* tip{nullptr};
    //! Heights whose transaction records still lack coins they spend (the 'P' keys).
    std::set<int32_t> pending;
    bool is_new{false};
    bool cut_at_start{false};
    Clock::time_point last_sync{Clock::now()};
    Clock::time_point next_cs_main{};

    // What the backfill found in this run, for the reasons of the gaps (see MAX_GAP_RANGES for why each run of
    // uncovered heights has one reason but around unreadable heights and where the backfill is). None of it is
    // stored but `unreadable`: at the next start every uncovered height is read again.
    //! Heights found unreadable in this run (a subset of `unreadable`); at most MAX_UNREADABLE_RANGES ranges.
    HeightSet unreadable_now;
    //! Heights whose blocks the node no longer has.
    HeightSet pruned;
    //! Heights left unread in this run because a list of the record's was full: always whole runs.
    HeightSet skipped;
    //! The highest height still to read of the run the backfill is going through, while that run holds heights
    //! found pruned or unreadable above heights not read yet: the backfill reads it before any other, so that at
    //! most one run has heights of both kinds.
    Optional<int32_t> walk;
    //! Older blocks read and not written yet: the next step writes them, after the queued blocks of the node.
    std::vector<BackfillRead> reads;
    //! Heights whose undo data could not be read once in this run, and when it is tried again (UNDO_RETRY_DELAY).
    std::map<int32_t, Clock::time_point> undo_failed;
    //! Whether the last published snapshot has a gap with the reason PENDING, and whether one had before.
    bool has_pending{false};
    bool had_pending{false};
    Clock::time_point next_progress{};
    //! When the worker next asks the node whether its initial download goes on.
    Clock::time_point next_download_look{};

    // The measurements of the files and of the disk.
    Clock::time_point next_measure{};
    uint64_t written_since_measure{0};
    bool paused{false};
    // A trim in progress: the record's count of its bytes it brings itself down to, the limit it began under and
    // the floor before it began. It first finds its floor: it adds up the bytes of the block entries from the oldest
    // (the next height to look at, the bytes found, the floor they give) until what is left is at the target.
    Optional<uint64_t> trim_target;
    uint64_t trim_cap{0};
    int32_t trim_from{-1};
    int32_t trim_next{0};
    uint64_t trim_bytes{0};
    int32_t trim_floor{-1};
    //! Block entries may lie below the floor (the floor of a trim was written, or a crash came before its heights
    //! were erased): they are erased from `erase_from` on; `erased_below` counts them.
    bool erase_below{false};
    int32_t erase_from{0};
    uint64_t erased_below{0};
    //! A trim's floor was written and its clean-up (the erasing below the floor, the compaction) has not ended:
    //! stored as RECORD_TRIM_OWED, so that a restart finishes it before it may trim again.
    bool trim_owed{false};
    //! The prefixes of keys whose pieces to compact are still to be planned; the prefix being planned and the ranges
    //! of it still to look at (PLAN_ESTIMATES_A_STEP estimates a step); then the pieces of the database to compact,
    //! as pairs of keys.
    std::deque<uint8_t> plan;
    uint8_t plan_prefix{0};
    std::vector<HeightRange> plan_left;
    std::deque<std::pair<std::vector<unsigned char>, std::vector<unsigned char>>> compact;
    // The erasing of stale rows, once in a run: the height it goes on from, and whether it is done.
    int32_t stale_from{0};
    bool stale_done{false};
    uint64_t stale_erased{0};
    //! A batch with rows of older blocks was written without sync on a node that prunes: the next write syncs.
    bool sync_owed{false};

    int32_t TipHeight() const { return tip ? tip->nHeight : -1; }
    bool IsVisible(int32_t height) const { return height >= 0 && height >= floor && height <= TipHeight() && coverage.Contains(height); }
    //! The heights a reader can see or find in a gap: from the floor (or 0) to the record's tip.
    HeightRange Window() const { return {std::max(floor, 0), TipHeight()}; }
    //! Whether the backfill is still to read this height: in the window, not covered and not found unreadable,
    //! pruned or skipped.
    bool Pending(int32_t height) const
    {
        const HeightRange window = Window();
        return height >= window.lo && height <= window.hi && !coverage.Contains(height) &&
               !unreadable_now.Contains(height) && !pruned.Contains(height) && !skipped.Contains(height);
    }
    //! Whether the stored tip locator may describe the record's tip block: no covered height lies above it (after
    //! start-up case B the stored locator describes those heights, and one of the tip would make the next start cut
    //! them).
    bool LocatorFitsTip() const
    {
        const std::vector<HeightRange>& ranges = coverage.Ranges();
        return tip && (ranges.empty() || ranges.back().hi <= tip->nHeight);
    }
};

//! The node's state notifications reach the record through this, which outlives the record: the destructor cuts the
//! link before the record goes.
struct NodeLink {
    Mutex mutex;
    Record* record GUARDED_BY(mutex){nullptr};
};

namespace {
//! What the record registers for the validation callbacks. It holds the record weakly: while a callback runs it holds
//! the record, and a record that its owners have let go of is gone, so the callback does nothing.
class Callbacks final : public CValidationInterface
{
    const std::weak_ptr<Record> m_record;

public:
    explicit Callbacks(std::weak_ptr<Record> record) : m_record(std::move(record)) {}

    void BlockConnected(const std::shared_ptr<const CBlock>& block, const CBlockIndex* index) override
    {
        if (const std::shared_ptr<Record> record = m_record.lock()) record->BlockConnected(block, index);
    }
    void BlockDisconnected(const std::shared_ptr<const CBlock>& block, const CBlockIndex* index) override
    {
        if (const std::shared_ptr<Record> record = m_record.lock()) record->BlockDisconnected(block, index);
    }
};
} // namespace

struct Record::Signals {
    boost::signals2::signal<void(const RecordChange&)> changed;
    std::shared_ptr<NodeLink> link{std::make_shared<NodeLink>()};
    std::vector<boost::signals2::connection> node;
};

//! One batch of the worker, and what it changes.
class Record::Batch
{
public:
    Batch(CDBWrapper& db, BatchInfo::Kind kind) : batch(db) { info.kind = kind; }

    CDBBatch batch;
    BatchInfo info;
    Clock::time_point begun{Clock::now()};
    //! Heights whose keys it writes or erases: a later item of the same height goes into the next batch.
    std::set<int32_t> touched;
    size_t items{0};
    bool rows{false};
    bool live{false}; //!< it moves the record's tip, so it writes the tip locator
    bool coverage_changed{false};
    bool stats_changed{false};
    HeightRange added{0, -1};
    HeightRange removed{0, -1};
    HeightRange updated{0, -1};
    uint32_t new_rows{0};
    uint64_t uncovered_for_limit{0};
    //! The connected blocks it writes, with their numbers of rows, for the log.
    std::vector<std::pair<int32_t, uint32_t>> connected;
    //! The older blocks it writes, with their numbers of rows, for the log.
    std::vector<std::pair<int32_t, uint32_t>> backfilled;
    //! It holds rows of older blocks (on a node that prunes, such a batch is synced; PRUNED_SYNC_INTERVAL).
    bool backfill_rows{false};
    //! The blocks with rows it writes (height, hash), which the list of unconfirmed outputs hears of once the
    //! snapshot that shows them is published.
    std::vector<std::pair<int32_t, uint256>> written;
};

/**
 * Reads of the database.
 *
 * A single key is read with the database's own lookup, which reports a damaged file. Scans go through one iterator,
 * so that every key a reader scans belongs to one state of the database. The tree's iterator reports no error: a
 * table block it cannot read is passed over, and at the end it becomes invalid. So the key 'z', which sorts after
 * every other key and is never erased, ends every scan; and a scan of rows checks what it finds against the block
 * entries: a block's rows are numbered 0 to nrows - 1, and in a covered stretch of heights the heights with rows
 * are exactly those with a block entry. A failure throws ReadError.
 */
class Record::Reader
{
public:
    //! A reader of a reader thread, which holds the database open until it ends.
    explicit Reader(Record& record) : m_record(record), m_worker(false)
    {
        m_db = record.BeginRead();
    }
    //! The worker's reader.
    Reader(Record& record, std::shared_ptr<CDBWrapper> db) : m_record(record), m_worker(true), m_db(std::move(db)) {}
    ~Reader()
    {
        m_it.reset();
        if (!m_worker && m_db) {
            m_db.reset();
            m_record.EndRead();
        }
    }
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    bool Open() const { return m_db != nullptr; }

    //! The value of a single key; false when the key is not there.
    template <typename K, typename V>
    bool Point(const K& key, V& value)
    {
        const std::vector<unsigned char> bytes = KeyBytes(key);
        RawBytes raw;
        try {
            if (!m_db->Read(RawBytes{bytes}, raw)) return false;
        } catch (const std::exception&) {
            throw ReadError();
        }
        Hook(bytes);
        try {
            Decode(raw.bytes, value);
        } catch (const std::exception&) {
            throw ReadError();
        }
        return true;
    }

    void Seek(std::vector<unsigned char> key)
    {
        It().Seek(RawBytes{key});
        Land();
    }

    void Next()
    {
        It().Next();
        Land();
    }

    //! The key the reader's scan stands on.
    const std::vector<unsigned char>& Key() const { return m_key; }
    uint8_t Prefix() const { return m_key[0]; }

    //! That key, as a key of type K.
    template <typename K>
    void KeyAs(K& key)
    {
        try {
            Decode(m_key, key);
        } catch (const std::exception&) {
            throw ReadError();
        }
    }

    //! The value at that key.
    template <typename V>
    void Value(V& value)
    {
        Hook(m_key);
        RawBytes raw;
        if (!It().GetValue(raw)) throw ReadError();
        try {
            Decode(raw.bytes, value);
        } catch (const std::exception&) {
            throw ReadError();
        }
    }

    //! The scan's value of `key`; false when the scan finds another key there.
    template <typename K, typename V>
    bool Scanned(const K& key, V& value)
    {
        const std::vector<unsigned char> bytes = KeyBytes(key);
        Seek(bytes);
        if (m_key != bytes) return false;
        Value(value);
        return true;
    }

    //! The first row key at or after `key`; none when no row key follows.
    Optional<RowKey> FirstRowFrom(const RowKey& key)
    {
        Seek(KeyBytes(RowDbKey(key)));
        if (Prefix() != prefix::ROW) return nullopt;
        RowDbKey found;
        KeyAs(found);
        return found.key;
    }

    /**
     * The block entries at the heights lo to hi, lowest first, at most READ_BLOCK_ENTRIES of them; `cut` when there
     * are more. Only the entries are read.
     */
    void BlockEntries(int32_t lo, int32_t hi, std::vector<std::pair<int32_t, BlockMeta>>& out, bool& cut)
    {
        out.clear();
        cut = false;
        if (lo > hi) return;
        for (Seek(KeyBytes(HeightKey(prefix::BLOCK, lo))); Prefix() == prefix::BLOCK; Next()) {
            HeightKey key{prefix::BLOCK, 0};
            KeyAs(key);
            if (key.height > hi) break;
            if (out.size() == READ_BLOCK_ENTRIES) {
                cut = true;
                break;
            }
            out.emplace_back(key.height, BlockMeta());
            Value(out.back().second);
        }
    }

    //! Whether the database holds any key of the record (a new database holds only its obfuscation key).
    bool AnyRecordKey()
    {
        It().Seek(RawBytes{{prefix::COVERAGE}});
        return It().Valid();
    }

    //! Bytes of a row's script, from its head or its pieces.
    bool ScriptBytes(const RowKey& key, const Row& row, uint64_t offset, uint64_t max_bytes, std::vector<unsigned char>& out)
    {
        return ReadScriptBytes(row, offset, max_bytes, [&](uint32_t k, std::vector<unsigned char>& piece) {
            ScriptPiece value;
            if (!Point(PieceDbKey(key, k), value)) return false;
            piece = std::move(value.bytes);
            return true;
        }, out);
    }

private:
    CDBIterator& It()
    {
        if (!m_it) m_it.reset(m_db->NewIterator());
        return *m_it;
    }

    //! Every scan ends on the key 'z': a scan that runs out of keys has failed.
    void Land()
    {
        if (!It().Valid()) throw ReadError();
        RawBytes key;
        if (!It().GetKey(key) || key.bytes.empty()) throw ReadError();
        m_key = std::move(key.bytes);
    }

    void Hook(const std::vector<unsigned char>& key)
    {
        if (m_record.m_hooks.on_read) {
            try {
                m_record.m_hooks.on_read(key[0], m_worker);
            } catch (const std::exception&) {
                throw ReadError();
            }
        }
    }

    Record& m_record;
    const bool m_worker;
    std::shared_ptr<CDBWrapper> m_db;
    std::unique_ptr<CDBIterator> m_it;
    std::vector<unsigned char> m_key;
};

namespace {

//! Runs f under cs_main for the worker, keeping its holds short: after a hold longer than `slice` (CS_MAIN_SLICE, the
//! record's test hook cs_main_slice), the next one may begin only twice that long later (next_hold), and the worker
//! does its other work meanwhile. The wait for the lock is not part of the hold.
template <typename F>
void WithCsMain(Clock::time_point& next_hold, std::chrono::milliseconds slice, F f)
{
    Clock::duration held;
    {
        LOCK(cs_main);
        const Clock::time_point begun = Clock::now();
        f();
        held = Clock::now() - begun;
    }
    if (held > slice) {
        Log(LogEvent::CS_MAIN_HELD, std::chrono::duration_cast<std::chrono::milliseconds>(held).count());
        next_hold = Clock::now() + 2 * held;
    }
}

//! Reads a block's undo data for the worker; false when it could not be read. The node's reader (UndoReadFromDisk in
//! validation.cpp) tells of that in two ways. For undo data that fails its checks it returns false. But it reads the
//! size that precedes the undo data outside its own try block, so when the undo file ends before that size, as in a
//! blocks directory that was copied only in part, it throws what the file reader throws. To the record both are undo
//! data that the node has and that could not be read (UndoUnreadable). If the exception were let through, it would
//! fail the record at every start, for the sake of coins that the record can do without.
bool ReadUndo(CBlockUndo& undo, const CBlockIndex* index) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    try {
        return UndoReadFromDisk(undo, index);
    } catch (const std::ios_base::failure&) {
        return false;
    }
}

//! Whether the import of blocks that every start of the node makes is over, as far as the node's mempool tells: the
//! node loads it as the last step of that import (ThreadImport in init.cpp). Without a mempool there is nothing to
//! tell by, and the import counts as over (a test's record, which gives start() none).
//!
//! The record needs this before it asks the node whether its initial block download goes on, because the node's
//! answer (IsInitialBlockDownload in validation.cpp) is more than a look: its first "no" is final, and it says "no" as
//! soon as its best block is recent, unless it is importing blocks at that moment. The import of a start connects the
//! blocks of the node's files that its chain state does not hold yet, after a crash up to a day of blocks. A question
//! before the import would end the download, and the node would announce each of those blocks as a new one: to
//! -blocknotify, to its ZMQ clients and to its peers. The import runs on a thread of its own that begins some time
//! after the record is loaded, often after the record is started, and nothing tells that it has begun. That it has
//! ended, the mempool tells.
bool ImportOver(const CTxMemPool* mempool)
{
    return !mempool || mempool->IsLoaded();
}

} // namespace

Record::Record(fs::path path, const Options& options) : Record(std::move(path), options, RecordTestHooks{}) {}

Record::Record(fs::path path, const Options& options, RecordTestHooks hooks)
    : m_path(std::move(path)), m_options(options), m_hooks(std::move(hooks)), m_pruned(fPruneMode),
      m_signals(std::make_unique<Signals>()),
      m_list(std::make_shared<MempoolView>([this](int32_t height, const uint256& hash) { return HoldsBlock(height, hash); },
                                           m_hooks.mempool))
{
    m_visibility = EmptyVisibility(0, 0);
    m_status.coverage = m_visibility->coverage;
    m_status.pruned = m_pruned;
    m_status.explicit_options = m_options.explicit_options;
    m_cap = m_options.max_size_bytes;
    m_status.cap_bytes = m_cap;
    m_last_notify = Clock::now() - NOTIFY_INTERVAL;
}

Record::~Record()
{
    // No node lock and no node global here. When the record was not stopped, the node's notifications are cut off
    // through the link, and the registration for the validation callbacks that is left reaches nothing. No worker
    // runs: a running worker holds the record. A worker that has ended is joined; and when the worker held the last
    // reference, this runs as the last thing on its thread, which is then detached. The list of unconfirmed outputs
    // ends first: its thread may ask HoldsBlock until then.
    m_list->End();
    {
        LOCK(m_signals->link->mutex);
        m_signals->link->record = nullptr;
    }
    std::thread worker;
    {
        LOCK(m_mutex);
        m_crashed = true;
        worker = std::move(m_worker);
    }
    if (m_hooks.hold) m_hooks.hold->Open();
    m_work_cv.notify_all();
    if (worker.joinable()) {
        if (worker.get_id() == std::this_thread::get_id()) {
            worker.detach();
        } else {
            worker.join();
        }
    }
}

void Record::ConnectNodeState()
{
    {
        LOCK(m_signals->link->mutex);
        if (m_signals->link->record) return;
        m_signals->link->record = this;
    }
    std::shared_ptr<NodeLink> link = m_signals->link;
    m_signals->node.push_back(uiInterface.NotifyBlockTip_connect([link](SynchronizationState state, const CBlockIndex* index) {
        LOCK(link->mutex);
        if (link->record) link->record->OnBlockTip(state, index);
    }));
    m_signals->node.push_back(uiInterface.NotifyHeaderTip_connect([link](SynchronizationState state, const CBlockIndex* index) {
        LOCK(link->mutex);
        if (link->record) link->record->OnHeaderTip(state, index);
    }));
}

void Record::DisconnectNodeState()
{
    for (boost::signals2::connection& connection : m_signals->node) connection.disconnect();
    m_signals->node.clear();
}

void Record::OnBlockTip(SynchronizationState state, const CBlockIndex* index)
{
    if (!index) return;
    bool download_ended;
    {
        LOCK(m_mutex);
        m_node_known = true;
        m_node_tip = index;
        m_node_tip_height = index->nHeight;
        m_node_tip_time = index->GetBlockTime();
        m_node_tip_hash = index->GetBlockHash();
        download_ended = m_initial_download && state == SynchronizationState::POST_INIT;
        m_initial_download = state != SynchronizationState::POST_INIT;
        m_change.kinds |= RecordChange::STATUS;
    }
    m_tip_cv.notify_all();
    // The backfill of a node that does not prune waited for the end of the initial download.
    if (download_ended) m_work_cv.notify_all();
}

void Record::OnHeaderTip(SynchronizationState state, const CBlockIndex* index)
{
    if (!index) return;
    LOCK(m_mutex);
    m_header_tip = index->nHeight;
    m_header_tip_time = index->GetBlockTime();
    m_change.kinds |= RecordChange::STATUS;
}

void Record::SetState(State state)
{
    if (m_state == state) return;
    m_state = state;
    // The line goes to the debug log once the caller has let go of m_mutex (LogStates): no thread holds the mutex
    // while it writes to a file.
    m_state_lines.emplace_back(state, m_reason);
    // A change of the state that ends a run (OFF, STOPPING, FAILED, STOPPED) is sent at once: whoever makes it calls
    // SendChanges(true) once it has let go of the mutex (NOTIFY_INTERVAL).
    m_change.kinds |= RecordChange::STATUS;
    m_state_cv.notify_all();
    // A wait for the tip ends when the record leaves RUNNING and BACKFILLING.
    m_tip_cv.notify_all();
}

void Record::LogStates()
{
    // m_log_mutex keeps the lines in the order of the changes when two threads write them.
    LOCK(m_log_mutex);
    std::vector<std::pair<State, FailReason>> lines;
    {
        LOCK(m_mutex);
        lines.swap(m_state_lines);
    }
    for (const auto& line : lines) {
        if (line.first == State::FAILED) {
            Log(LogEvent::FAILED, int64_t(line.second));
        } else {
            Log(LogEvent::STATE, int64_t(line.first));
        }
    }
}

void Record::Fail(FailReason reason)
{
    {
        LOCK(m_mutex);
        if (m_state == State::FAILED || m_state == State::STOPPED || m_crashed) return;
        m_reason = reason;
        // The current snapshot carries the counter's value: a batch that raised it and then failed changed
        // nothing (a write of the database is all or nothing), so the rows the snapshot shows are still there,
        // and a reader's check passes for what it reads from now on.
        if (m_visibility && m_visibility->removals != m_removals) {
            auto visibility = std::make_shared<Visibility>(*m_visibility);
            visibility->removals = m_removals.load();
            visibility->generation = ++m_generation;
            m_status.generation = visibility->generation;
            m_visibility = std::move(visibility);
        }
        SetState(State::FAILED);
        m_accepting = false;
        m_queue.clear();
        m_queue_bytes = 0;
    }
    LogStates();
    Unregister();
    m_work_cv.notify_all();
    m_tip_cv.notify_all();
    SendChanges(true);
}

void Record::Register()
{
    std::shared_ptr<CValidationInterface> callbacks;
    {
        LOCK(m_mutex);
        if (m_callbacks || m_stopping) return;
        callbacks = std::make_shared<Callbacks>(shared_from_this());
        m_callbacks = callbacks;
        m_accepting = true;
    }
    RegisterSharedValidationInterface(callbacks);
}

void Record::Unregister()
{
    std::shared_ptr<CValidationInterface> callbacks;
    {
        LOCK(m_mutex);
        m_accepting = false;
        callbacks = std::move(m_callbacks);
        m_callbacks.reset();
    }
    if (callbacks) UnregisterSharedValidationInterface(callbacks);
}

void Record::load()
{
    Options options;
    {
        LOCK(m_mutex);
        m_options_fixed = true;
        options = m_options;
        m_cap = options.max_size_bytes;
        m_status.cap_bytes = m_cap;
    }
    // The list of unconfirmed outputs works whatever becomes of the record below.
    m_list->Load(options.mempool);
    ConnectNodeState();
    if (!options.record) {
        {
            LOCK(m_mutex);
            SetState(State::OFF);
            m_loaded = true;
        }
        LogStates();
        return;
    }
    try {
        const bool opened = Open(options.reindex);
        LOCK(m_mutex);
        m_loaded = true;
        if (!opened || m_state == State::FAILED || m_stopping) return;
        StartWorker(Job::OPEN);
    } catch (...) {
        Fail(FailReason::INTERNAL);
        LOCK(m_mutex);
        m_loaded = true;
    }
}

bool Record::Open(bool wipe)
{
    {
        LOCK(m_mutex);
        if (m_stopping) return false;
        m_reason = FailReason::NONE;
        SetState(State::OPENING);
    }
    LogStates();
    SendChanges(false);
    bool open;
    {
        LOCK(m_mutex);
        open = m_db != nullptr;
    }
    // A database left open by a failure is closed before it is opened again.
    if (open) CloseDatabase();
    std::shared_ptr<CDBWrapper> db;
    try {
        db = std::make_shared<CDBWrapper>(m_path, DB_CACHE_BYTES, /*fMemory=*/false, wipe, /*obfuscate=*/true);
    } catch (const std::exception&) {
        Fail(FailReason::OPEN_FAILED);
        return false;
    }
    auto w = std::make_unique<WorkerState>();
    w->db = db;
    StoredCoverage stored;
    CBlockLocator locator;
    FailReason reason = FailReason::NONE;
    try {
        Reader reader(*this, db);
        RecordMeta meta;
        if (!reader.Point(uint8_t{prefix::META}, meta)) {
            if (reader.AnyRecordKey()) {
                reason = FailReason::OPEN_FAILED;
            } else {
                w->is_new = true;
            }
        } else if (meta.format > FORMAT_VERSION) {
            reason = FailReason::NEWER_FORMAT;
        } else if (meta.format != FORMAT_VERSION) {
            reason = FailReason::OPEN_FAILED;
        } else if (meta.genesis_hash != Params().GenesisBlock().GetHash()) {
            reason = FailReason::OTHER_CHAIN;
        } else {
            w->meta = meta;
            w->trim_owed = meta.flags & RECORD_TRIM_OWED;
            NoValue end;
            if (!reader.Point(uint8_t{prefix::END}, end) || !reader.Point(uint8_t{prefix::COVERAGE}, stored) ||
                !reader.Point(uint8_t{prefix::STATS}, w->stats)) {
                reason = FailReason::OPEN_FAILED;
            } else {
                reader.Point(uint8_t{prefix::TIP}, locator);
                // A trim that a stop or a crash cut short, before its erasing or its compaction ended: the worker
                // finishes it before it may measure its files for another (block entries below the floor also
                // mark it, for a record that stored no mark).
                if (stored.floor > 0) {
                    std::vector<std::pair<int32_t, BlockMeta>> below;
                    bool cut;
                    reader.BlockEntries(0, stored.floor - 1, below, cut);
                    w->erase_below = w->trim_owed || !below.empty();
                    w->trim_from = 0;
                }
                // The heights whose coins are still to be looked up.
                for (reader.Seek(KeyBytes(HeightKey(prefix::PENDING, 0))); reader.Prefix() == prefix::PENDING; reader.Next()) {
                    HeightKey key{prefix::PENDING, 0};
                    reader.KeyAs(key);
                    w->pending.insert(key.height);
                }
            }
        }
    } catch (const ReadError&) {
        reason = FailReason::OPEN_FAILED;
    }
    if (!w->is_new) {
        // Readers find a new database only once its first batch has written the keys every scan needs.
        LOCK(m_mutex);
        m_db = db;
    }
    if (reason != FailReason::NONE) {
        Fail(reason);
        return false;
    }
    if (!HeightSet::FromRanges(stored.ranges, w->coverage)) {
        Fail(FailReason::OPEN_FAILED);
        return false;
    }
    w->floor = stored.floor;
    if (!HeightSet::FromRanges(stored.unreadable, w->unreadable)) {
        Fail(FailReason::OPEN_FAILED);
        return false;
    }

    // Register before the tip is read, so that no block is missed; callbacks queue until the worker runs.
    Register();
    const HeightSet loaded = w->coverage;
    {
        LOCK(cs_main);
        const CChain& active = ::ChainActive();
        const CBlockIndex* tip = active.Tip();
        const int32_t height = active.Height();
        if (locator.vHave.empty()) {
            // No locator: a new record, or one that never wrote a block. Nothing is covered.
            w->coverage = HeightSet();
        } else {
            const CBlockIndex* t = LookupBlockIndex(locator.vHave[0]);
            bool known = false;
            for (const uint256& hash : locator.vHave) {
                if (LookupBlockIndex(hash)) {
                    known = true;
                    break;
                }
            }
            if (!known) {
                // The block index was built again (-reindex): every row is invisible until its block connects.
                w->coverage = HeightSet();
            } else {
                // The record wrote no height above its tip; a range above it is damage.
                if (t) w->coverage.RemoveAbove(t->nHeight);
                if (height < 0 && t) {
                    // The active chain is empty and the record's tip is known (-reindex-chainstate): nothing is cut,
                    // nothing is visible. When the tip is not known, the case below cuts everything.
                } else if (t && active.Contains(t)) {
                    // The record's tip is on the active chain: nothing is cut.
                } else if (t && t->nHeight > height && t->GetAncestor(height) == tip) {
                    // The active chain is behind the record's tip: nothing is cut; rows above it stay invisible.
                } else {
                    // The chain reorganised while the record was not running: heights above the fork leave coverage.
                    const CBlockIndex* fork = FindForkInGlobalIndex(active, locator);
                    w->coverage.RemoveAbove(fork ? fork->nHeight : -1);
                }
            }
        }
        w->tip = tip;
    }
    w->cut_at_start = w->coverage != loaded;
    m_w = std::move(w);
    // What a reader saw of the database before it was opened again (a switch, a rebuild) no longer holds.
    ++m_removals;
    Publish(nullptr);
    // Heights still to read at the start count as read from now on, so that the line that sums the reading up is
    // written also when the worker's first step gives every one of them its reason.
    m_w->had_pending = m_w->has_pending;
    m_w->next_progress = Clock::now() + m_hooks.backfill_progress_interval;
    return true;
}

void Record::StartWorker(Job job)
{
    std::thread previous = std::move(m_worker);
    m_worker_running = true;
    m_ending = false;
    // The worker holds the record for as long as it runs, so that the record is never destroyed under it. The thread
    // that starts it holds the record too (an owner, a running callback, or the worker that ends), so this reference
    // is never the last when it is taken.
    std::shared_ptr<Record> self = shared_from_this();
    m_worker = std::thread([this, job, self = std::move(self), previous = std::move(previous)]() mutable {
        if (previous.joinable()) previous.join();
        WorkerMain(job, self);
        // Last: when the record's owners have let go of it, it goes here, and nothing of it is used after this.
        self.reset();
    });
}

void Record::WorkerMain(Job job, const std::shared_ptr<Record>& self)
{
    util::ThreadRename(std::string{WORKER_THREAD_NAME});
    try {
        bool opened = true;
        if (job == Job::REBUILD) {
            CloseDatabase();
            opened = Open(/*wipe=*/true);
        } else if (!m_w) {
            opened = Open(/*wipe=*/false);
        }
        if (opened) Loop(self);
    } catch (...) {
        Fail(FailReason::INTERNAL);
    }
    LOCK(m_mutex);
    m_worker_running = false;
    // What was asked while the worker ended: build again, or switch on again (a failed record is only built again).
    const bool may_start = !m_stopping && !m_crashed;
    const bool rebuild = may_start && m_rebuild_requested;
    const bool reopen = may_start && !rebuild && m_switch_pending == Pending::ON && m_state == State::OFF;
    m_rebuild_requested = false;
    m_off_requested = false;
    m_switch_pending = Pending::NONE;
    m_ending = false;
    m_state_cv.notify_all();
    if (rebuild) {
        StartWorker(Job::REBUILD);
    } else if (reopen) {
        StartWorker(Job::OPEN);
    }
}

void Record::Loop(const std::shared_ptr<Record>& self)
{
    // Whether the run ends with a rebuild.
    bool rebuild = false;
    // The step that ran: what an exception in it means.
    auto run = [this, &rebuild](const std::function<bool()>& step) -> bool {
        try {
            return step();
        } catch (const TestCrash&) {
            LOCK(m_mutex);
            m_crashed = true;
        } catch (const ReadError&) {
            Fail(FailReason::READ_FAILED);
        } catch (const dbwrapper_error&) {
            Fail(FailReason::WRITE_FAILED);
        } catch (const std::ios_base::failure&) {
            // A value the format refuses to store.
            Fail(FailReason::WRITE_FAILED);
        } catch (...) {
            Fail(FailReason::INTERNAL);
        }
        // A rebuild asked for survives a failure of the database it replaces: the end of WorkerMain makes it.
        if (rebuild) {
            LOCK(m_mutex);
            m_rebuild_requested = true;
        }
        return false;
    };
    // The disk is measured before the run's first write, so that a record on a disk that is low from the start
    // writes nothing; its first batch then waits, as the node's blocks do, until the space is back.
    if (!run([this] { return Measure(true); })) return;
    while (true) {
        if (!m_w->paused && !run([this] { return WriteFirstBatch(); })) return;
        if (m_hooks.hold) m_hooks.hold->Pass();
        if (self && self.use_count() == 1) {
            // The record's owners have let go of it without stop(): it ends, writing nothing more.
            {
                LOCK(m_mutex);
                m_crashed = true;
                m_accepting = false;
            }
            Unregister();
            return;
        }
        std::deque<std::unique_ptr<Item>> items;
        bool draining;
        bool ending;
        {
            LOCK(m_mutex);
            if (m_state == State::FAILED || m_crashed) return;
            // The items taken stay in the queue's count until they are written (ApplyItems). While the record is
            // paused for lack of disk space they stay queued (ending below drops them).
            if (!m_w->paused) items.swap(m_queue);
            if (!m_ending && (m_stopping || m_off_requested || m_rebuild_requested)) {
                // The run ends: what is asked from now on waits for its end.
                m_ending = true;
                rebuild = m_rebuild_requested;
                m_off_requested = false;
                m_rebuild_requested = false;
            }
            ending = m_ending;
            draining = m_draining || ending;
            if (ending && m_accepting) {
                // Switched off or rebuilt while running: nothing more is queued, and what is queued has its deadline.
                m_accepting = false;
            }
            if (ending && m_w->paused) {
                // Paused for lack of disk space, the record writes nothing more: the queued blocks become holes.
                m_queue.clear();
                m_queue_bytes = 0;
            }
            if (ending && m_deadline == Clock::time_point{}) m_deadline = Clock::now() + STOP_DEADLINE;
            if (draining && !m_drain_seen) {
                m_drain_seen = true;
                m_state_cv.notify_all();
            }
        }
        if (ending) Unregister();
        if (!items.empty() && !run([&] { return ApplyItems(items); })) return;
        {
            std::deque<FailedRead> confirms;
            {
                LOCK(m_mutex);
                confirms.swap(m_confirms);
            }
            if (!confirms.empty() && !run([&] {
                    for (const FailedRead& confirm : confirms) Confirm(confirm);
                    return true;
                })) {
                return;
            }
        }
        if (ending) {
            {
                LOCK(m_mutex);
                // Blocks queued after the last look are written too, while the deadline lasts.
                if (!m_queue.empty()) continue;
            }
            // Paused for lack of disk space, it does not write the last batch either: the batches written describe
            // the record, and what it found of the uncovered heights since is found again at the next start.
            if (!m_w->paused && !run([this] { return Finish(true); })) return;
            {
                LOCK(m_mutex);
                if (m_stopping) return; // stop() closes the database
            }
            CloseDatabase();
            {
                LOCK(m_mutex);
                m_draining = false;
                m_drain_seen = false;
                m_deadline = Clock::time_point{};
                m_queue_bytes = 0;
                if (!rebuild) SetState(State::OFF);
            }
            LogStates();
            SendChanges(true);
            // Switched off: the end of WorkerMain acts on what was asked meanwhile.
            if (!rebuild) return;
            // The rebuild is made now; from here on a failure is the new record's.
            rebuild = false;
            if (!Open(/*wipe=*/true)) return;
            if (!run([this] { return WriteFirstBatch(); })) return;
            {
                LOCK(m_mutex);
                // Built again, so the record is on: a switch on or a rebuild asked meanwhile is done, and a switch
                // off is made now.
                m_ending = false;
                m_rebuild_requested = false;
                if (m_switch_pending == Pending::OFF) m_off_requested = true;
                m_switch_pending = Pending::NONE;
            }
            continue;
        }
        bool worked = !items.empty();
        // The upkeep, unless the node is shutting down: the coins of the newest blocks, the older blocks, the size
        // limit and the disk guard (Maintain). The coins are looked up only when no block of the node was written in
        // this round, as before.
        if (!draining && !run([&] { worked = Maintain(items.empty()) || worked; return true; })) return;
        SendChanges(false);
        if (worked) continue;
        const Clock::time_point now = Clock::now();
        WAIT_LOCK(m_mutex, lock);
        const auto ready = [&]() EXCLUSIVE_LOCKS_REQUIRED(m_mutex) {
            return (!m_queue.empty() && !m_w->paused) || !m_confirms.empty() || m_stopping || m_off_requested ||
                   m_rebuild_requested || m_crashed || m_state == State::FAILED || (m_draining && !m_drain_seen) ||
                   m_cap_changed;
        };
        if (ready()) continue;
        // A test's hold and backfill gate are looked at often, so that the worker stops or goes on soon after the
        // test changes them. Otherwise, since nothing wakes the worker when the record's owners let go of it, it
        // looks now and then.
        const bool test_poll = m_hooks.hold || m_hooks.backfill_gate;
        Clock::time_point wake = now + (test_poll ? std::chrono::milliseconds{10} : OWNER_CHECK_INTERVAL);
        if (m_change.kinds != 0) wake = std::min(wake, m_last_notify + NOTIFY_INTERVAL);
        if (!draining) {
            // The pause after a long hold of cs_main skipped work that needs it; the next measurement; the sync owed.
            if (m_w->next_cs_main > now) wake = std::min(wake, m_w->next_cs_main);
            wake = std::min(wake, std::max(m_w->next_measure, now));
            if (m_w->sync_owed) wake = std::min(wake, std::max(m_w->last_sync + PRUNED_SYNC_INTERVAL, now));
        }
        m_work_cv.wait_until(lock, wake);
    }
}

bool Record::WriteFirstBatch()
{
    WorkerState& w = *m_w;
    if (!w.is_new && !w.cut_at_start) return true;
    Batch batch(*w.db, BatchInfo::Kind::FIRST);
    if (w.is_new) {
        RecordMeta meta;
        meta.genesis_hash = Params().GenesisBlock().GetHash();
        meta.created_time = GetTime();
        meta.created_by = FormatFullVersion().substr(0, MAX_CREATED_BY_SIZE);
        batch.batch.Write(uint8_t{prefix::META}, meta);
        w.meta = meta;
        batch.batch.Write(uint8_t{prefix::END}, NoValue());
    }
    batch.coverage_changed = true;
    batch.stats_changed = true;
    if (!WriteBatch(batch)) return false;
    if (w.is_new) {
        LOCK(m_mutex);
        m_db = w.db;
    }
    w.is_new = false;
    w.cut_at_start = false;
    return true;
}

bool Record::ApplyItems(std::deque<std::unique_ptr<Item>>& items)
{
    WorkerState& w = *m_w;
    std::unique_ptr<Batch> batch;
    // The queued bytes of the items in `batch`, which leave the queue's count once it is written.
    size_t batch_bytes = 0;
    const auto flush = [&]() -> bool {
        if (!batch) return true;
        std::unique_ptr<Batch> done = std::move(batch);
        if (done->items > 0 && !WriteBatch(*done)) return false;
        LOCK(m_mutex);
        m_queue_bytes -= std::min(m_queue_bytes, batch_bytes);
        batch_bytes = 0;
        return true;
    };
    while (!items.empty()) {
        {
            LOCK(m_mutex);
            if (m_deadline != Clock::time_point{} && Clock::now() >= m_deadline) {
                // Past the deadline of a stop: the blocks left are not written, and become holes.
                items.clear();
                m_queue.clear();
                m_queue_bytes = 0;
                break;
            }
        }
        Item& item = *items.front();
        const int32_t height = item.index->nHeight;
        const bool with_rows = item.kind == Item::Kind::CONNECT && item.rows;
        if (batch && (with_rows || batch->rows || batch->touched.count(height) || batch->items >= MAX_JOINED_ITEMS)) {
            if (!flush()) return false;
        }
        if (!batch) batch = std::make_unique<Batch>(*w.db, BatchInfo::Kind::ITEMS);
        Batch& b = *batch;
        Reader reader(*this, w.db);
        if (item.kind == Item::Kind::CONNECT && height < w.floor) {
            // Below the floor (a reindex, or a reorganisation deeper than the floor): the height was removed for the
            // size limit and stays so. The block moves the tip and writes nothing; rows the height still holds (a
            // trim's erasing that a crash cut short) go, which no reader sees.
            BlockMeta old;
            if (reader.Point(HeightKey(prefix::BLOCK, height), old)) EraseHeight(b, height, old);
            MoveTip(b, item.index);
        } else if (item.kind == Item::Kind::CONNECT) {
            const int32_t old_tip = w.TipHeight();
            // The replace rule: what the height held before goes first, unless it holds this very block (a reindex
            // connects every block again): then its rows, transaction records and pending mark are this block's,
            // and the height is covered as it is, without writing them again; only the locations of its
            // transactions are looked at (KeepLocations).
            BlockMeta old;
            const bool held = reader.Point(HeightKey(prefix::BLOCK, height), old);
            const bool same = held && old.hash == item.index->GetBlockHash();
            if (held && !same) EraseHeight(b, height, old);
            // The tip move rule; the height the block itself takes is covered again below.
            MoveTip(b, item.index);
            if (item.rows) {
                if (same) {
                    KeepLocations(b, height, *item.rows);
                } else {
                    WriteBlockRows(b, height, *item.rows);
                }
                b.new_rows += uint32_t(item.rows->rows.size());
                b.touched.insert(height);
            }
            Cover(b, height);
            // Heights covered above the old tip that the new tip makes visible.
            for (const HeightRange& range : w.coverage.Ranges()) {
                if (range.hi <= old_tip) continue;
                if (range.lo > height) break;
                Extend(b.added, std::max({range.lo, old_tip + 1, w.floor}), std::min(range.hi, height));
            }
            Extend(b.added, height, height);
            b.connected.emplace_back(height, item.rows ? uint32_t(item.rows->rows.size()) : 0U);
        } else if (item.kind == Item::Kind::DISCONNECT) {
            BlockMeta old;
            if (reader.Point(HeightKey(prefix::BLOCK, height), old) && old.hash == item.index->GetBlockHash()) {
                EraseHeight(b, height, old);
            }
            Uncover(b, {height, height});
            MoveTip(b, item.index->pprev);
        } else {
            // A block left out of the queue: its height is a hole.
            MoveTip(b, item.index);
        }
        b.live = true;
        ++b.items;
        batch_bytes += item.bytes;
        items.pop_front();
        if (with_rows && !flush()) return false;
    }
    return flush();
}

void Record::WriteBlockRows(Batch& batch, int32_t height, const BlockRows& rows)
{
    WorkerState& w = *m_w;
    uint64_t others = 0;
    uint64_t script_bytes = 0;
    for (size_t i = 0; i < rows.rows.size(); ++i) {
        const RowKey key{height, uint32_t(i)};
        const Row& row = rows.rows[i];
        batch.batch.Write(RowDbKey(key), row);
        others += StoredSize(RowDbKey(key), row);
        script_bytes += row.script_size;
        const std::vector<unsigned char>& script = rows.long_scripts[i];
        for (uint32_t k = 0; k < PieceCount(script.size()); ++k) {
            const Span<const unsigned char> piece = PieceOf(script, k);
            ScriptPiece value;
            value.bytes.assign(piece.begin(), piece.end());
            batch.batch.Write(PieceDbKey(key, k), value);
            others += StoredSize(PieceDbKey(key, k), value);
        }
    }
    for (const auto& tx : rows.txs) {
        const TxLocation location{height, tx.first};
        batch.batch.Write(TxDbKey({height, tx.first}), tx.second);
        batch.batch.Write(TxidDbKey(tx.second.txid), location);
        others += StoredSize(TxDbKey({height, tx.first}), tx.second) + StoredSize(TxidDbKey(tx.second.txid), location);
    }
    batch.batch.Write(HeightKey(prefix::PROOF, height), rows.proof);
    others += StoredSize(HeightKey(prefix::PROOF, height), rows.proof);
    if (rows.pending) {
        batch.batch.Write(HeightKey(prefix::PENDING, height), NoValue());
        others += StoredSize(HeightKey(prefix::PENDING, height), NoValue());
        w.pending.insert(height);
    }
    BlockMeta meta;
    meta.hash = rows.hash;
    meta.time = rows.time;
    meta.ntx = rows.ntx;
    meta.nrows = uint32_t(rows.rows.size());
    SetLogicalBytes(meta, others);
    batch.batch.Write(HeightKey(prefix::BLOCK, height), meta);
    w.stats.rows += rows.rows.size();
    w.stats.txs += rows.txs.size();
    w.stats.blocks += 1;
    w.stats.script_bytes += script_bytes;
    w.stats.logical_bytes += meta.logical_bytes;
    batch.stats_changed = true;
    batch.rows = true;
    batch.written.emplace_back(height, rows.hash);
}

void Record::MoveTip(Batch& batch, const CBlockIndex* to)
{
    WorkerState& w = *m_w;
    const CBlockIndex* fork = CommonAncestor(w.tip, to);
    const int32_t fork_height = fork ? fork->nHeight : -1;
    // Every covered height above the fork leaves coverage, up to the higher tip: what the old branch held there does
    // not hold for the new one, also at the height of a connected block, which writes it again and covers it, even
    // when it held no rows; and heights above the new tip stop being visible.
    if (fork_height < std::numeric_limits<int32_t>::max()) {
        Uncover(batch, {fork_height + 1, std::max(to ? to->nHeight : -1, w.TipHeight())});
    }
    w.tip = to;
    // What the backfill found above the fork in this run described the blocks of the old branch: those heights are
    // looked at again. (The stored list of unreadable heights only says what to try again at the next start, when
    // every uncovered height is read again anyway; it loses a height when the height is covered.) The uncovered
    // heights up to the new tip join the run below them, which is read again from its top, so that a run never holds
    // heights not read yet above heights found pruned (see MAX_GAP_RANGES).
    if (fork_height < std::numeric_limits<int32_t>::max()) {
        w.unreadable_now.RemoveAbove(fork_height);
        w.pruned.RemoveAbove(fork_height);
        w.skipped.RemoveAbove(fork_height);
        w.undo_failed.erase(w.undo_failed.upper_bound(fork_height), w.undo_failed.end());
        if (w.walk && *w.walk > fork_height) w.walk.reset();
    }
    if (to) ResetRun(to->nHeight);
}

void Record::Uncover(Batch& batch, HeightRange range)
{
    WorkerState& w = *m_w;
    range.lo = std::max(range.lo, 0);
    if (range.lo > range.hi) return;
    bool covered = false;
    for (const HeightRange& r : w.coverage.Ranges()) {
        if (r.hi < range.lo) continue;
        if (r.lo > range.hi) break;
        covered = true;
        Extend(batch.removed, std::max({r.lo, range.lo, w.floor}), std::min({r.hi, range.hi, w.TipHeight()}));
    }
    if (!covered) return;
    w.coverage.Remove(range);
    batch.info.uncovers = true;
    batch.coverage_changed = true;
}

void Record::Cover(Batch& batch, int32_t height)
{
    WorkerState& w = *m_w;
    w.coverage.Add({height, height});
    batch.coverage_changed = true;
    while (w.coverage.RangeCount() > MAX_COVERAGE_RANGES) {
        // The list of covered ranges is full and a block of the node starts a range of its own: the smallest other
        // range leaves coverage, and the run of uncovered heights it joins is skipped in this run (tried again at
        // the next start), so that the backfill does not read it again only to push out another range. (The backfill
        // itself never starts a range when the list is full; WriteOlderBlocks.) The rows of that range stay stored,
        // invisible, and are not erased as stale: the next start covers them again when it reads those heights.
        const std::vector<HeightRange>& ranges = w.coverage.Ranges();
        const HeightRange* smallest = nullptr;
        for (const HeightRange& r : ranges) {
            if (r.lo <= height && height <= r.hi) continue;
            if (!smallest || int64_t{r.hi} - r.lo < int64_t{smallest->hi} - smallest->lo) smallest = &r;
        }
        if (!smallest) break;
        const HeightRange gone = *smallest;
        Uncover(batch, gone);
        const HeightRange run = RunAround(gone.lo);
        batch.uncovered_for_limit += uint64_t(int64_t{run.hi} - run.lo + 1);
        SkipRun(gone.lo);
    }
}

void Record::KeepLocations(Batch& batch, int32_t height, const BlockRows& rows)
{
    // The rows a height holds stay its block's, but the location of one of its transactions may be gone or name
    // another height: the transaction was also in a block of another branch, written there while this height was
    // not covered, and erased with that block (EraseHeight erases a location that names its own height). Without
    // the location findTransaction would not find a transaction a snapshot shows. The location's bytes are counted
    // in this height's block entry already.
    WorkerState& w = *m_w;
    Reader reader(*this, w.db);
    for (const auto& tx : rows.txs) {
        TxLocation location;
        if (reader.Point(TxidDbKey(tx.second.txid), location) && location.height == height && location.txpos == tx.first) continue;
        batch.batch.Write(TxidDbKey(tx.second.txid), TxLocation{height, tx.first});
    }
}

void Record::EraseHeight(Batch& batch, int32_t height, const BlockMeta& meta)
{
    WorkerState& w = *m_w;
    Reader reader(*this, w.db);
    uint64_t txs = 0;
    uint64_t script_bytes = 0;
    // The rows: as many as the block entry counts, or the scan passed over a part of the database it could not read.
    uint32_t n = 0;
    for (reader.Seek(KeyBytes(RowDbKey({height, 0}))); reader.Prefix() == prefix::ROW; reader.Next()) {
        RowDbKey key;
        reader.KeyAs(key);
        if (key.key.height != height) break;
        ++n;
        Row row;
        reader.Value(row);
        script_bytes += row.script_size;
        batch.batch.Erase(RawBytes{reader.Key()});
        if (!row.IsFirst()) continue;
        ++txs;
        // The location of the transaction goes only when it points here: the transaction may have moved.
        TxLocation location;
        if (reader.Point(TxidDbKey(row.brief.txid), location) && location.height == height && location.txpos == row.txpos) {
            batch.batch.Erase(TxidDbKey(row.brief.txid));
        }
    }
    if (n != meta.nrows) throw ReadError();
    for (reader.Seek(KeyBytes(PieceDbKey({height, 0}, 0))); reader.Prefix() == prefix::PIECE; reader.Next()) {
        PieceDbKey key;
        reader.KeyAs(key);
        if (key.key.height != height) break;
        batch.batch.Erase(RawBytes{reader.Key()});
    }
    for (reader.Seek(KeyBytes(TxDbKey({height, 0}))); reader.Prefix() == prefix::TX; reader.Next()) {
        TxDbKey key;
        reader.KeyAs(key);
        if (key.key.height != height) break;
        batch.batch.Erase(RawBytes{reader.Key()});
    }
    for (reader.Seek(KeyBytes(SpentDbKey({height, 0}, 0))); reader.Prefix() == prefix::SPENT; reader.Next()) {
        SpentDbKey key;
        reader.KeyAs(key);
        if (key.tx.height != height) break;
        batch.batch.Erase(RawBytes{reader.Key()});
    }
    batch.batch.Erase(HeightKey(prefix::PROOF, height));
    batch.batch.Erase(HeightKey(prefix::PENDING, height));
    batch.batch.Erase(HeightKey(prefix::BLOCK, height));
    w.pending.erase(height);
    w.stats.rows -= std::min<uint64_t>(w.stats.rows, meta.nrows);
    w.stats.txs -= std::min(w.stats.txs, txs);
    w.stats.blocks -= std::min<uint64_t>(w.stats.blocks, 1);
    w.stats.script_bytes -= std::min(w.stats.script_bytes, script_bytes);
    w.stats.logical_bytes -= std::min(w.stats.logical_bytes, meta.logical_bytes);
    batch.stats_changed = true;
    // The removal counter rises for rows that the published snapshot shows; rows below its floor or at heights it
    // does not cover no snapshot with the current counter value shows, so erasing them does not raise it
    // (getRemovals).
    if (getVisibility()->IsVisible(height)) {
        batch.info.erases = true;
    } else {
        batch.info.erases_hidden = true;
    }
    batch.touched.insert(height);
    if (w.IsVisible(height)) Extend(batch.removed, height, height);
}

bool Record::ResolvePending()
{
    WorkerState& w = *m_w;
    int32_t height = -1;
    for (auto it = w.pending.rbegin(); it != w.pending.rend(); ++it) {
        const auto failed = w.undo_failed.find(*it);
        if (w.IsVisible(*it) && (failed == w.undo_failed.end() || Clock::now() >= failed->second)) {
            height = *it;
            break;
        }
    }
    if (height < 0) return false;
    const CBlockIndex* index = w.tip->GetAncestor(height);
    if (!index) {
        Fail(FailReason::INTERNAL);
        return false;
    }
    CBlockUndo undo;
    bool undo_kept = false;
    bool undo_read = false;
    // A hold of cs_main for one block's undo data, which is about a tenth of the block's size: a few milliseconds.
    WithCsMain(w.next_cs_main, m_hooks.cs_main_slice, [&]() EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
        undo_kept = index->nStatus & BLOCK_HAVE_UNDO;
        if (undo_kept) undo_read = ReadUndo(undo, index);
        if (m_hooks.in_cs_main) m_hooks.in_cs_main();
    });
    if (undo_kept && !undo_read) return UndoUnreadable(height);
    // Undo data the node deleted (pruning) makes the coins not available for good.
    w.undo_failed.erase(height);
    return ResolveHeight(height, undo_read ? &undo : nullptr);
}

bool Record::UndoUnreadable(int32_t height)
{
    // The node has the undo data and it could not be read: an error of the disk as much as damage. The height keeps
    // its mark and is tried once more after UNDO_RETRY_DELAY; when that fails too, its coins are taken as not
    // available, as for undo data the node deleted, so that its rows are final and a reader that follows the rows
    // in order does not wait for them for good. (A start before the second try tries again; a final row stays
    // final, as its mark is gone.)
    WorkerState& w = *m_w;
    const bool second = w.undo_failed.count(height);
    Log(LogEvent::UNDO_UNREADABLE, height, second ? 2 : 1);
    if (!second) {
        w.undo_failed.emplace(height, Clock::now() + m_hooks.undo_retry_delay);
        return true;
    }
    w.undo_failed.erase(height);
    return ResolveHeight(height, nullptr);
}

bool Record::ResolveHeight(int32_t height, const CBlockUndo* undo)
{
    WorkerState& w = *m_w;
    const CBlockIndex* index = w.tip->GetAncestor(height);
    Reader reader(*this, w.db);
    Batch batch(*w.db, BatchInfo::Kind::PENDING);
    BlockMeta meta;
    if (!reader.Point(HeightKey(prefix::BLOCK, height), meta)) {
        // A mark without rows: nothing to look up.
        batch.batch.Erase(HeightKey(prefix::PENDING, height));
        w.pending.erase(height);
        return WriteBatch(batch);
    }
    if (!index || meta.hash != index->GetBlockHash()) {
        // A covered height holds the rows of the record's tip's ancestor; anything else is a fault of the record.
        Fail(FailReason::INTERNAL);
        return false;
    }
    const uint64_t old_meta_size = StoredSize(HeightKey(prefix::BLOCK, height), meta);
    int64_t delta = -int64_t(StoredSize(HeightKey(prefix::PENDING, height), NoValue()));
    std::vector<std::pair<TxKey, TxRecord>> records;
    std::unique_ptr<Batch> scripts;
    for (reader.Seek(KeyBytes(TxDbKey({height, 0}))); reader.Prefix() == prefix::TX; reader.Next()) {
        TxDbKey key;
        reader.KeyAs(key);
        if (key.key.height != height) break;
        records.emplace_back(key.key, TxRecord());
        reader.Value(records.back().second);
    }
    for (auto& entry : records) {
        TxRecord& record = entry.second;
        if (!std::any_of(record.vin.begin(), record.vin.end(), [](const TxInRecord& in) { return in.spent_state == SpentState::PENDING; })) continue;
        uint32_t first_n = std::numeric_limits<uint32_t>::max();
        for (const TxOutRecord& o : record.vout) {
            if (o.kind == TxOutRecord::Kind::ROW) first_n = std::min(first_n, o.row_n);
        }
        Row first;
        const RowKey first_key{height, first_n};
        if (!reader.Point(RowDbKey(first_key), first) || !first.IsFirst() || first.txpos != entry.first.txpos) {
            throw ReadError();
        }
        const std::vector<Coin>* coins = nullptr;
        if (undo && entry.first.txpos >= 1 && entry.first.txpos - 1 < undo->vtxundo.size()) {
            coins = &undo->vtxundo[entry.first.txpos - 1].vprevout;
        }
        delta -= int64_t(StoredSize(TxDbKey(entry.first), record) + StoredSize(RowDbKey(first_key), first));
        std::vector<bool> resolving(record.vin.size());
        for (size_t i = 0; i < record.vin.size(); ++i) resolving[i] = record.vin[i].spent_state == SpentState::PENDING;
        ResolveSpentCoins(record, first.brief, coins);
        // The scripts the record does not hold go under their own keys, in batches written before the one that holds
        // the record: until that one is written the height stays pending, and they are written again.
        for (uint32_t i = 0; i < record.vin.size(); ++i) {
            if (!resolving[i] || record.vin[i].script_apart == 0) continue;
            SpentScript value;
            value.script = (*coins)[i].out.scriptPubKey;
            const SpentDbKey key(entry.first, i);
            delta += int64_t(StoredSize(key, value));
            if (!scripts) scripts = std::make_unique<Batch>(*w.db, BatchInfo::Kind::PENDING);
            scripts->batch.Write(key, value);
            if (scripts->batch.SizeEstimate() >= SPENT_BATCH_BYTES) {
                if (!WriteBatch(*scripts)) return false;
                scripts.reset();
            }
        }
        delta += int64_t(StoredSize(TxDbKey(entry.first), record) + StoredSize(RowDbKey(first_key), first));
        batch.batch.Write(TxDbKey(entry.first), record);
        batch.batch.Write(RowDbKey(first_key), first);
    }
    if (scripts && !WriteBatch(*scripts)) return false;
    // A step that ended before its last batch can have left scripts that no record refers to now (when this block's
    // undo data went meanwhile): they go, uncounted as they were.
    std::set<std::pair<uint32_t, uint32_t>> referenced;
    for (const auto& entry : records) {
        for (uint32_t i = 0; i < entry.second.vin.size(); ++i) {
            if (entry.second.vin[i].script_apart > 0) referenced.emplace(entry.first.txpos, i);
        }
    }
    Reader scan(*this, w.db);
    for (scan.Seek(KeyBytes(SpentDbKey({height, 0}, 0))); scan.Prefix() == prefix::SPENT; scan.Next()) {
        SpentDbKey key;
        scan.KeyAs(key);
        if (key.tx.height != height) break;
        if (!referenced.count({key.tx.txpos, key.n})) batch.batch.Erase(RawBytes{scan.Key()});
    }
    batch.batch.Erase(HeightKey(prefix::PENDING, height));
    const uint64_t old_logical = meta.logical_bytes;
    SetLogicalBytes(meta, uint64_t(int64_t(old_logical - old_meta_size) + delta));
    batch.batch.Write(HeightKey(prefix::BLOCK, height), meta);
    w.stats.logical_bytes = w.stats.logical_bytes - std::min(w.stats.logical_bytes, old_logical) + meta.logical_bytes;
    batch.stats_changed = true;
    Extend(batch.updated, height, height);
    w.pending.erase(height);
    return WriteBatch(batch);
}

bool Record::WriteBatch(Batch& batch)
{
    WorkerState& w = *m_w;
    if (batch.coverage_changed) {
        StoredCoverage stored;
        stored.ranges = w.coverage.Ranges();
        stored.floor = w.floor;
        // The heights that could not be read and are still not covered. Covering a height inside a stored range
        // splits it, so the list can pass MAX_UNREADABLE_RANGES, which the format refuses: the highest ranges are
        // forgotten then. The list only says what to try again, and the next start reads every uncovered height
        // again anyway.
        if (!w.unreadable.Empty()) {
            for (const HeightRange& range : w.coverage.Ranges()) w.unreadable.Remove(range);
            while (w.unreadable.RangeCount() > MAX_UNREADABLE_RANGES) {
                const HeightRange last = w.unreadable.Ranges().back();
                w.unreadable.Remove(last);
            }
        }
        stored.unreadable = w.unreadable.Ranges();
        batch.batch.Write(uint8_t{prefix::COVERAGE}, stored);
    }
    if (batch.stats_changed) batch.batch.Write(uint8_t{prefix::STATS}, w.stats);
    if (batch.live && w.tip) batch.batch.Write(uint8_t{prefix::TIP}, LocatorOf(w.tip));
    // Raised before the batch reaches the database, so that a reader who reads its data sees the new value.
    batch.info.removals = (batch.info.erases || batch.info.uncovers) ? ++m_removals : m_removals.load();
    batch.info.coverage = w.coverage;
    batch.info.floor = w.floor;
    batch.info.tip = w.tip;
    batch.info.bytes = batch.batch.SizeEstimate();
    batch.info.logical_bytes = w.stats.logical_bytes;
    batch.info.older_rows = batch.backfill_rows;
    const Clock::time_point now = Clock::now();
    batch.info.sync = batch.info.kind == BatchInfo::Kind::LAST || now - w.last_sync >= SYNC_INTERVAL;
    if (m_pruned && (batch.backfill_rows || w.sync_owed || batch.info.kind == BatchInfo::Kind::SYNC)) {
        // On a node that prunes, an older block's rows may be all that is left of it: they are synced, at most once
        // a second, so that many blocks with rows do not cost a sync each (PRUNED_SYNC_INTERVAL).
        if (now - w.last_sync >= PRUNED_SYNC_INTERVAL) {
            batch.info.sync = true;
        } else if (batch.backfill_rows) {
            w.sync_owed = true;
        }
    }
    if (m_hooks.before_write) m_hooks.before_write(batch.info);
    w.db->WriteBatch(batch.batch, batch.info.sync);
    if (batch.info.sync) {
        w.last_sync = now;
        w.sync_owed = false;
    }
    w.written_since_measure += batch.info.bytes;
    Publish(&batch);
    if (batch.uncovered_for_limit > 0) Log(LogEvent::COVERAGE_FULL, int64_t(MAX_COVERAGE_RANGES), int64_t(batch.uncovered_for_limit));
    const int64_t micros = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - batch.begun).count();
    for (const auto& block : batch.connected) Log(LogEvent::BLOCK, block.first, block.second, micros);
    for (const auto& block : batch.backfilled) Log(LogEvent::OLDER_BLOCK, block.first, block.second, micros);
    if (m_hooks.after_write) m_hooks.after_write(batch.info);
    if (!batch.written.empty()) ReportWritten(batch.written);
    return true;
}

void Record::ReportWritten(const std::vector<std::pair<int32_t, uint256>>& written)
{
    // The hand-over to the list of unconfirmed outputs: only now, after the snapshot that shows these blocks' rows was
    // published (WriteBatch), may the list let their transactions go as CONFIRMED; so a reader that takes the list's
    // snapshot before the record's finds each transaction in one of them (interfaces/opreturn.h, "The two lists as
    // one"). The snapshot is looked at again, so that a height it does not show is never reported.
    const VisibilityRef v = getVisibility();
    std::vector<std::pair<int32_t, uint256>> shown;
    for (const auto& block : written) {
        if (v->IsVisible(block.first)) shown.push_back(block);
    }
    if (!shown.empty()) m_list->BlocksWritten(shown);
}

bool Record::Finish(bool sync)
{
    WorkerState& w = *m_w;
    Batch batch(*w.db, sync ? BatchInfo::Kind::LAST : BatchInfo::Kind::ITEMS);
    batch.coverage_changed = true;
    batch.stats_changed = true;
    batch.live = w.LocatorFitsTip();
    return WriteBatch(batch);
}

void Record::Publish(Batch* batch)
{
    WorkerState& w = *m_w;
    auto visibility = std::make_shared<Visibility>();
    visibility->coverage = std::make_shared<const std::vector<HeightRange>>(w.coverage.Ranges());
    const int32_t tip = w.TipHeight();
    auto gaps = std::make_shared<std::vector<GapRange>>(MakeGaps(w.coverage, w.unreadable_now, w.skipped, w.pruned, w.Window()));
    if (gaps->size() > MAX_GAP_RANGES) {
        // The worker keeps the reasons so that this cannot happen (MAX_GAP_RANGES says how). Should it happen all
        // the same, the bound holds: every run of uncovered heights in the window is skipped for this run as a
        // whole, which leaves one range per run and two more per range of unreadable heights; the backfill does not
        // walk them again, and they are tried again at the next start.
        Log(LogEvent::GAPS_RESET, int64_t(gaps->size()));
        const HeightRange window = w.Window();
        int64_t lo = window.lo;
        for (const HeightRange& range : w.coverage.Ranges()) {
            if (range.hi < window.lo) continue;
            if (range.lo > window.hi) break;
            if (range.lo > lo) SkipRun(int32_t(lo));
            lo = int64_t{range.hi} + 1;
        }
        if (lo <= window.hi) SkipRun(int32_t(lo));
        w.walk.reset();
        *gaps = MakeGaps(w.coverage, w.unreadable_now, w.skipped, w.pruned, w.Window());
    }
    int32_t backfill_height = -1;
    for (auto it = gaps->rbegin(); it != gaps->rend(); ++it) {
        if (it->reason == GapReason::PENDING) {
            backfill_height = it->hi;
            break;
        }
    }
    w.has_pending = backfill_height >= 0;
    visibility->gaps = gaps;
    visibility->floor = w.floor;
    visibility->live_tip = tip;
    if (w.tip) visibility->live_tip_hash = w.tip->GetBlockHash();
    visibility->removals = m_removals.load();
    int32_t oldest = -1;
    int64_t oldest_time = 0;
    for (const HeightRange& range : w.coverage.Ranges()) {
        if (range.hi < std::max(w.floor, 0)) continue;
        const int32_t lo = std::max(range.lo, std::max(w.floor, 0));
        if (lo <= tip) {
            oldest = lo;
            if (const CBlockIndex* index = w.tip->GetAncestor(lo)) oldest_time = index->GetBlockTime();
        }
        break;
    }
    {
        LOCK(m_mutex);
        visibility->generation = ++m_generation;
        m_visibility = visibility;
        m_tip_index = w.tip;
        m_status.live_tip = tip;
        m_status.live_tip_hash = visibility->live_tip_hash;
        m_status.floor = w.floor;
        m_status.coverage = visibility->coverage;
        m_status.backfill_height = backfill_height;
        m_status.oldest_visible = oldest;
        m_status.oldest_visible_time = oldest_time;
        m_status.rows = w.stats.rows;
        m_status.txs = w.stats.txs;
        m_status.blocks = w.stats.blocks;
        m_status.generation = visibility->generation;
        // A record paused for lack of disk space stays paused until the disk has room (Pause).
        if (m_state == State::OPENING || m_state == State::RUNNING || m_state == State::BACKFILLING) {
            SetState(w.has_pending ? State::BACKFILLING : State::RUNNING);
        }
        m_change.kinds |= RecordChange::STATUS;
        if (batch) {
            if (batch->added.lo <= batch->added.hi) {
                m_change.kinds |= RecordChange::ROWS_ADDED;
                Extend(m_change.added, batch->added.lo, batch->added.hi);
            }
            if (batch->removed.lo <= batch->removed.hi) {
                m_change.kinds |= RecordChange::ROWS_REMOVED;
                Extend(m_change.removed, batch->removed.lo, batch->removed.hi);
            }
            if (batch->updated.lo <= batch->updated.hi) {
                m_change.kinds |= RecordChange::ROWS_UPDATED;
                Extend(m_change.updated, batch->updated.lo, batch->updated.hi);
            }
            m_change.new_rows += batch->new_rows;
        }
    }
    LogStates();
    m_tip_cv.notify_all();
    if (m_hooks.published) m_hooks.published(visibility);
}

void Record::SendChanges(bool now)
{
    LogStates();
    RecordChange change;
    {
        LOCK(m_mutex);
        if (m_change.kinds == 0) return;
        const Clock::time_point time = Clock::now();
        if (!now && time < m_last_notify + NOTIFY_INTERVAL) return;
        change = m_change;
        change.generation = m_generation;
        m_change = RecordChange();
        m_last_notify = time;
    }
    m_signals->changed(change);
}

void Record::CloseDatabase()
{
    std::shared_ptr<CDBWrapper> db;
    {
        WAIT_LOCK(m_mutex, lock);
        // Raised before the database is taken away: a reader that takes the old snapshot while the reads in progress
        // end reads nothing, and its check of the counter tells it so.
        const uint64_t removals = ++m_removals;
        db = std::move(m_db);
        m_db.reset();
        // Reads in progress end first; new ones find no database.
        m_state_cv.wait(lock, [&]() EXCLUSIVE_LOCKS_REQUIRED(m_mutex) { return m_readers == 0; });
        m_visibility = EmptyVisibility(++m_generation, removals);
        m_tip_index = nullptr;
        m_status.live_tip = -1;
        m_status.live_tip_hash.SetNull();
        m_status.floor = -1;
        m_status.coverage = m_visibility->coverage;
        m_status.backfill_height = -1;
        m_status.oldest_visible = -1;
        m_status.oldest_visible_time = 0;
        m_status.generation = m_generation;
    }
    m_w.reset();
    db.reset();
}

void Record::flush()
{
    {
        WAIT_LOCK(m_mutex, lock);
        if (m_worker_running) {
            m_draining = true;
            m_drain_seen = false;
            m_work_cv.notify_all();
            m_state_cv.wait_for(lock, FLUSH_WAIT, [&]() EXCLUSIVE_LOCKS_REQUIRED(m_mutex) { return m_drain_seen || !m_worker_running; });
        }
    }
    // The node shuts down (init calls flush() first in Shutdown()): the list of unconfirmed outputs stops now, since
    // Shutdown() resets the coins views its look-ups read before it calls stop().
    m_list->Stop();
}

void Record::stop()
{
    // Not from a listener that the list of unconfirmed outputs calls: its thread cannot wait for itself.
    if (m_list->OnThread()) return;
    {
        LOCK(m_mutex);
        // Not from a listener that the worker calls: the worker cannot wait for its own end.
        if (m_worker.get_id() == std::this_thread::get_id()) return;
        if (m_state == State::STOPPED) return;
        m_stopping = true;
        m_accepting = false;
        if (m_deadline == Clock::time_point{}) m_deadline = Clock::now() + STOP_DEADLINE;
        if (m_state != State::FAILED && m_state != State::OFF) SetState(State::STOPPING);
    }
    LogStates();
    Unregister();
    DisconnectNodeState();
    if (m_hooks.hold) m_hooks.hold->Open();
    m_work_cv.notify_all();
    SendChanges(true);
    std::thread worker;
    {
        LOCK(m_mutex);
        worker = std::move(m_worker);
    }
    if (worker.joinable()) worker.join();
    CloseDatabase();
    {
        LOCK(m_mutex);
        SetState(State::STOPPED);
        // No block index entry is used after this: the node may free them. Nor is its mempool.
        m_node_tip = nullptr;
        m_node_mempool = nullptr;
        m_queue.clear();
        m_queue_bytes = 0;
    }
    LogStates();
    m_tip_cv.notify_all();
    SendChanges(true);
    // Then the list of unconfirmed outputs: from here on it touches no object of the node either.
    m_list->Stop();
}

void Record::start(CTxMemPool* mempool)
{
    const CBlockIndex* tip;
    const CBlockIndex* header;
    // The node is asked about its initial download only once its import is over (ImportOver). Until then the record
    // goes on taking the download to go on, or what a notification of the node has told it, and the worker asks later
    // (Maintain).
    const bool ask = ImportOver(mempool);
    bool initial_download = true;
    {
        LOCK(cs_main);
        tip = ::ChainActive().Tip();
        header = pindexBestHeader;
        if (ask) initial_download = ::ChainstateActive().IsInitialBlockDownload();
    }
    {
        LOCK(m_mutex);
        m_node_known = true;
        m_node_mempool = mempool;
        m_node_tip = tip;
        if (tip) {
            m_node_tip_height = tip->nHeight;
            m_node_tip_time = tip->GetBlockTime();
            m_node_tip_hash = tip->GetBlockHash();
        }
        if (ask) m_initial_download = initial_download;
        if (header) {
            m_header_tip = header->nHeight;
            m_header_tip_time = header->GetBlockTime();
        }
        m_change.kinds |= RecordChange::STATUS;
    }
    m_tip_cv.notify_all();
    m_list->Start(mempool);
}

void Record::setStartOptions(const Options& options)
{
    LOCK(m_mutex);
    if (m_options_fixed || m_stopping) return;
    m_options = options;
    m_start_options_given = true;
    m_status.explicit_options = options.explicit_options;
    m_cap = options.max_size_bytes;
    m_status.cap_bytes = m_cap;
}

bool Record::HasStartOptions() const
{
    LOCK(m_mutex);
    return m_start_options_given;
}

void Record::setRecordEnabled(bool enabled)
{
    LOCK(m_mutex);
    if (m_stopping || !m_loaded) return;
    if (m_worker_running && m_ending) {
        // The worker is ending its run: the switch waits for the end, the last one asked counting.
        m_switch_pending = enabled ? Pending::ON : Pending::OFF;
        return;
    }
    if (enabled) {
        // A failed record is rebuilt, not switched on.
        m_off_requested = false;
        if (!m_worker_running && m_state == State::OFF) StartWorker(Job::OPEN);
    } else if (m_worker_running && m_state != State::FAILED) {
        m_off_requested = true;
        m_work_cv.notify_all();
    }
}

void Record::requestRebuild()
{
    LOCK(m_mutex);
    if (m_stopping || !m_loaded) return;
    if (!m_worker_running) {
        StartWorker(Job::REBUILD);
    } else {
        // Made by the running worker, or at the end of its run when it is ending one (also after a failure).
        m_rebuild_requested = true;
        m_work_cv.notify_all();
    }
}

std::unique_ptr<interfaces::Handler> Record::handleChanged(std::function<void(const RecordChange&)> fn)
{
    // An exception of a listener's is dropped, so that it never leaves the worker or a validation callback.
    return interfaces::MakeHandler(m_signals->changed.connect([fn = std::move(fn)](const RecordChange& change) {
        try {
            fn(change);
        } catch (...) {
        }
    }));
}

// The list of unconfirmed outputs: opreturn/mempoolview.h.

MempoolSnapshotRef Record::getMempoolSnapshot()
{
    return m_list->getMempoolSnapshot();
}

std::unique_ptr<interfaces::Handler> Record::requestMempoolTransaction(const uint256& txid, size_t max_row_script,
                                                                      size_t max_spent_script,
                                                                      std::function<void(bool found, TxView view)> done)
{
    return m_list->requestMempoolTransaction(txid, max_row_script, max_spent_script, std::move(done));
}

void Record::markOwn(const uint256& txid)
{
    m_list->markOwn(txid);
}

void Record::setMempoolEnabled(bool enabled)
{
    m_list->setMempoolEnabled(enabled);
}

std::unique_ptr<interfaces::Handler> Record::handleMempoolChanged(std::function<void()> fn)
{
    return m_list->handleMempoolChanged(std::move(fn));
}

bool Record::HoldsBlock(int32_t height, const uint256& hash)
{
    LOCK(m_mutex);
    if (!m_tip_index || !m_visibility->IsVisible(height)) return false;
    const CBlockIndex* index = m_tip_index->GetAncestor(height);
    return index && index->GetBlockHash() == hash;
}

RecordStatus Record::getStatus()
{
    RecordStatus status;
    {
        LOCK(m_mutex);
        status = m_status;
        status.state = m_state;
        // The reason stays known after a failure (the log line has it), but the status gives it while FAILED only.
        status.reason = m_state == State::FAILED ? m_reason : FailReason::NONE;
        status.node_known = m_node_known;
        status.initial_download = m_initial_download;
        status.node_tip = m_node_tip_height;
        status.node_tip_time = m_node_tip_time;
        status.node_tip_hash = m_node_tip_hash;
        status.header_tip = m_header_tip;
        status.header_tip_time = m_header_tip_time;
    }
    status.read_errors = m_read_errors.load();
    return status;
}

VisibilityRef Record::getVisibility()
{
    LOCK(m_mutex);
    return m_visibility;
}

uint64_t Record::getRemovals()
{
    return m_removals.load();
}

VisibilityRef Record::UseVisibility(const VisibilityRef& given)
{
    return given ? given : getVisibility();
}

std::shared_ptr<CDBWrapper> Record::BeginRead()
{
    LOCK(m_mutex);
    if (!m_db) return nullptr;
    ++m_readers;
    return m_db;
}

void Record::EndRead()
{
    {
        LOCK(m_mutex);
        --m_readers;
    }
    m_state_cv.notify_all();
}

void Record::ReadFailed(const FailedRead& failed)
{
    ++m_read_errors;
    {
        LOCK(m_mutex);
        if (m_confirms.size() < MAX_CONFIRMS) m_confirms.push_back(failed);
    }
    m_work_cv.notify_all();
}

namespace {

//! The first position after `key` in chain order.
RowKey After(const RowKey& key)
{
    if (key.height < 0) return {0, 0};
    if (key.n == std::numeric_limits<uint32_t>::max()) {
        return key.height == std::numeric_limits<int32_t>::max() ? key : RowKey{key.height + 1, 0};
    }
    return {key.height, key.n + 1};
}

//! The position after every row of a height, also of the largest one.
RowKey PositionAfter(int32_t height)
{
    if (height == std::numeric_limits<int32_t>::max()) return {height, std::numeric_limits<uint32_t>::max()};
    return {height + 1, 0};
}

} // namespace

RowBatch Record::readRows(const RowRequest& request)
{
    RowBatch out;
    Reader reader(*this);
    try {
        ReadRows(reader, request, out);
    } catch (const ReadError&) {
        out.failed = true;
        FailedRead failed;
        failed.call = FailedRead::Call::ROWS;
        failed.rows = request;
        failed.rows.visibility = nullptr;
        ReadFailed(failed);
    }
    return out;
}

void Record::ReadRows(Reader& reader, const RowRequest& request, RowBatch& out)
{
    out.next = request.from;
    const VisibilityRef visibility = UseVisibility(request.visibility);
    const Visibility& v = *visibility;
    out.generation = v.generation;
    if (!reader.Open()) {
        out.end = true;
        return;
    }
    if (request.max_rows == 0) return;
    const int32_t lowest = std::max({request.heights.lo, v.floor, 0});
    const int32_t highest = std::min(request.heights.hi, v.live_tip);
    const std::vector<HeightRange>& ranges = *v.coverage;
    size_t bytes = 0;
    // Adds a row to the batch, unless the batch is full: false then.
    const auto take = [&](const RowKey& key, Row& row, const TxBrief& brief) {
        if (out.rows.size() >= request.max_rows) return false;
        // Each row carries its transaction's paying script too.
        const size_t size = std::min<size_t>(row.head.size(), request.max_script) + brief.paid_by.size();
        if (!out.rows.empty() && bytes + size > request.max_bytes) return false;
        bytes += size;
        out.rows.push_back(ToView(key, row, request.max_script, brief));
        out.next = key;
        return true;
    };
    // The brief of a row that is not its transaction's first: from that first row, read through the same scan.
    const auto brief_of = [&](const RowKey& key, const Row& row) {
        if (row.first_delta > key.n) throw ReadError();
        Row first;
        if (!reader.Scanned(RowDbKey({key.height, key.n - row.first_delta}), first) || !first.IsFirst() || first.txpos != row.txpos) {
            throw ReadError();
        }
        return first.brief;
    };
    if (!request.older) {
        // Oldest first. `low` is the first position still to be read.
        RowKey low = After(request.from);
        if (low.height < lowest) low = {lowest, 0};
        for (const HeightRange& range : ranges) {
            const int32_t lo = std::max(range.lo, lowest);
            const int32_t hi = std::min(range.hi, highest);
            if (lo > hi || hi < low.height) continue;
            if (low.height < lo) low = {lo, 0};
            for (int32_t from = low.height; from <= hi;) {
                std::vector<std::pair<int32_t, BlockMeta>> blocks;
                bool cut;
                reader.BlockEntries(from, hi, blocks, cut);
                for (const auto& block : blocks) {
                    const int32_t height = block.first;
                    const uint32_t nrows = block.second.nrows;
                    const uint32_t start = height == low.height ? low.n : 0;
                    if (start >= nrows) {
                        low = {height, std::max(start, nrows)};
                        continue;
                    }
                    // No row between the position and this block's first row to read.
                    const Optional<RowKey> first = reader.FirstRowFrom(low);
                    if (!first || *first != RowKey{height, start}) throw ReadError();
                    TxBrief brief;
                    uint32_t brief_txpos = std::numeric_limits<uint32_t>::max();
                    for (uint32_t n = start; n < nrows; ++n) {
                        if (n > start) reader.Next();
                        const RowKey key{height, n};
                        RowDbKey found;
                        if (reader.Prefix() != prefix::ROW) throw ReadError();
                        reader.KeyAs(found);
                        if (found.key != key) throw ReadError();
                        if (out.rows.size() >= request.max_rows) return;
                        Row row;
                        reader.Value(row);
                        if (row.IsFirst()) {
                            brief = row.brief;
                            brief_txpos = row.txpos;
                        } else if (row.txpos != brief_txpos) {
                            brief = brief_of(key, row);
                            brief_txpos = row.txpos;
                            reader.Seek(KeyBytes(RowDbKey(key)));
                        }
                        if (!take(key, row, brief)) return;
                    }
                    low = {height, nrows};
                }
                if (!cut) break;
                from = blocks.back().first + 1;
            }
            // No row after the range's last block, up to its end.
            const Optional<RowKey> rest = reader.FirstRowFrom(low);
            if (rest && rest->height <= hi) throw ReadError();
            if (hi == std::numeric_limits<int32_t>::max()) break;
            low = {hi + 1, 0};
        }
        out.end = true;
        return;
    }

    // Newest first. `up` is the position before which rows are still to be read.
    RowKey up = request.from;
    if (highest < 0 || up.height < 0) {
        out.end = true;
        return;
    }
    if (up.height > highest) up = PositionAfter(highest);
    for (auto it = ranges.rbegin(); it != ranges.rend(); ++it) {
        const int32_t lo = std::max(it->lo, lowest);
        const int32_t hi = std::min(it->hi, highest);
        if (lo > hi || !(RowKey{lo, 0} < up)) continue;
        if (PositionAfter(hi) < up) up = PositionAfter(hi);
        int32_t top = up.n == 0 ? up.height - 1 : up.height;
        int32_t span = READ_FIRST_SPAN;
        // Block entries found below the block being read, highest last.
        std::vector<std::pair<int32_t, BlockMeta>> lower;
        while (top >= lo) {
            std::pair<int32_t, BlockMeta> found;
            bool have = false;
            if (!lower.empty()) {
                found = std::move(lower.back());
                lower.pop_back();
                have = true;
            }
            // Otherwise forward reads of block entries over a span below `top`: it doubles while a read finds
            // nothing, and is halved towards its upper end when a read is cut.
            for (int32_t span_hi = top; !have && span_hi >= lo;) {
                const int32_t span_lo = int32_t(std::max<int64_t>(lo, int64_t{span_hi} - span + 1));
                std::vector<std::pair<int32_t, BlockMeta>> entries;
                bool cut;
                reader.BlockEntries(span_lo, span_hi, entries, cut);
                if (cut) {
                    span = std::max<int32_t>(1, (span_hi - span_lo + 1) / 2);
                    continue;
                }
                if (entries.empty()) {
                    span_hi = span_lo - 1;
                    if (span < (1 << 24)) span *= 2;
                    continue;
                }
                found = std::move(entries.back());
                entries.pop_back();
                lower = std::move(entries);
                have = true;
            }
            if (!have) break;
            const int32_t height = found.first;
            const uint32_t nrows = found.second.nrows;
            const uint32_t wanted = height == up.height ? std::min(up.n, nrows) : nrows;
            // No row between this block's last row to read and the position.
            const Optional<RowKey> rest = reader.FirstRowFrom({height, wanted});
            if (rest && *rest < up) throw ReadError();
            uint32_t next = wanted; // rows below it are left
            while (next > 0) {
                const uint32_t k = uint32_t(std::min<size_t>({READ_RANGE_ROWS, request.max_rows - out.rows.size(), size_t{next}}));
                const uint32_t first_n = next - k;
                std::vector<std::pair<RowKey, Row>> range;
                range.reserve(k);
                reader.Seek(KeyBytes(RowDbKey({height, first_n})));
                for (uint32_t i = 0; i < k; ++i) {
                    if (i > 0) reader.Next();
                    RowDbKey key;
                    // The rows of a block are numbered without holes.
                    if (reader.Prefix() != prefix::ROW) throw ReadError();
                    reader.KeyAs(key);
                    if (key.key != RowKey{height, first_n + i}) throw ReadError();
                    range.emplace_back(key.key, Row());
                    reader.Value(range.back().second);
                }
                next = first_n;
                // Each transaction's first row holds its brief; only the lowest transaction of the range can
                // begin below it.
                TxBrief brief;
                uint32_t brief_txpos = std::numeric_limits<uint32_t>::max();
                if (!range.front().second.IsFirst()) {
                    brief = brief_of(range.front().first, range.front().second);
                    brief_txpos = range.front().second.txpos;
                }
                std::vector<TxBrief> briefs(range.size());
                for (size_t i = 0; i < range.size(); ++i) {
                    const Row& row = range[i].second;
                    if (row.IsFirst()) {
                        brief = row.brief;
                        brief_txpos = row.txpos;
                    } else if (row.txpos != brief_txpos) {
                        throw ReadError();
                    }
                    briefs[i] = brief;
                }
                for (size_t i = range.size(); i-- > 0;) {
                    if (!take(range[i].first, range[i].second, briefs[i])) return;
                }
                if (out.rows.size() >= request.max_rows) return;
            }
            up = {height, 0};
            top = height - 1;
        }
        // No row below the range's lowest block, down to its start.
        const Optional<RowKey> rest = reader.FirstRowFrom({lo, 0});
        if (rest && *rest < up) throw ReadError();
        up = {lo, 0};
    }
    out.end = true;
}

ReadResult Record::readRow(const RowKey& key, RowView& out, const VisibilityRef& visibility)
{
    const VisibilityRef v = UseVisibility(visibility);
    Reader reader(*this);
    try {
        return ReadRow(reader, *v, key, out);
    } catch (const ReadError&) {
        FailedRead failed;
        failed.call = FailedRead::Call::ROW;
        failed.key = key;
        ReadFailed(failed);
        return ReadResult::FAILED;
    }
}

ReadResult Record::ReadRow(Reader& reader, const Visibility& v, const RowKey& key, RowView& out)
{
    if (!v.IsVisible(key.height) || !reader.Open()) return ReadResult::NOT_FOUND;
    Row row;
    if (!reader.Point(RowDbKey(key), row)) return ReadResult::NOT_FOUND;
    TxBrief brief = row.brief;
    if (!row.IsFirst()) {
        Row first;
        if (row.first_delta > key.n || !reader.Point(RowDbKey({key.height, key.n - row.first_delta}), first) ||
            !first.IsFirst() || first.txpos != row.txpos) {
            // Two reads that do not agree: the height was written again in between, or the value is wrong.
            if (getRemovals() != v.removals) return ReadResult::NOT_FOUND;
            throw ReadError();
        }
        brief = std::move(first.brief);
    }
    out = ToView(key, row, SCRIPT_HEAD_SIZE, brief);
    return ReadResult::FOUND;
}

ReadResult Record::readScript(const RowKey& key, size_t offset, size_t max_bytes, std::vector<unsigned char>& out,
                              const VisibilityRef& visibility)
{
    const VisibilityRef v = UseVisibility(visibility);
    Reader reader(*this);
    try {
        return ReadScript(reader, *v, key, offset, max_bytes, out);
    } catch (const ReadError&) {
        out.clear();
        FailedRead failed;
        failed.call = FailedRead::Call::SCRIPT;
        failed.key = key;
        failed.offset = offset;
        failed.max_bytes = max_bytes;
        ReadFailed(failed);
        return ReadResult::FAILED;
    }
}

ReadResult Record::ReadScript(Reader& reader, const Visibility& v, const RowKey& key, size_t offset, size_t max_bytes,
                              std::vector<unsigned char>& out)
{
    out.clear();
    if (!v.IsVisible(key.height) || !reader.Open()) return ReadResult::NOT_FOUND;
    Row row;
    if (!reader.Point(RowDbKey(key), row)) return ReadResult::NOT_FOUND;
    if (!reader.ScriptBytes(key, row, offset, max_bytes, out)) {
        out.clear();
        if (getRemovals() != v.removals) return ReadResult::NOT_FOUND;
        throw ReadError();
    }
    return ReadResult::FOUND;
}

ReadResult Record::readTransaction(const TxKey& key, size_t max_row_script, size_t max_spent_script, TxView& out,
                                   const VisibilityRef& visibility)
{
    const VisibilityRef v = UseVisibility(visibility);
    Reader reader(*this);
    try {
        return ReadTransaction(reader, *v, key, max_row_script, max_spent_script, out);
    } catch (const ReadError&) {
        FailedRead failed;
        failed.call = FailedRead::Call::TRANSACTION;
        failed.tx = key;
        failed.max_bytes = max_row_script;
        failed.max_spent = max_spent_script;
        ReadFailed(failed);
        return ReadResult::FAILED;
    }
}

ReadResult Record::ReadTransaction(Reader& reader, const Visibility& v, const TxKey& key, size_t max_row_script,
                                   size_t max_spent_script, TxView& out)
{
    if (!v.IsVisible(key.height) || !reader.Open()) return ReadResult::NOT_FOUND;
    TxRecord record;
    if (!reader.Point(TxDbKey(key), record)) return ReadResult::NOT_FOUND;
    // What the record's other keys must agree with; when they do not, the height was written again meanwhile, or a
    // value is wrong.
    const auto disagree = [&]() {
        if (getRemovals() != v.removals) return ReadResult::NOT_FOUND;
        throw ReadError();
    };
    BlockMeta meta;
    if (!reader.Point(HeightKey(prefix::BLOCK, key.height), meta)) return disagree();
    TxView view;
    view.key = key;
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
    view.block_hash = meta.hash;
    view.block_time = meta.time;
    // The scripts of spent coins that have keys of their own, in input order while they fit the budget.
    size_t spent_bytes = 0;
    bool spent_cut = false;
    for (uint32_t i = 0; i < record.vin.size(); ++i) {
        TxInRecord& in = record.vin[i];
        TxInView in_view;
        in_view.prevout = in.prevout;
        in_view.script_sig = std::move(in.script_sig);
        in_view.sequence = in.sequence;
        in_view.spent_state = in.spent_state;
        in_view.spent = std::move(in.coin);
        if (in.spent_state == SpentState::KNOWN) {
            const uint32_t held = uint32_t(in_view.spent.out.scriptPubKey.size());
            in_view.spent_script_size = in.script_apart > 0 ? in.script_apart : held;
        }
        if (in.script_apart > 0 && !spent_cut) {
            if (in.script_apart > max_spent_script - spent_bytes) {
                spent_cut = true;
            } else {
                SpentScript spent;
                if (!reader.Point(SpentDbKey(key, i), spent) || spent.script.size() != in.script_apart) {
                    return disagree();
                }
                spent_bytes += in.script_apart;
                in_view.spent.out.scriptPubKey = std::move(spent.script);
            }
        }
        view.vin.push_back(std::move(in_view));
    }
    bool have_fee = false;
    for (TxOutRecord& o : record.vout) {
        TxOutView out_view;
        out_view.value = o.out.nValue;
        if (o.kind == TxOutRecord::Kind::ROW) {
            Row row;
            if (!reader.Point(RowDbKey({key.height, o.row_n}), row) || row.txpos != key.txpos) return disagree();
            out_view.is_row = true;
            out_view.row_n = o.row_n;
            out_view.script_size = row.script_size;
            if (row.IsFirst()) {
                view.fee = row.brief.fee;
                have_fee = true;
            }
            std::vector<unsigned char> bytes;
            if (max_row_script <= row.head.size()) {
                bytes.assign(row.head.begin(), row.head.begin() + max_row_script);
            } else if (!reader.ScriptBytes({key.height, o.row_n}, row, 0, max_row_script, bytes)) {
                return disagree();
            }
            out_view.script = CScript(bytes.begin(), bytes.end());
        } else {
            out_view.script_size = uint32_t(o.out.scriptPubKey.size());
            out_view.script = std::move(o.out.scriptPubKey);
        }
        view.vout.push_back(std::move(out_view));
    }
    if (!have_fee) return disagree();
    out = std::move(view);
    return ReadResult::FOUND;
}

ReadResult Record::readBlock(int32_t height, BlockView& out, const VisibilityRef& visibility)
{
    const VisibilityRef v = UseVisibility(visibility);
    Reader reader(*this);
    try {
        return ReadBlock(reader, *v, height, out);
    } catch (const ReadError&) {
        FailedRead failed;
        failed.call = FailedRead::Call::BLOCK;
        failed.height = height;
        ReadFailed(failed);
        return ReadResult::FAILED;
    }
}

ReadResult Record::ReadBlock(Reader& reader, const Visibility& v, int32_t height, BlockView& out)
{
    if (!v.IsVisible(height) || !reader.Open()) return ReadResult::NOT_FOUND;
    BlockMeta meta;
    if (!reader.Point(HeightKey(prefix::BLOCK, height), meta)) return ReadResult::NOT_FOUND;
    BlockView view;
    if (!reader.Point(HeightKey(prefix::PROOF, height), view.proof)) {
        if (getRemovals() != v.removals) return ReadResult::NOT_FOUND;
        throw ReadError();
    }
    view.height = height;
    view.hash = meta.hash;
    view.time = meta.time;
    view.ntx = meta.ntx;
    view.nrows = meta.nrows;
    out = std::move(view);
    return ReadResult::FOUND;
}

ReadResult Record::findTransaction(const uint256& txid, TxKey& out, const VisibilityRef& visibility)
{
    const VisibilityRef v = UseVisibility(visibility);
    Reader reader(*this);
    try {
        return FindTransaction(reader, *v, txid, out);
    } catch (const ReadError&) {
        FailedRead failed;
        failed.call = FailedRead::Call::FIND;
        failed.txid = txid;
        ReadFailed(failed);
        return ReadResult::FAILED;
    }
}

ReadResult Record::FindTransaction(Reader& reader, const Visibility& v, const uint256& txid, TxKey& out)
{
    if (!reader.Open()) return ReadResult::NOT_FOUND;
    TxLocation location;
    if (!reader.Point(TxidDbKey(txid), location) || !v.IsVisible(location.height)) return ReadResult::NOT_FOUND;
    out = {location.height, location.txpos};
    return ReadResult::FOUND;
}

ReadResult Record::findHeightForTime(int64_t time, int32_t& out, const VisibilityRef& visibility)
{
    const VisibilityRef v = UseVisibility(visibility);
    Reader reader(*this);
    try {
        return FindHeightForTime(reader, *v, time, out);
    } catch (const ReadError&) {
        FailedRead failed;
        failed.call = FailedRead::Call::HEIGHT_FOR_TIME;
        failed.time = time;
        ReadFailed(failed);
        return ReadResult::FAILED;
    }
}

ReadResult Record::FindHeightForTime(Reader& reader, const Visibility& v, int64_t time, int32_t& out)
{
    if (!reader.Open() || !v.coverage) return ReadResult::NOT_FOUND;
    // The visible heights, as ranges in height order, and the place of each visible height among them: range i
    // holds the places ends[i - 1] (0 for the first) up to ends[i] - 1.
    std::vector<HeightRange> visible;
    std::vector<int64_t> ends;
    int64_t places = 0;
    for (const HeightRange& range : *v.coverage) {
        const int32_t lo = std::max({range.lo, v.floor, 0});
        const int32_t hi = std::min(range.hi, v.live_tip);
        if (lo > hi) continue;
        visible.push_back({lo, hi});
        places += int64_t{hi} - lo + 1;
        ends.push_back(places);
    }
    struct Entry {
        int32_t height;
        int64_t time;
    };
    // The first block entry at a visible height at or above the height of `place`, if there is one. In a covered
    // height the rows are there exactly when the block entry is, so no row may lie between the height the search
    // starts at and the entry it finds, or the end of the range when it finds none.
    const auto first_from = [&](int64_t place, Entry& entry) {
        for (size_t i = std::upper_bound(ends.begin(), ends.end(), place) - ends.begin(); i < visible.size(); ++i) {
            const int64_t start = i == 0 ? 0 : ends[i - 1];
            const int32_t from = int32_t(visible[i].lo + std::max<int64_t>(place - start, 0));
            int32_t found = -1;
            BlockMeta meta;
            reader.Seek(KeyBytes(HeightKey(prefix::BLOCK, from)));
            if (reader.Prefix() == prefix::BLOCK) {
                HeightKey key{prefix::BLOCK, 0};
                reader.KeyAs(key);
                if (key.height <= visible[i].hi) {
                    found = key.height;
                    reader.Value(meta);
                }
            }
            const Optional<RowKey> row = reader.FirstRowFrom({from, 0});
            if (found >= 0) {
                if (!row || *row != RowKey{found, 0}) throw ReadError();
                entry = {found, int64_t{meta.time}};
                return true;
            }
            if (row && row->height <= visible[i].hi) throw ReadError();
        }
        return false;
    };
    // Each place stands for the first entry at or above it. The place below `lo`, unless `lo` is 0, stands for an
    // entry older than `time`; the place `hi`, unless it is `places`, stands for `answer`: an entry at least that
    // new, or none.
    int64_t lo = 0;
    int64_t hi = places;
    Optional<int32_t> answer;
    while (lo < hi) {
        const int64_t mid = lo + (hi - lo) / 2;
        Entry entry;
        const bool have = first_from(mid, entry);
        if (have && entry.time < time) {
            lo = mid + 1;
        } else {
            hi = mid;
            answer = have ? Optional<int32_t>{entry.height} : nullopt;
        }
    }
    if (!answer) return ReadResult::NOT_FOUND;
    out = *answer;
    return ReadResult::FOUND;
}

void Record::Confirm(const FailedRead& failed)
{
    // A reader of its own, which sees the database as it is now, and the snapshot that is current now. The worker is
    // the only writer, so between its batches the two agree: a read that fails now has failed for good.
    Reader reader(*this, m_w->db);
    const VisibilityRef v = getVisibility();
    switch (failed.call) {
    case FailedRead::Call::ROWS: {
        RowRequest request = failed.rows;
        request.visibility = v;
        RowBatch out;
        ReadRows(reader, request, out);
        return;
    }
    case FailedRead::Call::ROW: {
        RowView out;
        ReadRow(reader, *v, failed.key, out);
        return;
    }
    case FailedRead::Call::SCRIPT: {
        std::vector<unsigned char> out;
        ReadScript(reader, *v, failed.key, failed.offset, failed.max_bytes, out);
        return;
    }
    case FailedRead::Call::TRANSACTION: {
        TxView out;
        ReadTransaction(reader, *v, failed.tx, failed.max_bytes, failed.max_spent, out);
        return;
    }
    case FailedRead::Call::BLOCK: {
        BlockView out;
        ReadBlock(reader, *v, failed.height, out);
        return;
    }
    case FailedRead::Call::FIND: {
        TxKey out;
        FindTransaction(reader, *v, failed.txid, out);
        return;
    }
    case FailedRead::Call::HEIGHT_FOR_TIME: {
        int32_t out;
        FindHeightForTime(reader, *v, failed.time, out);
        return;
    }
    }
}

bool Record::CaughtUp(const CBlockIndex* target) const
{
    const CBlockIndex* tip = m_tip_index;
    if (!target || !tip || !m_node_tip) return false;
    return tip->GetAncestor(target->nHeight) == target && m_node_tip->GetAncestor(tip->nHeight) == tip;
}

bool Record::waitForTip(int timeout_ms)
{
    const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(std::max(timeout_ms, 0));
    WAIT_LOCK(m_mutex, lock);
    if (m_state != State::RUNNING && m_state != State::BACKFILLING) return false;
    const CBlockIndex* target = m_node_tip;
    if (!m_node_known || !target) return false;
    if (CaughtUp(target)) {
        m_stalled = false;
        return true;
    }
    // A budget of zero is a poll, which notes no stall.
    if (timeout_ms <= 0 || m_initial_download || m_stalled) return false;
    while (true) {
        const bool timed_out = m_tip_cv.wait_until(lock, deadline) == std::cv_status::timeout;
        if (m_state != State::RUNNING && m_state != State::BACKFILLING) return false;
        // The node has left the block the call began with: its best block now is what the record must reach.
        if (m_node_tip && m_node_tip->GetAncestor(target->nHeight) != target) target = m_node_tip;
        if (CaughtUp(target)) return true;
        if (timed_out || Clock::now() >= deadline) {
            m_stalled = true;
            return false;
        }
    }
}

void Record::BlockConnected(const std::shared_ptr<const CBlock>& block, const CBlockIndex* pindex)
{
    try {
        if (m_hooks.in_block_connected) m_hooks.in_block_connected();
        {
            LOCK(m_mutex);
            if (!m_accepting) return;
        }
        auto item = std::make_unique<Item>();
        item->kind = Item::Kind::CONNECT;
        item->index = pindex;
        item->rows = ReadBlockRows(*block, pindex->GetBlockHash());
        item->bytes = item->rows ? item->rows->bytes : QUEUE_NOTE_BYTES;
        Push(std::move(item));
    } catch (...) {
        Fail(FailReason::INTERNAL);
    }
}

void Record::BlockDisconnected(const std::shared_ptr<const CBlock>& block, const CBlockIndex* pindex)
{
    try {
        auto item = std::make_unique<Item>();
        item->kind = Item::Kind::DISCONNECT;
        item->index = pindex;
        item->bytes = QUEUE_NOTE_BYTES;
        Push(std::move(item));
    } catch (...) {
        Fail(FailReason::INTERNAL);
    }
}

void Record::Push(std::unique_ptr<Item> item)
{
    size_t items;
    size_t bytes;
    {
        LOCK(m_mutex);
        if (!m_accepting) return;
        if ((item->rows && m_queue_bytes + item->bytes > m_hooks.queue_bound) || m_queue.size() >= m_hooks.queue_items) {
            // The queue is full: the block is left out, and its height becomes a hole (MoveTip takes the record's
            // tip to the block, and the heights between are read later). A note stands for it: the last queued note
            // takes the newest block when there is one, so that the queue stays within its bounds and one note also
            // while the worker writes nothing. A block that left the chain is noted as its parent, the tip it leaves.
            const CBlockIndex* to = item->kind == Item::Kind::DISCONNECT ? item->index->pprev : item->index;
            if (!m_queue.empty() && m_queue.back()->kind == Item::Kind::DROPPED) {
                m_queue.back()->index = to;
                item.reset();
            } else {
                item->kind = Item::Kind::DROPPED;
                item->index = to;
                item->rows.reset();
                item->bytes = QUEUE_NOTE_BYTES;
            }
        }
        if (item) {
            m_queue_bytes += item->bytes;
            m_queue.push_back(std::move(item));
        }
        items = m_queue.size();
        bytes = m_queue_bytes;
    }
    if (m_hooks.queued) m_hooks.queued(items, bytes);
    m_work_cv.notify_all();
}

// ---- The backfill: reading the blocks below the record's tip that it does not hold ----
//
// The record holds the blocks it was told of while it ran. The heights from its floor to its tip that it does not
// cover are read here, newest first, one step of the worker at a time: a step either reads up to
// BACKFILL_STEP_BLOCKS blocks that are on disk, or looks through heights whose blocks the node no longer has (the
// walk), and the next step writes what the step before read, after the node's queued blocks. Each uncovered height
// gets a reason for the gaps that readers see (MakeGaps): PENDING while it is still to be read, PRUNED, UNREADABLE,
// or SKIPPED when a list of the record's is full. The rules that keep the list of gaps within MAX_GAP_RANGES:
//
//  1. Every run of uncovered heights (between two covered ranges, below the lowest or above the highest up to the
//     tip) has a single reason apart from its unreadable heights, except the run the backfill is going through,
//     whose heights not read yet lie below those it found pruned. The backfill finishes that run first (`walk`).
//     This holds in whatever order the node deleted its block files, also when the heights whose blocks are gone
//     are not contiguous: a height is classified only as the highest one still to read in its run, a walk goes
//     down only through heights whose blocks are gone, heights without a block are classified only in a step that
//     holds no block read and not yet written, and a block on disk below gone ones is read and covered, which ends
//     the run of the gone heights above it (at the cost of one covered range; at the cap the run is SKIPPED).
//  2. When heights are uncovered or join the window (a block that left the chain, a block left out of the queue),
//     the run they are in is read again from its top (ResetRun).
//  3. A run that the backfill gives up because a list is full is skipped as a whole (SkipRun).
//
// So the gaps are at most one per run (MAX_COVERAGE_RANGES + 1 runs), two more for each range of unreadable heights
// (MAX_UNREADABLE_RANGES) and one where the backfill is: MAX_GAP_RANGES - 1.
//
// cs_main: one hold per block read, and a second one for its undo data when a transaction with rows spends coins. The
// first looks at the block's status and position; on a node that prunes it also reads the block's bytes from its file,
// so that the node cannot delete the file meanwhile (deleting a file that is open fails on Windows, and the node stops
// on that failure). On a node that does not prune the bytes are read after the hold, and on both the block is parsed
// and checked and its rows are taken after it. The second reads the undo data and checks it, on every node (the undo
// data's position is a field of the block index entry, which the node changes under cs_main): its length grows with the
// number of coins the block's transactions spend. Measured with a warm cache on a four-core machine of 2.1 GHz, with
// blocks of 800 to 900 kB: the first hold took 0.3 to 0.6 ms on a node that prunes; the second took 1.1 to 1.7 ms for a
// block of 4,000 transactions, on either kind of node; another thread waited at most 1.7 ms for cs_main. A cold read
// from a disk adds the disk's time to the first hold on a node that prunes, and to the second on any node. A walk looks
// at the status of at most BACKFILL_WALK_HEIGHTS block index entries in one hold, about a millisecond. After a hold
// longer than CS_MAIN_SLICE the worker takes no other for twice that long (WithCsMain).

bool Record::BackfillAllowed(int32_t height)
{
    if (m_hooks.backfill_gate && !m_hooks.backfill_gate(height)) return false;
    if (m_pruned) return true;
    // A node that does not prune connects every block during its initial download and needs the disk for it; it
    // has every block, so the backfill can wait. A node that prunes may delete the blocks meanwhile, so it does not.
    LOCK(m_mutex);
    return !m_initial_download;
}

Optional<int32_t> Record::HighestPending(HeightRange within, const HeightSet& taken) const
{
    const WorkerState& w = *m_w;
    const HeightRange window = w.Window();
    within.lo = std::max(within.lo, window.lo);
    within.hi = std::min(within.hi, window.hi);
    const HeightSet* const done[]{&w.coverage, &w.unreadable_now, &w.pruned, &w.skipped, &taken};
    // Each pass moves below one range of one of the sets, so this ends after at most as many passes as they hold
    // ranges.
    for (int64_t height = within.hi; height >= within.lo;) {
        const HeightRange* held = nullptr;
        for (const HeightSet* set : done) {
            if ((held = RangeHolding(*set, int32_t(height)))) break;
        }
        if (!held) return int32_t(height);
        height = int64_t{held->lo} - 1;
    }
    return nullopt;
}

Optional<int32_t> Record::NextPending(const HeightSet& taken) const
{
    const WorkerState& w = *m_w;
    if (w.walk && w.Pending(*w.walk) && !taken.Contains(*w.walk)) return w.walk;
    return HighestPending(w.Window(), taken);
}

HeightRange Record::RunAround(int32_t height) const
{
    const WorkerState& w = *m_w;
    const HeightRange window = w.Window();
    const std::vector<HeightRange>& ranges = w.coverage.Ranges();
    // The first covered range that ends at or above the height begins above it, since the height is not covered.
    const auto above = std::lower_bound(ranges.begin(), ranges.end(), height,
                                        [](const HeightRange& range, int32_t h) { return range.hi < h; });
    HeightRange run = window;
    if (above != ranges.end()) run.hi = std::min(run.hi, above->lo - 1);
    if (above != ranges.begin()) run.lo = std::max(run.lo, std::prev(above)->hi + 1);
    return run;
}

void Record::ResetRun(int32_t height)
{
    WorkerState& w = *m_w;
    const HeightRange window = w.Window();
    if (height < window.lo || height > window.hi || w.coverage.Contains(height)) return;
    const HeightRange run = RunAround(height);
    w.pruned.Remove(run);
    w.skipped.Remove(run);
    if (w.walk && *w.walk >= run.lo && *w.walk <= run.hi) w.walk.reset();
}

void Record::SkipRun(int32_t height)
{
    WorkerState& w = *m_w;
    const HeightRange window = w.Window();
    if (height < window.lo || height > window.hi || w.coverage.Contains(height)) return;
    const HeightRange run = RunAround(height);
    w.pruned.Remove(run);
    w.skipped.Add(run);
    if (w.walk && *w.walk >= run.lo && *w.walk <= run.hi) w.walk.reset();
}

void Record::ClassifyUnreadable(int32_t height)
{
    WorkerState& w = *m_w;
    // A height that starts a range of its own in a list that is full: the run is skipped in this run (tried again at
    // the next start), as the record cannot remember it (both lists are bounded by MAX_UNREADABLE_RANGES).
    const auto starts_range = [&](const HeightSet& set) {
        return !set.Contains(height) && (height == 0 || !set.Contains(height - 1)) &&
               (height == std::numeric_limits<int32_t>::max() || !set.Contains(height + 1));
    };
    if ((starts_range(w.unreadable) && w.unreadable.RangeCount() >= MAX_UNREADABLE_RANGES) ||
        (starts_range(w.unreadable_now) && w.unreadable_now.RangeCount() >= MAX_UNREADABLE_RANGES)) {
        const HeightRange run = RunAround(height);
        Log(LogEvent::UNREADABLE_FULL, int64_t(MAX_UNREADABLE_RANGES), int64_t(run.hi) - run.lo + 1);
        SkipRun(height);
        return;
    }
    const HeightRange run = RunAround(height);
    w.unreadable.Add({height, height});
    w.unreadable_now.Add({height, height});
    // The run goes on below, and is read before any other (rule 1).
    w.walk = height > run.lo ? HighestPending({run.lo, height - 1}, HeightSet()) : nullopt;
}

bool Record::WalkMissing(int32_t height)
{
    WorkerState& w = *m_w;
    const HeightRange run = RunAround(height);
    int32_t lowest = height + 1; // the lowest height found without its block
    WithCsMain(w.next_cs_main, m_hooks.cs_main_slice, [&]() EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
        const CBlockIndex* index = w.tip->GetAncestor(height);
        for (int32_t looked = 0; index && looked < BACKFILL_WALK_HEIGHTS; ++looked, index = index->pprev) {
            if (index->nStatus & BLOCK_HAVE_DATA) break;
            lowest = index->nHeight;
            // The walk stays in its run and stops at a height found unreadable: the run's next step reads below it.
            if (lowest == run.lo || !w.Pending(lowest - 1)) break;
        }
    });
    if (lowest > height) return false;
    w.pruned.Add({lowest, height});
    // The run goes on below the heights found: it is read before any other (rule 1).
    w.walk = lowest > run.lo ? HighestPending({run.lo, lowest - 1}, HeightSet()) : nullopt;
    Publish(nullptr);
    return true;
}

namespace {

//! Checks a block read from its file against its block index entry and takes its rows: its header must hash to the
//! entry's hash and its transactions to the header's merkle root, unmutated. This replaces the proof-of-work check
//! of ReadBlockFromDisk, which would hash the header with scrypt: the hash already ties the data to the header the
//! node validated. False for a block that fails a check.
bool CheckOlderBlock(const CBlockIndex& index, const std::vector<uint8_t>& raw, std::shared_ptr<BlockRows>& rows)
{
    CBlock block;
    try {
        CDataStream stream(raw, SER_DISK, CLIENT_VERSION);
        stream >> block;
    } catch (const std::exception&) {
        return false;
    }
    bool mutated = false;
    if (block.GetHash() != index.GetBlockHash() || BlockMerkleRoot(block, &mutated) != block.hashMerkleRoot || mutated) {
        return false;
    }
    rows = ReadBlockRows(block, index.GetBlockHash());
    return true;
}

} // namespace

bool Record::ReadOlderBlocks()
{
    WorkerState& w = *m_w;
    if (!w.reads.empty() || !w.tip) return false;
    HeightSet taken;
    Optional<int32_t> next = NextPending(taken);
    if (!next || !BackfillAllowed(*next)) return false;
    const Clock::time_point deadline = Clock::now() + m_hooks.backfill_step_time;
    size_t bytes = 0;
    bool classified = false;
    for (int32_t height = *next;;) {
        const CBlockIndex* index = w.tip->GetAncestor(height);
        if (!index) break;
        BackfillRead read;
        read.height = height;
        read.index = index;
        bool have_data = false;
        bool read_ok = false;
        FlatFilePos pos;
        std::vector<uint8_t> raw;
        // Reads the block's file. A node that prunes deletes block files under cs_main, so it reads the file inside
        // the hold; a node that does not prune never deletes one, so it reads it after.
        const auto read_file = [&](bool holds_cs_main) {
            if (m_hooks.reading_block) m_hooks.reading_block(holds_cs_main);
            read_ok = ReadRawBlockFromDisk(raw, pos, Params().MessageStart());
        };
        WithCsMain(w.next_cs_main, m_hooks.cs_main_slice, [&]() EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
            have_data = index->nStatus & BLOCK_HAVE_DATA;
            if (!have_data) return;
            pos = index->GetBlockPos();
            if (m_pruned) read_file(true);
        });
        if (!have_data) {
            // A height whose block is gone: the walk below, unless blocks were read in this step, whose run it would
            // split; then the next step walks.
            if (w.reads.empty() && !classified) return WalkMissing(height);
            break;
        }
        if (!m_pruned) read_file(false);
        // The checks and the rows, outside the hold.
        const bool readable = read_ok && CheckOlderBlock(*index, raw, read.rows);
        raw = std::vector<uint8_t>();
        if (readable && read.rows && read.rows->pending) {
            // A transaction with rows spends coins: the block's undo data, in a hold of its own (the file may go
            // between the two holds on a node that prunes: then the coins are not available, as for undo data the
            // node deleted before).
            WithCsMain(w.next_cs_main, m_hooks.cs_main_slice, [&]() EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
                if (!(index->nStatus & BLOCK_HAVE_UNDO)) {
                    read.undo_state = BackfillRead::Undo::MISSING;
                    return;
                }
                read.undo = std::make_unique<CBlockUndo>();
                read.undo_state = ReadUndo(*read.undo, index) ? BackfillRead::Undo::READ : BackfillRead::Undo::UNREADABLE;
                if (read.undo_state != BackfillRead::Undo::READ) read.undo.reset();
            });
        }
        if (m_hooks.backfill_read) m_hooks.backfill_read(height);
        if (!readable) {
            // A block that fails is classified in a step that holds no blocks read: those are covered first, so
            // that the run it lies in, which a full list gives up as a whole, does not take them in.
            if (!w.reads.empty()) break;
            ClassifyUnreadable(height);
            classified = true;
        } else {
            const bool with_undo = read.undo_state != BackfillRead::Undo::NOT_NEEDED;
            bytes += read.rows ? read.rows->bytes : 0;
            taken.Add({height, height});
            w.reads.push_back(std::move(read));
            // One block with its undo data in a step, so that a step holds at most one block's coins.
            if (with_undo) break;
        }
        if (w.reads.size() >= BACKFILL_STEP_BLOCKS || bytes >= BACKFILL_STEP_BYTES || Clock::now() >= deadline ||
            Clock::now() < w.next_cs_main) {
            break;
        }
        {
            // Blocks of the node that wait go first: the step ends, and the next writes what this one read.
            LOCK(m_mutex);
            if (!m_queue.empty()) break;
        }
        next = NextPending(taken);
        if (!next || *next != height - 1 || !BackfillAllowed(*next)) break;
        height = *next;
    }
    // Heights found unreadable, and no block to write: readers see the reasons now.
    if (classified && w.reads.empty()) Publish(nullptr);
    return true;
}

bool Record::WriteOlderBlocks()
{
    WorkerState& w = *m_w;
    if (w.reads.empty()) return false;
    std::vector<BackfillRead> reads;
    reads.swap(w.reads);
    Batch batch(*w.db, BatchInfo::Kind::BACKFILL);
    Reader reader(*this, w.db);
    const Optional<HeightRange> walk_run = w.walk ? Optional<HeightRange>(RunAround(*w.walk)) : nullopt;
    std::vector<BackfillRead*> resolve;
    for (BackfillRead& read : reads) {
        const int32_t height = read.height;
        // The check at the write, which keeps every covered height holding the rows of the tip block's ancestor there
        // (see the class comment): the height is still to be read and the block read is still the ancestor of the
        // record's tip block there. Queued blocks of the node were written since the read (a reorganisation moves the
        // tip); a height that fails stays a hole and is read again.
        if (!w.Pending(height) || w.tip->GetAncestor(height) != read.index) continue;
        const bool joins_range = (height > 0 && w.coverage.Contains(height - 1)) ||
                                 (height < std::numeric_limits<int32_t>::max() && w.coverage.Contains(height + 1));
        if (w.coverage.RangeCount() >= MAX_COVERAGE_RANGES && !joins_range) {
            // The list of covered ranges is full and this height would start a range of its own: its run is skipped
            // in this run and tried again at the next start (rule 3).
            const HeightRange run = RunAround(height);
            Log(LogEvent::COVERAGE_FULL, int64_t(MAX_COVERAGE_RANGES), int64_t(run.hi) - run.lo + 1);
            SkipRun(height);
            continue;
        }
        // The replace rule: rows the height still holds from an earlier block go first. Rows of this very block (a
        // start that cut the coverage, a reindex) stay as they are, with their pending mark: the height is covered
        // without writing them again, and only the locations of its transactions are looked at (KeepLocations).
        BlockMeta old;
        const bool held = reader.Point(HeightKey(prefix::BLOCK, height), old);
        const bool same = held && old.hash == read.index->GetBlockHash();
        if (held && !same) EraseHeight(batch, height, old);
        if (read.rows && same) KeepLocations(batch, height, *read.rows);
        if (read.rows && !same) {
            WriteBlockRows(batch, height, *read.rows);
            batch.backfill_rows = true;
            if (read.rows->pending) resolve.push_back(&read);
        }
        w.coverage.Add({height, height});
        batch.coverage_changed = true;
        Extend(batch.added, height, height);
        batch.backfilled.emplace_back(height, read.rows ? uint32_t(read.rows->rows.size()) : 0U);
        // A height covered in the walked run splits it: what lies below has not been read and is a run of its own.
        if (walk_run && height >= walk_run->lo && height <= walk_run->hi) w.walk.reset();
    }
    if (!batch.coverage_changed) {
        // Nothing passed the check, or every run was skipped.
        Publish(nullptr);
        return true;
    }
    // The tip locator, so that the stored coverage never covers a height above it.
    batch.live = w.LocatorFitsTip();
    if (!WriteBatch(batch)) return false;
    // The coins of the transactions with rows, from the undo data read with the block, in batches of their own: until
    // the last is written the height keeps its mark, and a crash leaves it to be looked up after the next start.
    for (BackfillRead* read : resolve) {
        if (!w.pending.count(read->height)) continue;
        if (read->undo_state == BackfillRead::Undo::UNREADABLE) {
            if (!UndoUnreadable(read->height)) return false;
            continue;
        }
        if (!ResolveHeight(read->height, read->undo.get())) return false;
    }
    return true;
}

void Record::LogBackfill()
{
    WorkerState& w = *m_w;
    const Clock::time_point now = Clock::now();
    if (w.has_pending) {
        if (!w.had_pending) w.next_progress = now + m_hooks.backfill_progress_interval;
        w.had_pending = true;
        if (now >= w.next_progress) {
            // Only while the backfill may read: a node that does not prune waits for the end of its initial download.
            const int32_t at = WITH_LOCK(m_mutex, return m_status.backfill_height);
            if (at >= 0 && BackfillAllowed(at)) {
                const VisibilityRef v = getVisibility();
                Log(LogEvent::BACKFILL_PROGRESS, int64_t(at), int64_t(v->GapHeights(GapReason::PENDING)));
            }
            w.next_progress = now + m_hooks.backfill_progress_interval;
        }
    } else if (w.had_pending) {
        // Every height has been read or given its reason: one line with what is missing.
        w.had_pending = false;
        const VisibilityRef v = getVisibility();
        Log(LogEvent::BACKFILL_DONE, int64_t(v->GapHeights(GapReason::PRUNED)),
            int64_t(v->GapHeights(GapReason::UNREADABLE)), int64_t(v->GapHeights(GapReason::SKIPPED)));
    }
}

// ---- The size limit, the disk guard and the other upkeep ----
//
// Each round of the worker, after the node's queued blocks, Maintain makes at most one step of each kind, in this
// order: measure (when it is time), write the older blocks the last step read, look up coins, then one step of a
// trim if one is under way (find its floor and write it; erase below the floor; plan the compaction; compact one
// piece), else one step of the backfill, then the erasing of stale rows and an owed sync when nothing else was done.
//
// The size limit, step by step:
//  1. Measure: the size of the files (every MEASURE_INTERVAL, after every MEASURE_AFTER_BYTES written, when the limit
//     changes, after a trim's last compaction piece) and the free space of the disk. Over the limit, StartTrim sets
//     the target: TRIM_TARGET_PERCENT of the limit in the record's own count of its bytes, scaled by how much more
//     the files hold than that count.
//  2. TrimStep finds the floor: it adds up the block entries' bytes from the oldest, 20 ms a step, writing nothing;
//     a limit raised or taken away meanwhile gives the trim up. Then one batch writes the floor, and with it the
//     mark that the trim's clean-up is owed (RECORD_TRIM_OWED); the removal counter rises once, before it.
//  3. EraseBelowFloorStep erases the heights below the floor, a slice (BACKFILL_STEP_TIME, TRIM_SLICE_BYTES) a step.
//  4. PlanCompactionStep plans the compaction, prefix of keys by prefix: pieces of at most COMPACT_PIECE_BYTES as
//     the database estimates them, found by halving, at most PLAN_ESTIMATES_A_STEP estimates a step (an estimate
//     walks every table file, so its cost grows with the index's size; the halving goes on at the next step).
//  5. CompactStep compacts one piece a step. After the last, a batch takes the mark away (TRIM_DONE), and the files
//     are measured again: a new trim starts only if they are still over the limit.
// A restart finishes what a stop or a crash cut short: Open finds the mark (or block entries below the floor) and
// the worker erases below the floor, plans and compacts before it may measure for another trim.
//
// The rules a change must keep:
//  - The floor batch raises the removal counter and is published before anything below the floor is erased; only
//    that batch takes heights away from what a snapshot shows, so the erasing raises nothing (getRemovals).
//  - No new trim while a trim's clean-up is owed: the record's count of its bytes still holds the heights below the
//    floor until they are erased, and the files hold them until they are compacted; a trim started then would
//    take heights that the limit does not ask for.
//  - Nothing is written below the floor, by the node's blocks (ApplyItems) or the backfill (the window starts at
//    the floor), so the count the trim compares with the target holds visible heights only.

bool Record::Maintain(bool idle)
{
    WorkerState& w = *m_w;
    // The node leaves its initial download without a notification when no block comes (it finds out when it is next
    // asked, as after a start during which it imported blocks), and a node that does not prune reads no older block
    // until then: while the record takes the download to go on, the worker asks the node now and then. It does not
    // ask before start() or a notification has told the record of the node, nor before the node's import is over: a
    // question that comes earlier would end the node's download too soon (ImportOver).
    const Clock::time_point now = Clock::now();
    bool look = false;
    const CTxMemPool* mempool = nullptr;
    if (now >= w.next_download_look) {
        LOCK(m_mutex);
        look = m_initial_download && m_node_known;
        mempool = m_node_mempool;
    }
    if (look) w.next_download_look = now + DOWNLOAD_LOOK_INTERVAL;
    if (look && ImportOver(mempool)) {
        bool download = true;
        if (m_hooks.initial_download) {
            download = m_hooks.initial_download();
        } else {
            WithCsMain(w.next_cs_main, m_hooks.cs_main_slice, [&]() EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
                download = ::ChainstateActive().IsInitialBlockDownload();
            });
        }
        if (!download) {
            LOCK(m_mutex);
            m_initial_download = false;
            m_change.kinds |= RecordChange::STATUS;
        }
    }
    bool worked = Measure(false);
    // Paused for lack of disk space, the record writes nothing; the measurements go on.
    if (w.paused) return worked;
    // The older blocks the last step read, after the node's blocks this round wrote.
    if (!w.reads.empty()) worked = WriteOlderBlocks() || worked;
    if (idle && Clock::now() >= w.next_cs_main) worked = ResolvePending() || worked;
    if (w.trim_target) {
        worked = TrimStep() || worked;
    } else if (w.erase_below) {
        worked = EraseBelowFloorStep() || worked;
    } else if (!w.plan.empty() || !w.plan_left.empty()) {
        worked = PlanCompactionStep() || worked;
    } else if (!w.compact.empty()) {
        worked = CompactStep() || worked;
    } else if (Clock::now() >= w.next_cs_main) {
        worked = ReadOlderBlocks() || worked;
    }
    if (!worked) worked = EraseStaleStep();
    // The sync owed for older blocks' rows goes with the next batch that holds such rows; an empty batch carries it
    // only when nothing else is written.
    if (!worked) worked = SyncIfOwed();
    LogBackfill();
    return worked;
}

void Record::Pause(bool paused)
{
    WorkerState& w = *m_w;
    if (w.paused == paused) return;
    w.paused = paused;
    {
        LOCK(m_mutex);
        if (paused && (m_state == State::RUNNING || m_state == State::BACKFILLING)) {
            SetState(State::PAUSED_LOW_DISK);
        } else if (!paused && m_state == State::PAUSED_LOW_DISK) {
            SetState(w.has_pending ? State::BACKFILLING : State::RUNNING);
        }
    }
    LogStates();
    // Blocks of the node waited in the queue while the record was paused.
    if (!paused) m_work_cv.notify_all();
}

bool Record::Measure(bool now)
{
    WorkerState& w = *m_w;
    bool cap_changed;
    uint64_t cap;
    {
        LOCK(m_mutex);
        cap_changed = m_cap_changed;
        m_cap_changed = false;
        cap = m_cap;
    }
    const Clock::time_point time = Clock::now();
    if (!now && !cap_changed && time < w.next_measure && w.written_since_measure < m_hooks.measure_after_bytes) return false;
    w.written_since_measure = 0;
    const uint64_t size = m_hooks.file_size ? m_hooks.file_size() : DirectorySize(m_path);
    // What the node's next flush of its coins cache may need, as the node itself reckons it (FLUSH_BYTES_PER_COIN):
    // one short hold of cs_main. A node that shuts down flushes its coins cache for the last time and lets go of it
    // before it stops the record (Shutdown() in init.cpp), and a slow disk may hold this measurement up until then:
    // there is nothing left to flush.
    uint64_t coins = 0;
    WithCsMain(w.next_cs_main, m_hooks.cs_main_slice, [&]() EXCLUSIVE_LOCKS_REQUIRED(cs_main) {
        if (::ChainstateActive().CanFlushToDisk()) coins = ::ChainstateActive().CoinsTip().GetCacheSize();
    });
    const uint64_t needed = NODE_MIN_FREE_BYTES + DISK_MARGIN_BYTES + FLUSH_BYTES_PER_COIN * coins;
    uint64_t free = std::numeric_limits<uint64_t>::max();
    if (m_hooks.free_space) {
        free = m_hooks.free_space();
    } else {
        boost::system::error_code error;
        const fs::space_info space = fs::space(GetDataDir(), error);
        // A volume whose space cannot be read is not taken to be full: the node's own check stops it in time.
        if (!error) free = space.available;
    }
    {
        LOCK(m_mutex);
        m_status.size_bytes = size;
        m_status.disk_needed_bytes = needed;
        m_change.kinds |= RecordChange::STATUS;
    }
    const bool low = free < needed;
    if (low && !w.paused) Log(LogEvent::DISK_LOW, int64_t(free >> 20), int64_t(needed >> 20));
    Pause(low);
    w.next_measure = time + (w.paused ? PAUSED_CHECK_INTERVAL : MEASURE_INTERVAL);
    if (!w.paused && cap > 0 && size > cap) StartTrim(size, cap);
    return true;
}

void Record::StartTrim(uint64_t size, uint64_t cap)
{
    WorkerState& w = *m_w;
    // Not while a trim is under way or its clean-up is owed (the rules above).
    if (w.trim_target || w.trim_owed || w.erase_below || !w.plan.empty() || !w.plan_left.empty() || !w.compact.empty()) return;
    // The oldest heights go, down to TRIM_TARGET_PERCENT of the limit counted in the record's own bytes, scaled by
    // how much more the files hold (old data, tombstones, the log), so that the loop stops on a number it controls and
    // not on the file size, which shrinks only when the database compacts.
    const double ratio = w.stats.logical_bytes > 0 ? std::max(1.0, double(size) / double(w.stats.logical_bytes)) : 1.0;
    w.trim_target = uint64_t(double(cap) * TRIM_TARGET_PERCENT / 100.0 / ratio);
    w.trim_cap = cap;
    w.trim_from = std::max(w.floor, 0);
    w.trim_next = w.trim_from;
    w.trim_bytes = 0;
    w.trim_floor = w.floor;
}

bool Record::TrimStep()
{
    WorkerState& w = *m_w;
    if (!w.trim_target) return false;
    const uint64_t target = *w.trim_target;
    // A limit raised or taken away before the floor is written removes nothing.
    const auto given_up = [&] {
        const uint64_t cap = WITH_LOCK(m_mutex, return m_cap);
        return cap == 0 || cap > w.trim_cap;
    };
    if (given_up()) {
        w.trim_target.reset();
        return true;
    }
    // The floor: block entry by block entry from the oldest, the heights whose bytes must go for the record's count
    // of its bytes to be at the target, for at most BACKFILL_STEP_TIME a step. Heights above the record's tip are
    // not a trim's to take (rows left there at heights the record does not cover go with the stale rows): the floor
    // never rises above the tip's next height.
    const int32_t tip = w.TipHeight();
    Reader reader(*this, w.db);
    const Clock::time_point deadline = Clock::now() + BACKFILL_STEP_TIME;
    bool found = false;
    while (!found && Clock::now() < deadline) {
        std::vector<std::pair<int32_t, BlockMeta>> entries;
        bool cut;
        reader.BlockEntries(w.trim_next, tip, entries, cut);
        for (const auto& entry : entries) {
            if (w.stats.logical_bytes - std::min(w.stats.logical_bytes, w.trim_bytes) <= target) break;
            w.trim_bytes += entry.second.logical_bytes;
            w.trim_floor = entry.first + 1;
            w.trim_next = entry.first + 1;
        }
        // At the target, or no block entry is left up to the tip: nothing more can go.
        found = w.stats.logical_bytes - std::min(w.stats.logical_bytes, w.trim_bytes) <= target || !cut;
    }
    if (!found) return true;
    w.trim_target.reset();
    if (given_up()) return true;
    const int32_t old_floor = w.floor;
    const int32_t floor = std::min(w.trim_floor, tip + 1);
    if (floor <= old_floor) return true;
    // One batch raises the floor, and the removal counter with it, once for the whole trim. Every height below the
    // new floor stops being visible, with rows or without: listeners hear of the range from the lowest covered
    // height to the floor's last. The rows below it are erased in the steps after, which readers cannot see.
    Batch batch(*w.db, BatchInfo::Kind::TRIM);
    for (const HeightRange& range : w.coverage.Ranges()) {
        if (range.lo > floor - 1) break;
        if (range.hi < std::max(old_floor, 0)) continue;
        Extend(batch.removed, std::max({range.lo, old_floor, 0}), std::min({range.hi, floor - 1, tip}));
    }
    w.floor = floor;
    w.coverage.RemoveBelow(floor);
    w.unreadable.RemoveBelow(floor);
    w.unreadable_now.RemoveBelow(floor);
    w.pruned.RemoveBelow(floor);
    w.skipped.RemoveBelow(floor);
    w.undo_failed.erase(w.undo_failed.begin(), w.undo_failed.lower_bound(floor));
    if (w.walk && *w.walk < floor) w.walk.reset();
    batch.info.uncovers = true;
    batch.coverage_changed = true;
    // The clean-up is owed from this batch on, also across a restart.
    w.meta.flags |= RECORD_TRIM_OWED;
    batch.batch.Write(uint8_t{prefix::META}, w.meta);
    w.trim_owed = true;
    if (!WriteBatch(batch)) return false;
    Log(LogEvent::TRIMMED, w.floor, int64_t(WITH_LOCK(m_mutex, return m_status.size_bytes)), int64_t(w.trim_cap));
    w.erase_below = true;
    w.erase_from = w.trim_from;
    w.erased_below = 0;
    return true;
}

bool Record::EraseBelowFloorStep()
{
    WorkerState& w = *m_w;
    if (!w.erase_below) return false;
    // Each height with all its keys, from the oldest, in slices of at most BACKFILL_STEP_TIME and TRIM_SLICE_BYTES.
    // No snapshot with the current removal counter shows these heights, so the batches do not raise it.
    Batch batch(*w.db, BatchInfo::Kind::TRIM);
    Reader reader(*this, w.db);
    const Clock::time_point deadline = Clock::now() + BACKFILL_STEP_TIME;
    const auto slice_full = [&] { return Clock::now() >= deadline || batch.batch.SizeEstimate() >= TRIM_SLICE_BYTES; };
    bool done = false;
    while (!done && !slice_full()) {
        std::vector<std::pair<int32_t, BlockMeta>> entries;
        bool cut;
        reader.BlockEntries(w.erase_from, w.floor - 1, entries, cut);
        if (entries.empty()) done = true;
        for (const auto& entry : entries) {
            if (slice_full()) break;
            EraseHeight(batch, entry.first, entry.second);
            w.erase_from = entry.first + 1;
            ++w.erased_below;
        }
    }
    if (batch.stats_changed && !WriteBatch(batch)) return false;
    if (!done) return true;
    w.erase_below = false;
    // The erased keys take space until the database compacts them: plan it, a prefix of keys a step.
    if (w.trim_owed || w.erased_below > 0) {
        w.plan = {prefix::BLOCK, prefix::PROOF, prefix::ROW, prefix::PIECE, prefix::TX, prefix::SPENT, prefix::PENDING, prefix::TXID};
    }
    return true;
}

bool Record::PlanCompactionStep()
{
    WorkerState& w = *m_w;
    if (w.plan_left.empty()) {
        if (w.plan.empty()) return false;
        w.plan_prefix = w.plan.front();
        w.plan.pop_front();
        // The transactions' keys are ordered by txid, not by height, so erased ones are spread over all of them:
        // their ranges are of the first two bytes of the txid. The heights' keys: below the floor, from where the
        // trim began (from 0 after a restart).
        const HeightRange all = w.plan_prefix == prefix::TXID ? HeightRange{0, 0xffff} : HeightRange{std::min(w.trim_from, w.floor - 1), w.floor - 1};
        if (all.lo <= all.hi) w.plan_left.push_back(all);
    }
    const uint8_t p = w.plan_prefix;
    const auto key = [p](int64_t value) {
        if (p == prefix::TXID) {
            return value > 0xffff ? std::vector<unsigned char>{uint8_t(prefix::TXID + 1)} :
                                    std::vector<unsigned char>{prefix::TXID, uint8_t(value >> 8), uint8_t(value & 0xff)};
        }
        return value > std::numeric_limits<int32_t>::max() ? std::vector<unsigned char>{uint8_t(p + 1)} :
                                                             KeyBytes(HeightKey(p, int32_t(value)));
    };
    const auto estimate = [&](HeightRange piece) {
        return uint64_t(w.db->EstimateSize(RawBytes{key(piece.lo)}, RawBytes{key(int64_t{piece.hi} + 1)}));
    };
    std::vector<HeightRange> pieces;
    const size_t estimates = CompactionPiecesStep(w.plan_left, m_hooks.compact_piece_bytes, estimate, PLAN_ESTIMATES_A_STEP, pieces);
    for (const HeightRange& piece : pieces) w.compact.emplace_back(key(piece.lo), key(int64_t{piece.hi} + 1));
    if (m_hooks.planned) m_hooks.planned(estimates);
    return true;
}

bool Record::CompactStep()
{
    WorkerState& w = *m_w;
    if (w.compact.empty()) return false;
    // One piece; the worker writes the node's blocks between two pieces. A piece of COMPACT_PIECE_BYTES takes about
    // 0.1 to 0.5 seconds on a solid-state disk (the database rewrites what the piece overlaps), which is as long as
    // the node's blocks wait.
    const std::pair<std::vector<unsigned char>, std::vector<unsigned char>> piece = std::move(w.compact.front());
    w.compact.pop_front();
    if (m_hooks.compacting) {
        m_hooks.compacting(piece.first, piece.second, w.db->EstimateSize(RawBytes{piece.first}, RawBytes{piece.second}));
    }
    w.db->CompactRange(RawBytes{piece.first}, RawBytes{piece.second});
    if (!w.compact.empty()) return true;
    // The last piece: the clean-up is done, and the mark goes. Then the files are measured again; still over the
    // limit, the next trim takes the new ratio.
    if (w.trim_owed) {
        Batch batch(*w.db, BatchInfo::Kind::TRIM_DONE);
        w.meta.flags &= ~uint32_t{RECORD_TRIM_OWED};
        batch.batch.Write(uint8_t{prefix::META}, w.meta);
        if (!WriteBatch(batch)) return false;
        w.trim_owed = false;
    }
    Measure(true);
    return true;
}

bool Record::EraseStaleStep()
{
    WorkerState& w = *m_w;
    // Once a run, after the node's initial download and once every height has been read or given its reason: rows
    // left at heights the record does not cover (a reorganisation or -reindex while it was not running, a block
    // that left the chain) could become visible only by being written again. Rows at every height skipped in this
    // run stay (a range that left coverage because the list of covered ranges was full, a run skipped because the
    // list of covered or of unreadable ranges was full, or by the safety net of the list of gaps): they are their
    // blocks' rows, and those heights, too, are tried again at the next start.
    if (w.stale_done || w.has_pending || !w.reads.empty() || WITH_LOCK(m_mutex, return m_initial_download)) return false;
    Batch batch(*w.db, BatchInfo::Kind::STALE);
    Reader reader(*this, w.db);
    std::vector<std::pair<int32_t, BlockMeta>> entries;
    bool cut;
    reader.BlockEntries(w.stale_from, std::numeric_limits<int32_t>::max(), entries, cut);
    for (const auto& entry : entries) {
        // The test is "not covered", which is not the same as "not visible". After a start at which the node was
        // behind the record's tip on the same branch (Open), the record still covers the heights above the node's
        // tip. No reader sees them, but the stored coverage and tip locator go on naming them, and a later start on
        // the longer chain shows them again without reading their blocks: their rows have to be there then.
        if (!w.coverage.Contains(entry.first) && !w.skipped.Contains(entry.first)) {
            EraseHeight(batch, entry.first, entry.second);
            ++w.stale_erased;
        }
        w.stale_from = entry.first == std::numeric_limits<int32_t>::max() ? entry.first : entry.first + 1;
    }
    if (!cut) {
        w.stale_done = true;
        if (w.stale_erased > 0) Log(LogEvent::STALE_ERASED, int64_t(w.stale_erased));
    }
    if ((batch.info.erases || batch.info.erases_hidden) && !WriteBatch(batch)) return false;
    return !entries.empty();
}

bool Record::SyncIfOwed()
{
    WorkerState& w = *m_w;
    if (!w.sync_owed || Clock::now() - w.last_sync < PRUNED_SYNC_INTERVAL) return false;
    // Nothing else is written: an empty batch with the tip locator, synced, makes what was written before durable.
    Batch batch(*w.db, BatchInfo::Kind::SYNC);
    batch.live = w.LocatorFitsTip();
    return WriteBatch(batch);
}

bool Record::setMaxSize(uint64_t max_size_bytes)
{
    constexpr uint64_t MIB{uint64_t{1} << 20};
    if (max_size_bytes != 0 && (max_size_bytes < uint64_t(MIN_MAX_SIZE_MIB) * MIB || max_size_bytes > uint64_t(MAX_MAX_SIZE_MIB) * MIB)) {
        return false;
    }
    {
        LOCK(m_mutex);
        if (!m_loaded || m_stopping) return false;
        m_cap = max_size_bytes;
        m_status.cap_bytes = max_size_bytes;
        // The worker measures the files at once and trims when they are over the new limit.
        m_cap_changed = true;
        m_change.kinds |= RecordChange::STATUS;
    }
    m_work_cv.notify_all();
    return true;
}

} // namespace opreturn
