// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <test/util/opreturn.h>

#include <crypto/common.h>
#include <interfaces/handler.h>
#include <logging.h>
#include <opreturn/coverage.h>
#include <opreturn/format.h>
#include <opreturn/names.h>
#include <opreturn/script.h>
#include <script/script.h>
#include <uint256.h>

#include <algorithm>
#include <cstdlib>
#include <future>
#include <iostream>
#include <iterator>
#include <limits>
#include <random>
#include <stdexcept>
#include <thread>

namespace opreturn {
namespace test {

const std::string HOSTILE_MARKER{"zqhostilemarkerzq"};

std::vector<unsigned char> OneDataPush(Span<const unsigned char> data)
{
    std::vector<unsigned char> script{OP_RETURN};
    const size_t size = data.size();
    if (size < OP_PUSHDATA1) {
        script.push_back(uint8_t(size));
    } else if (size <= 0xff) {
        script.push_back(OP_PUSHDATA1);
        script.push_back(uint8_t(size));
    } else if (size <= 0xffff) {
        script.push_back(OP_PUSHDATA2);
        for (int i = 0; i < 2; ++i) script.push_back(uint8_t(size >> (8 * i)));
    } else {
        script.push_back(OP_PUSHDATA4);
        for (int i = 0; i < 4; ++i) script.push_back(uint8_t(size >> (8 * i)));
    }
    script.insert(script.end(), data.begin(), data.end());
    return script;
}

std::vector<unsigned char> MakeScript(size_t size, int fill, uint32_t seed)
{
    if (size < 1) throw std::invalid_argument("an OP_RETURN script has at least one byte");
    std::vector<unsigned char> script{OP_RETURN};
    if (size == 1) return script;
    // The smallest push header that leaves exactly the rest for the data: 1 byte for up to 75 data bytes, then 2,
    // 3 and 5 bytes for OP_PUSHDATA1, OP_PUSHDATA2 and OP_PUSHDATA4.
    size_t header = 0;
    size_t data = 0;
    for (const size_t h : {size_t{1}, size_t{2}, size_t{3}, size_t{5}}) {
        if (size < 1 + h) break;
        const size_t limit = h == 1 ? 75 : h == 2 ? 0xff : h == 3 ? 0xffff : SIZE_MAX;
        if (size - 1 - h <= limit) {
            header = h;
            data = size - 1 - h;
            break;
        }
    }
    if (header == 1) {
        script.push_back(uint8_t(data)); // OP_0 when there is no data
    } else if (header == 2) {
        script.push_back(OP_PUSHDATA1);
        script.push_back(uint8_t(data));
    } else if (header == 3) {
        script.push_back(OP_PUSHDATA2);
        for (int i = 0; i < 2; ++i) script.push_back(uint8_t(data >> (8 * i)));
    } else {
        script.push_back(OP_PUSHDATA4);
        for (int i = 0; i < 4; ++i) script.push_back(uint8_t(data >> (8 * i)));
    }
    if (fill >= 0) {
        script.resize(script.size() + data, uint8_t(fill));
    } else {
        std::mt19937 rng(seed);
        for (size_t i = 0; i < data; ++i) script.push_back(uint8_t(rng()));
    }
    if (script.size() != size) throw std::logic_error("MakeScript");
    return script;
}

CMutableTransaction MakeOpReturnTx(const std::vector<std::vector<unsigned char>>& scripts, bool coinbase)
{
    CMutableTransaction tx;
    tx.vin.resize(1);
    if (coinbase) {
        tx.vin[0].prevout.SetNull();
        tx.vin[0].scriptSig = CScript() << OP_0 << OP_0;
    } else {
        tx.vin[0].prevout = COutPoint(uint256::ONE, 0);
    }
    for (const std::vector<unsigned char>& script : scripts) {
        tx.vout.emplace_back(0, CScript(script.begin(), script.end()));
    }
    return tx;
}

std::vector<HostileSample> HostileCorpus()
{
    const std::string m = HOSTILE_MARKER;
    const auto sample = [](std::string name, const std::string& text, bool utf8) {
        return HostileSample{std::move(name), std::vector<unsigned char>(text.begin(), text.end()), utf8};
    };
    return {
        sample("markup", "<script>alert(1)</script>" + m, true),
        sample("link", "<a href=\"javascript:void(0)\">" + m + "</a>", true),
        sample("terminal escapes", "\x1b[2J\x1b[H" + m + "\x07", true),
        sample("terminal link", "\x1b]8;;ferrite:example\x1b\\" + m + "\x1b]8;;\x1b\\", true),
        sample("direction override", "\xe2\x80\xae" + m + "\xe2\x80\xac", true),
        sample("direction isolate", "\xe2\x81\xa6" + m + "\xe2\x81\xa9", true),
        sample("invisible", "\xe2\x80\x8b" + m + "\xe2\x80\x8d\xef\xbb\xbf", true),
        sample("nul", m + std::string(1, '\0') + m, true),
        sample("forged log line", m + "\r\n" + std::string(LOG_PREFIX) + " state FAILED\n", true),
        sample("format directives", "%s%n%x%d" + m, true),
        sample("overlong", m + "\xc0\xaf", false),
        sample("surrogate", m + "\xed\xa0\x80", false),
        sample("above U+10FFFF", m + "\xf4\x90\x80\x80", false),
        sample("lone continuation byte", m + "\x80", false),
        sample("cut sequence", m + "\xe2\x82", false),
    };
}

LogLines::LogLines()
{
    m_callback = LogInstance().PushBackCallback([this](const std::string& line) {
        LOCK(m_mutex);
        m_lines.push_back(line);
    });
}

LogLines::~LogLines()
{
    LogInstance().DeleteCallback(m_callback);
}

std::vector<std::string> LogLines::Lines() const
{
    LOCK(m_mutex);
    return m_lines;
}

std::vector<std::string> LogLines::Containing(const std::string& text) const
{
    std::vector<std::string> found;
    for (const std::string& line : Lines()) {
        if (line.find(text) != std::string::npos) found.push_back(line);
    }
    return found;
}

namespace {

/**
 * The view a read with these limits gives, as Record::ReadTransaction cuts it: the script of each row is cut to
 * max_row_script bytes; the scripts of spent coins longer than SPENT_SCRIPT_INLINE_SIZE are given in input order
 * while they come to at most max_spent_script bytes in all, and the first one that does not fit and every later one
 * are left out. Shorter spent scripts and the scripts of outputs that are not rows are given whole. A size the view
 * already holds is kept when it is larger than the script it was given with.
 */
TxView CutView(TxView view, size_t max_row_script, size_t max_spent_script)
{
    size_t spent_bytes = 0;
    bool spent_cut = false;
    for (TxInView& in : view.vin) {
        if (in.spent_state != SpentState::KNOWN) continue;
        CScript& script = in.spent.out.scriptPubKey;
        in.spent_script_size = std::max(in.spent_script_size, uint32_t(script.size()));
        if (script.size() <= SPENT_SCRIPT_INLINE_SIZE) continue;
        if (!spent_cut && script.size() <= max_spent_script - spent_bytes) {
            spent_bytes += script.size();
        } else {
            spent_cut = true;
            script.clear();
        }
    }
    for (TxOutView& out : view.vout) {
        out.script_size = std::max(out.script_size, uint32_t(out.script.size()));
        if (out.is_row && out.script.size() > max_row_script) {
            out.script = CScript(out.script.begin(), out.script.begin() + max_row_script);
        }
    }
    return view;
}

//! Calls `fn` and drops what it throws, as the record does with a listener.
template <typename Fn>
void CallDroppingExceptions(const Fn& fn)
{
    try {
        fn();
    } catch (...) {
    }
}

} // namespace

struct FakeRecord::ListenerSet {
    Mutex mutex;
    uint64_t next_id GUARDED_BY(mutex){0};
    std::map<uint64_t, std::function<void(const RecordChange&)>> changed GUARDED_BY(mutex);

    bool Registered(uint64_t id) EXCLUSIVE_LOCKS_REQUIRED(mutex) { return changed.count(id); }
};

bool FakeRecord::StillRegistered(const std::weak_ptr<ListenerSet>& weak, uint64_t id)
{
    const std::shared_ptr<ListenerSet> listeners = weak.lock();
    if (!listeners) return false;
    LOCK(listeners->mutex);
    return listeners->Registered(id);
}

FakeRecord::FakeRecord() : m_listeners(std::make_shared<ListenerSet>())
{
    Show({});
}

void FakeRecord::AddRow(const RowKey& key, const std::vector<unsigned char>& script, const TxBrief& tx)
{
    RowView row;
    row.key = key;
    const ParsedScript parsed = ParseOpReturn(script, PARSE_FACTS);
    row.flags = parsed.flags;
    row.data_size = uint32_t(parsed.data_size);
    row.tx = tx;
    AddView(std::move(row), script);
}

void FakeRecord::AddView(RowView row, const std::vector<unsigned char>& script)
{
    row.script_size = uint32_t(script.size());
    row.script_prefix = script;
    LOCK(m_mutex);
    const RowKey key = row.key;
    m_rows[key] = Entry{std::move(row), script};
}

void FakeRecord::Show(std::vector<HeightRange> coverage, int32_t floor, int32_t live_tip)
{
    HeightSet set;
    if (!HeightSet::FromRanges(coverage, set)) throw std::invalid_argument("FakeRecord::Show: ranges not canonical");
    if (set.RangeCount() > MAX_COVERAGE_RANGES) {
        throw std::invalid_argument("FakeRecord::Show: more than MAX_COVERAGE_RANGES ranges");
    }
    if (live_tip < 0 && !set.Empty()) live_tip = set.Ranges().back().hi;
    auto v = std::make_shared<Visibility>();
    v->floor = floor;
    v->live_tip = live_tip;
    v->coverage = std::make_shared<const std::vector<HeightRange>>(set.Ranges());
    LOCK(m_mutex);
    std::vector<GapRange> gaps = MakeGaps(set, floor, live_tip);
    if (gaps.size() > MAX_GAP_RANGES) throw std::invalid_argument("FakeRecord::Show: more than MAX_GAP_RANGES gaps");
    v->gaps = std::make_shared<const std::vector<GapRange>>(std::move(gaps));
    if (live_tip >= 0) v->live_tip_hash = BlockAt(live_tip).hash;
    v->removals = m_removals;
    v->generation = ++m_generation;
    m_visibility = v;
}

void FakeRecord::RaiseRemovals()
{
    LOCK(m_mutex);
    ++m_removals;
}

void FakeRecord::FailRow(const RowKey& key)
{
    LOCK(m_mutex);
    m_fail_rows.emplace(key.height, key.n);
}

void FakeRecord::FailScript(const RowKey& key)
{
    LOCK(m_mutex);
    m_fail_scripts.emplace(key.height, key.n);
}

void FakeRecord::FailNext(Read read, size_t count)
{
    LOCK(m_mutex);
    m_fail_next[read] += count;
}

void FakeRecord::Repair(const RowKey& key)
{
    LOCK(m_mutex);
    m_fail_rows.erase({key.height, key.n});
    m_fail_scripts.erase({key.height, key.n});
}

void FakeRecord::BeforeRead(std::function<void(const VisibilityRef&)> fn)
{
    LOCK(m_mutex);
    m_before_read = std::move(fn);
}

std::vector<VisibilityRef> FakeRecord::ReadSnapshots() const
{
    LOCK(m_mutex);
    return m_read_snapshots;
}

uint64_t FakeRecord::ReadErrors() const
{
    LOCK(m_mutex);
    return m_read_errors;
}

void FakeRecord::EraseRows(HeightRange heights)
{
    LOCK(m_mutex);
    if (heights.lo > heights.hi) return;
    // Rows and transaction views go, as the record's batch erases them; the block facts are the chain's and stay.
    m_rows.erase(m_rows.lower_bound({heights.lo, 0}),
                 m_rows.upper_bound({heights.hi, std::numeric_limits<uint32_t>::max()}));
    m_txs.erase(m_txs.lower_bound({heights.lo, 0}),
                m_txs.upper_bound({heights.hi, std::numeric_limits<uint32_t>::max()}));
}

void FakeRecord::SetBlock(int32_t height, const uint256& hash, uint32_t time)
{
    if (hash.IsNull()) throw std::invalid_argument("FakeRecord::SetBlock: a block hash is never null");
    LOCK(m_mutex);
    m_blocks[height] = Block{hash, time};
}

uint256 FakeRecord::BlockHash(int32_t height)
{
    // The height in the first four bytes, and a last byte that is never 0, so that no height gives the null hash.
    uint256 hash;
    WriteLE32(hash.begin(), uint32_t(height));
    *(hash.end() - 1) = 0xfb;
    return hash;
}

void FakeRecord::AddTransaction(const TxView& tx)
{
    LOCK(m_mutex);
    m_txs[{tx.key.height, tx.key.txpos}] = tx;
}

void FakeRecord::SetGapReason(HeightRange range, GapReason reason)
{
    if (range.lo < 0 || range.lo > range.hi) throw std::invalid_argument("FakeRecord::SetGapReason: no heights");
    LOCK(m_mutex);
    // Cut every range that overlaps `range` down to its parts outside it, then add `range` unless it is PENDING,
    // which is the reason of every height no range names.
    // The ranges that can overlap it start at the last one that begins at or below range.lo.
    std::vector<GapRange> outside;
    auto it = m_gap_reasons.upper_bound(range.lo);
    if (it != m_gap_reasons.begin()) --it;
    while (it != m_gap_reasons.end() && it->second.lo <= range.hi) {
        const GapRange old = it->second;
        if (old.hi < range.lo) {
            ++it;
            continue;
        }
        it = m_gap_reasons.erase(it);
        if (old.lo < range.lo) outside.push_back({old.lo, range.lo - 1, old.reason});
        if (old.hi > range.hi) outside.push_back({range.hi + 1, old.hi, old.reason});
    }
    for (const GapRange& part : outside) m_gap_reasons[part.lo] = part;
    if (reason != GapReason::PENDING) m_gap_reasons[range.lo] = GapRange{range.lo, range.hi, reason};
}

void FakeRecord::SetState(State state, FailReason reason)
{
    if ((state == State::FAILED) == (reason == FailReason::NONE)) {
        throw std::invalid_argument("FakeRecord::SetState: a fail reason goes with FAILED, and only with it");
    }
    LOCK(m_mutex);
    // Reads find nothing from now on: the counter goes first, as the record raises it before it closes its files,
    // so that a reader that read with an older snapshot learns that its result no longer holds. Then the empty
    // snapshot that carries the new value, as the record publishes when its files are closed: a reader that takes
    // it passes its removal check, and holds no row.
    const bool closing = (state == State::OFF || state == State::STOPPED) && !Closed();
    if (closing) {
        ++m_removals;
        auto empty = std::make_shared<Visibility>();
        empty->coverage = std::make_shared<const std::vector<HeightRange>>();
        empty->gaps = std::make_shared<const std::vector<GapRange>>();
        empty->removals = m_removals;
        empty->generation = ++m_generation;
        m_visibility = empty;
    }
    // A record that fails publishes what it shows with the counter's value: a failure during a removal (the
    // counter raised for a batch that never reached the files) would otherwise leave every reader's check failing
    // for good, while what the record wrote stays readable.
    if (state == State::FAILED && m_state != State::FAILED) {
        auto failed = std::make_shared<Visibility>(*m_visibility);
        failed->removals = m_removals;
        failed->generation = ++m_generation;
        m_visibility = failed;
    }
    m_state = state;
    m_reason = reason;
}

void FakeRecord::EditStatus(const std::function<void(RecordStatus&)>& edit)
{
    // The test's code runs without the fake's lock, so that it may call the fake.
    RecordStatus status = WITH_LOCK(m_mutex, return m_status);
    edit(status);
    LOCK(m_mutex);
    m_status = status;
}

std::vector<FakeRecord::Request> FakeRecord::Requests() const
{
    LOCK(m_mutex);
    return m_requests;
}

void FakeRecord::Notify(RecordChange change)
{
    change.generation = WITH_LOCK(m_mutex, return m_visibility->generation);
    std::vector<Call> calls;
    {
        LOCK(m_listeners->mutex);
        const std::weak_ptr<ListenerSet> weak = m_listeners;
        for (const auto& listener : m_listeners->changed) {
            const uint64_t id = listener.first;
            const std::function<void(const RecordChange&)> fn = listener.second;
            calls.push_back(Call{[weak, id] { return StillRegistered(weak, id); }, [fn, change] { fn(change); }});
        }
    }
    MakeCalls("Notify", std::move(calls));
}

size_t FakeRecord::Listeners() const
{
    LOCK(m_listeners->mutex);
    return m_listeners->changed.size();
}

void FakeRecord::BeforeCalls(std::function<void()> hook)
{
    LOCK(m_mutex);
    m_before_calls = std::move(hook);
}

void FakeRecord::MakeCalls(const char* member, std::vector<Call> calls)
{
    // The test's hook runs here, on the test's thread, while the calls it may release have begun.
    std::function<void()> hook;
    WITH_LOCK(m_mutex, hook.swap(m_before_calls));
    if (hook) hook();
    std::vector<bool> begun;
    for (const Call& call : calls) begun.push_back(!call.wanted());
    // A thread of the fake's own makes the calls, so that no call is made on the test's thread (a page's listener
    // that touched the page directly would pass here and fail with the record). The test waits for it, and so stays
    // sequential. What the calls captured is destroyed on that thread, as with the record's threads.
    std::promise<void> ended;
    std::future<void> calls_ended = ended.get_future();
    std::thread caller([&calls, &begun, &ended] {
        for (size_t i = 0; i < calls.size(); ++i) {
            if (begun[i] || calls[i].wanted()) CallDroppingExceptions(calls[i].make);
        }
        calls.clear();
        ended.set_value();
    });
    // A callback that waits for the test's thread would wait for ever, and the run would hang without a word: the
    // program ends instead, with a message that names the member.
    if (calls_ended.wait_for(CALLS_DEADLINE) != std::future_status::ready) {
        std::cerr << "FakeRecord::" << member << ": its calls have not ended after " << CALLS_DEADLINE.count()
                  << " seconds; does a listener or `done` wait for the test's thread?" << std::endl;
        std::abort();
    }
    caller.join();
}

VisibilityRef FakeRecord::Use(const VisibilityRef& given)
{
    std::function<void(const VisibilityRef&)> before;
    VisibilityRef v;
    {
        LOCK(m_mutex);
        before = m_before_read;
        v = given ? given : m_visibility;
    }
    if (before) before(v);
    LOCK(m_mutex);
    m_read_snapshots.push_back(v);
    return v;
}

RowView FakeRecord::View(const Entry& entry, size_t max_script)
{
    RowView row = entry.row;
    row.script_prefix.assign(entry.script.begin(),
                             entry.script.begin() + std::min({entry.script.size(), max_script, size_t{SCRIPT_HEAD_SIZE}}));
    return row;
}

FakeRecord::Block FakeRecord::BlockAt(int32_t height) const
{
    const auto it = m_blocks.find(height);
    return it != m_blocks.end() ? it->second : Block{BlockHash(height), 0};
}

std::vector<GapRange> FakeRecord::MakeGaps(const HeightSet& coverage, int32_t floor, int32_t live_tip) const
{
    std::vector<GapRange> gaps;
    if (live_tip < 0) return gaps;
    // Adds heights lo to hi with a reason, joined to the last gap when it ends right below lo with the same reason.
    const auto add = [&](int64_t lo, int64_t hi, GapReason reason) {
        if (lo > hi) return;
        if (!gaps.empty() && gaps.back().reason == reason && int64_t{gaps.back().hi} + 1 == lo) {
            gaps.back().hi = int32_t(hi);
        } else {
            gaps.push_back(GapRange{int32_t(lo), int32_t(hi), reason});
        }
    };
    for (const HeightRange& run : coverage.Missing({std::max(floor, 0), live_tip})) {
        // The heights of the run that SetGapReason named have its reason; the others are PENDING.
        int64_t next = run.lo;
        auto it = m_gap_reasons.upper_bound(run.lo);
        if (it != m_gap_reasons.begin()) --it;
        for (; it != m_gap_reasons.end() && it->second.lo <= run.hi; ++it) {
            const GapRange& named = it->second;
            if (named.hi < run.lo) continue;
            const int32_t lo = std::max(named.lo, run.lo);
            const int32_t hi = std::min(named.hi, run.hi);
            add(next, int64_t{lo} - 1, GapReason::PENDING);
            add(lo, hi, named.reason);
            next = int64_t{hi} + 1;
        }
        add(next, run.hi, GapReason::PENDING);
    }
    return gaps;
}

State FakeRecord::ReportedState() const
{
    if (m_state != State::RUNNING && m_state != State::BACKFILLING) return m_state;
    const bool pending = std::any_of(m_visibility->gaps->begin(), m_visibility->gaps->end(),
                                     [](const GapRange& gap) { return gap.reason == GapReason::PENDING; });
    return pending ? State::BACKFILLING : State::RUNNING;
}

bool FakeRecord::Closed() const
{
    return m_state == State::OFF || m_state == State::STOPPED;
}

bool FakeRecord::TakeFailure(Read read)
{
    const auto it = m_fail_next.find(read);
    if (it == m_fail_next.end() || it->second == 0) return false;
    --it->second;
    ++m_read_errors;
    return true;
}

void FakeRecord::List(Request request)
{
    using Kind = Request::Kind;
    const bool stopped = m_state == State::STOPPED;
    switch (request.kind) {
    case Kind::START_OPTIONS:
        // The record takes its start options until init's load() begins; node_known says that it has.
        request.ignored = m_status.node_known || stopped;
        break;
    case Kind::RECORD_ENABLED:
        request.ignored = !m_status.node_known || stopped || m_state == State::FAILED;
        break;
    case Kind::REBUILD:
        request.ignored = !m_status.node_known || stopped;
        break;
    case Kind::MAX_SIZE: // setMaxSize sets `ignored` itself, from what it returns
        break;
    }
    m_requests.push_back(request);
}

RecordStatus FakeRecord::getStatus()
{
    LOCK(m_mutex);
    RecordStatus status = m_status;
    const Visibility& v = *m_visibility;
    status.state = ReportedState();
    status.reason = m_reason;
    status.live_tip = v.live_tip;
    status.live_tip_hash = v.live_tip_hash;
    status.floor = v.floor;
    status.coverage = v.coverage;
    status.backfill_height = -1;
    for (const GapRange& gap : *v.gaps) {
        if (gap.reason == GapReason::PENDING) status.backfill_height = gap.hi;
    }
    // The lowest visible height: the first covered height at or above the floor (and 0), if it is not above the tip.
    status.oldest_visible = -1;
    status.oldest_visible_time = 0;
    for (const HeightRange& range : *v.coverage) {
        const int32_t lowest = std::max({range.lo, v.floor, 0});
        if (lowest > range.hi) continue;
        if (lowest <= v.live_tip) {
            status.oldest_visible = lowest;
            status.oldest_visible_time = BlockAt(lowest).time;
        }
        break;
    }
    status.rows = m_rows.size();
    status.read_errors = m_read_errors;
    status.generation = v.generation;
    return status;
}

VisibilityRef FakeRecord::getVisibility()
{
    LOCK(m_mutex);
    return m_visibility;
}

uint64_t FakeRecord::getRemovals()
{
    LOCK(m_mutex);
    return m_removals;
}

RowBatch FakeRecord::readRows(const RowRequest& request)
{
    const VisibilityRef v = Use(request.visibility);
    RowBatch out;
    out.next = request.from;
    out.generation = v ? v->generation : 0;
    if (!v || !v->coverage) {
        out.end = true;
        return out;
    }
    if (request.max_rows == 0) return out;
    const int32_t lowest = std::max({request.heights.lo, v->floor, 0});
    const int32_t highest = std::min(request.heights.hi, v->live_tip);
    LOCK(m_mutex);
    if (Closed()) {
        out.end = true;
        return out;
    }
    if (TakeFailure(Read::ROWS)) {
        out.failed = true;
        return out;
    }
    size_t bytes = 0;
    // Adds a row to the batch unless the batch is full; false then, or when the row's read fails.
    const auto take = [&](const Entry& entry) {
        const RowKey& key = entry.row.key;
        if (out.rows.size() >= request.max_rows) return false;
        if (m_fail_rows.count({key.height, key.n})) {
            out.failed = true;
            ++m_read_errors;
            return false;
        }
        const size_t size = std::min(entry.script.size(), std::min(request.max_script, size_t{SCRIPT_HEAD_SIZE})) +
                            entry.row.tx.paid_by.size();
        if (!out.rows.empty() && bytes + size > request.max_bytes) return false;
        bytes += size;
        out.rows.push_back(View(entry, request.max_script));
        out.next = key;
        return true;
    };
    const auto shown = [&](const RowKey& key) {
        return key.height >= lowest && key.height <= highest && v->IsVisible(key.height);
    };
    if (!request.older) {
        for (auto it = m_rows.upper_bound(request.from); it != m_rows.end(); ++it) {
            if (it->first.height > highest) break;
            if (!shown(it->first)) continue;
            if (!take(it->second)) return out;
        }
    } else {
        for (auto it = std::make_reverse_iterator(m_rows.lower_bound(request.from)); it != m_rows.rend(); ++it) {
            if (it->first.height < lowest) break;
            if (!shown(it->first)) continue;
            if (!take(it->second)) return out;
        }
    }
    out.end = true;
    return out;
}

ReadResult FakeRecord::readRow(const RowKey& key, RowView& out, const VisibilityRef& visibility)
{
    const VisibilityRef v = Use(visibility);
    LOCK(m_mutex);
    if (Closed()) return ReadResult::NOT_FOUND;
    if (TakeFailure(Read::ROW)) return ReadResult::FAILED;
    // As the record: a height the snapshot does not show is not read, so it cannot fail.
    if (!v || !v->IsVisible(key.height)) return ReadResult::NOT_FOUND;
    if (m_fail_rows.count({key.height, key.n})) {
        ++m_read_errors;
        return ReadResult::FAILED;
    }
    const auto it = m_rows.find(key);
    if (it == m_rows.end()) return ReadResult::NOT_FOUND;
    out = View(it->second, SCRIPT_HEAD_SIZE);
    return ReadResult::FOUND;
}

ReadResult FakeRecord::readScript(const RowKey& key, size_t offset, size_t max_bytes, std::vector<unsigned char>& out,
                                  const VisibilityRef& visibility)
{
    const VisibilityRef v = Use(visibility);
    out.clear();
    LOCK(m_mutex);
    if (Closed()) return ReadResult::NOT_FOUND;
    if (TakeFailure(Read::SCRIPT)) return ReadResult::FAILED;
    if (!v || !v->IsVisible(key.height)) return ReadResult::NOT_FOUND;
    if (m_fail_rows.count({key.height, key.n}) || m_fail_scripts.count({key.height, key.n})) {
        ++m_read_errors;
        return ReadResult::FAILED;
    }
    const auto it = m_rows.find(key);
    if (it == m_rows.end()) return ReadResult::NOT_FOUND;
    const std::vector<unsigned char>& script = it->second.script;
    if (offset < script.size()) {
        out.assign(script.begin() + offset, script.begin() + offset + std::min(max_bytes, script.size() - offset));
    }
    return ReadResult::FOUND;
}

ReadResult FakeRecord::readTransaction(const TxKey& key, size_t max_row_script, size_t max_spent_script, TxView& out,
                                       const VisibilityRef& visibility)
{
    const VisibilityRef v = Use(visibility);
    LOCK(m_mutex);
    if (Closed()) return ReadResult::NOT_FOUND;
    if (TakeFailure(Read::TRANSACTION)) return ReadResult::FAILED;
    const auto it = m_txs.find({key.height, key.txpos});
    if (!v || !v->IsVisible(key.height) || it == m_txs.end()) return ReadResult::NOT_FOUND;
    out = CutView(it->second, max_row_script, max_spent_script);
    // The block a transaction is read from is the block at its height, as for every read of one snapshot.
    const Block block = BlockAt(key.height);
    out.key = key;
    out.block_hash = block.hash;
    out.block_time = block.time;
    return ReadResult::FOUND;
}

ReadResult FakeRecord::readBlock(int32_t height, BlockView& out, const VisibilityRef& visibility)
{
    const VisibilityRef v = Use(visibility);
    LOCK(m_mutex);
    if (Closed()) return ReadResult::NOT_FOUND;
    if (TakeFailure(Read::BLOCK)) return ReadResult::FAILED;
    if (!v || !v->IsVisible(height)) return ReadResult::NOT_FOUND;
    const auto first = m_rows.lower_bound({height, 0});
    const auto last = m_rows.upper_bound({height, std::numeric_limits<uint32_t>::max()});
    if (first == last) return ReadResult::NOT_FOUND;
    // A transaction is told apart by its position and its txid: rows added with AddRow all have the position 0.
    std::set<std::pair<uint32_t, uint256>> txs;
    uint32_t nrows = 0;
    for (auto it = first; it != last; ++it) {
        txs.emplace(it->second.row.txpos, it->second.row.tx.txid);
        ++nrows;
    }
    const Block block = BlockAt(height);
    BlockView view;
    view.height = height;
    view.hash = block.hash;
    view.time = block.time;
    view.ntx = uint32_t(txs.size());
    view.nrows = nrows;
    out = std::move(view);
    return ReadResult::FOUND;
}

ReadResult FakeRecord::findTransaction(const uint256& txid, TxKey& out, const VisibilityRef& visibility)
{
    const VisibilityRef v = Use(visibility);
    LOCK(m_mutex);
    if (Closed()) return ReadResult::NOT_FOUND;
    if (TakeFailure(Read::FIND_TRANSACTION)) return ReadResult::FAILED;
    if (!v) return ReadResult::NOT_FOUND;
    for (const auto& row : m_rows) {
        if (row.second.row.tx.txid == txid && v->IsVisible(row.first.height)) {
            out = TxKey{row.first.height, row.second.row.txpos};
            return ReadResult::FOUND;
        }
    }
    return ReadResult::NOT_FOUND;
}

ReadResult FakeRecord::findHeightForTime(int64_t time, int32_t& out, const VisibilityRef& visibility)
{
    const VisibilityRef v = Use(visibility);
    LOCK(m_mutex);
    if (Closed()) return ReadResult::NOT_FOUND;
    if (TakeFailure(Read::HEIGHT_FOR_TIME)) return ReadResult::FAILED;
    if (!v) return ReadResult::NOT_FOUND;
    // The visible heights with rows, in height order, and their block times.
    std::vector<std::pair<int32_t, int64_t>> heights;
    for (const auto& row : m_rows) {
        const int32_t height = row.first.height;
        if (!v->IsVisible(height) || (!heights.empty() && heights.back().first == height)) continue;
        heights.emplace_back(height, BlockAt(height).time);
    }
    if (heights.empty() || heights.back().second < time) return ReadResult::NOT_FOUND;
    // A binary search, as the record's: `hi` always has a time at or after `time`, and `lo` only ever moves to just
    // after a height whose time is before it, so the height found has its lower neighbour before `time`.
    size_t lo = 0;
    size_t hi = heights.size() - 1;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (heights[mid].second >= time) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    out = heights[lo].first;
    return ReadResult::FOUND;
}

bool FakeRecord::waitForTip(int)
{
    return false;
}

void FakeRecord::setStartOptions(const Options& options)
{
    LOCK(m_mutex);
    Request request;
    request.kind = Request::Kind::START_OPTIONS;
    request.options = options;
    List(request);
}

void FakeRecord::setRecordEnabled(bool enabled)
{
    LOCK(m_mutex);
    Request request;
    request.kind = Request::Kind::RECORD_ENABLED;
    request.enabled = enabled;
    List(request);
}

bool FakeRecord::setMaxSize(uint64_t max_size_bytes)
{
    constexpr uint64_t MIB{uint64_t{1} << 20};
    LOCK(m_mutex);
    const bool in_range = max_size_bytes == 0 || (max_size_bytes >= uint64_t(MIN_MAX_SIZE_MIB) * MIB &&
                                                  max_size_bytes <= uint64_t(MAX_MAX_SIZE_MIB) * MIB);
    // The record refuses the call before init has loaded it and after it stopped. A reader knows that init has
    // loaded the record once node_known is true, and enables its switches only then; the fake refuses before.
    const bool refused = !in_range || !m_status.node_known || m_state == State::STOPPED;
    Request request;
    request.kind = Request::Kind::MAX_SIZE;
    request.bytes = max_size_bytes;
    request.ignored = refused;
    List(request);
    if (refused) return false;
    // The limit holds from the call on (RecordStatus::cap_bytes); applying it is the worker's work, which the test
    // makes with the calls of the size limit.
    m_status.cap_bytes = max_size_bytes;
    return true;
}

void FakeRecord::requestRebuild()
{
    LOCK(m_mutex);
    Request request;
    request.kind = Request::Kind::REBUILD;
    List(request);
}

std::unique_ptr<interfaces::Handler> FakeRecord::handleChanged(std::function<void(const RecordChange&)> fn)
{
    uint64_t id;
    {
        LOCK(m_listeners->mutex);
        id = m_listeners->next_id++;
        m_listeners->changed.emplace(id, std::move(fn));
    }
    const std::weak_ptr<ListenerSet> weak = m_listeners;
    return interfaces::MakeHandler(std::function<void()>{[weak, id] {
        if (const std::shared_ptr<ListenerSet> listeners = weak.lock()) {
            LOCK(listeners->mutex);
            listeners->changed.erase(id);
        }
    }});
}

} // namespace test
} // namespace opreturn
