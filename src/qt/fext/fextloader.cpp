// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextloader.h>

#include <fext/text.h>
#include <fext/unicode_data.h>
#include <opreturn/script.h>
#include <qt/fext/safeconnect.h>
#include <script/standard.h>
#include <util/threadnames.h>

#include <algorithm>
#include <limits>
#include <string>

#include <QMetaObject>
#include <QObject>

namespace {

using opreturn::ReadResult;
using opreturn::RowKey;

//! The names of the page's methods the relay calls, and of the types they take, as registered with Qt.
const char* const RECORD_CHANGE_METHOD{"onRecordChanged"};
const char* const MEMPOOL_CHANGE_METHOD{"onMempoolChanged"};
const char* const RESULT_METHOD{"onLoaderResult"};
const char* const RECORD_CHANGE_TYPE{"opreturn::RecordChange"};
const char* const RESULT_TYPE{"FextJobResultPtr"};

//! How urgent a kind of job is: the cells on the screen first, then the window brought up to the index (new
//! messages, the hand-over of the unconfirmed ones) and the jumps the user asked for, then the reads that grow the
//! list at its ends or decide its rows again, slice by slice. Lower is more urgent.
int Urgency(FextJob::Kind kind)
{
    switch (kind) {
    case FextJob::Kind::ROWS:
        return 0;
    case FextJob::Kind::REFRESH:
    case FextJob::Kind::FIND:
        return 1;
    case FextJob::Kind::OLDER:
    case FextJob::Kind::NEWER:
    case FextJob::Kind::CHECK:
        return 2;
    }
    return 3;
}

/**
 * Whether one-line display text may show nothing visible: it holds nothing but white space, line symbols and
 * format characters. Only then is the exact test (fext::IsBlank on the multi-line text) worth a second mapping.
 */
bool MayBeBlank(const fext::Mapped& one_line)
{
    for (const uint32_t c : one_line.Text()) {
        if (c == fext::LINE_SYMBOL) continue;
        const fext::unicode::Properties p{fext::unicode::GetProperties(c)};
        if (!p.Has(fext::unicode::WHITE_SPACE) && !p.Has(fext::unicode::FORMAT) && !p.Has(fext::unicode::DEFAULT_IGNORABLE)) return false;
    }
    return true;
}

//! The facts of a transaction that every one of its rows shows.
void SetTransaction(FextRowData& data, const opreturn::TxBrief& tx)
{
    data.txid = tx.txid;
    data.fee = tx.fee;
    data.vsize = tx.vsize;
    data.inputs = tx.n_in;
    data.paid_by_kind = tx.paid_by_kind;
    if (tx.paid_by_kind == opreturn::PaidByKind::SCRIPT) {
        CTxDestination destination;
        if (ExtractDestination(tx.paid_by, destination)) {
            data.paid_by_address = fext::AddressText(destination);
            // A script with an address is short: what the list keeps to mute the payer.
            if (!data.paid_by_address.isEmpty() && tx.paid_by.size() <= fext::MAX_MUTED_SCRIPT_BYTES) data.payer_script = tx.paid_by;
        }
    }
}

//! The hash the message's text is hidden by, under the key of the filter's lists (none without lists).
void SetTextHash(FextRowData& data, Span<const unsigned char> head, uint16_t flags, const fext::RowFilter& filter)
{
    if (!filter.moderation) return;
    const opreturn::ParsedScript parsed{opreturn::ParseOpReturnPrefix(head, flags, opreturn::PARSE_DATA)};
    const Optional<uint64_t> hash{fext::TextHash(filter.moderation->key, parsed.data)};
    data.has_text_hash = bool(hash);
    if (hash) data.text_hash = *hash;
}

/**
 * The message of a script, as the list shows it: the data of the script's head (`head`, the whole script when it
 * is at most SCRIPT_HEAD_SIZE bytes), decoded and mapped by the display rules onto one line, at most
 * PREVIEW_CODE_POINTS code points. Costs time linear in the head, at most 4 KiB.
 */
void SetMessage(FextRowData& data, Span<const unsigned char> head, uint32_t script_size, uint16_t flags)
{
    const opreturn::ParsedScript parsed{opreturn::ParseOpReturnPrefix(head, flags, opreturn::PARSE_DATA)};
    std::vector<uint32_t> decoded;
    fext::DecodeUtf8(parsed.data, decoded);
    const fext::Mapped one_line{fext::DisplayMap(decoded, fext::DisplayMode::ONE_LINE)};
    bool cut{false};
    data.preview = fext::MakeDisplayText(one_line, fext::PREVIEW_CODE_POINTS, &cut);
    data.preview_cut = cut || script_size > head.size();
    if (MayBeBlank(one_line)) {
        // On one line a line break and a line symbol of the message look the same; the multi-line text tells them
        // apart.
        size_t spaces{0};
        if (fext::IsBlank(fext::DisplayMap(decoded, fext::DisplayMode::MULTI_LINE), &spaces)) {
            if (script_size > head.size()) {
                // Only the head of a longer script was read: the rest may hold text, so nothing is claimed of it.
                data.blank_head = true;
                data.head_bytes = uint32_t(parsed.data.size());
            } else {
                data.blank = true;
                data.spaces = spaces;
            }
        }
    }
}

//! The rows the loader made, for the test that a stopped loader makes none.
std::atomic<uint64_t> g_rows_made{0};

/**
 * The row the list shows of what a read returned. It encodes the payer's address with the node's chain parameters,
 * so a loader that was stopped must not call it any more (the program may be ending): every read is followed by a
 * test of the stop flag before its row is made.
 */
FextRowData RowData(const opreturn::RowView& row, const fext::RowFilter& filter)
{
    ++g_rows_made;
    FextRowData data;
    data.height = row.key.height;
    data.time = row.tx.block_time;
    data.vout = row.vout;
    data.flags = row.flags;
    data.data_size = row.data_size;
    data.value = row.value;
    SetTransaction(data, row.tx);
    SetMessage(data, row.script_prefix, row.script_size, row.flags);
    SetTextHash(data, row.script_prefix, row.flags, filter);
    return data;
}

FextRowData UnreadRow(FextRowData::Read read)
{
    FextRowData data;
    data.read = read;
    return data;
}

//! The facts of an unconfirmed output as a row of the index has them, with the head of its script, for the filter.
opreturn::RowView FilterView(const opreturn::MempoolEntry& entry, const opreturn::MempoolOutput& output)
{
    opreturn::RowView view;
    view.key = {-1, 0};
    view.vout = output.vout;
    view.flags = output.flags;
    view.value = output.value;
    view.script_size = output.script_size;
    view.data_size = output.data_size;
    view.script_prefix = output.script_prefix;
    view.tx = entry.tx;
    return view;
}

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
UnconfirmedMatches UnconfirmedRows(const opreturn::MempoolEntry& entry, const fext::RowFilter& filter, const std::atomic<bool>& cancel,
                                   fext::MetTexts* met)
{
    UnconfirmedMatches rows;
    for (const opreturn::MempoolOutput& output : entry.outputs) {
        // Report the limit of this snapshot, even if no row matches. Never count or identify hidden messages.
        if ((filter.text || filter.ascii_only) && output.script_prefix.size() < output.script_size) rows.partial = true;
        const opreturn::RowView view{FilterView(entry, output)};
        // As fext::DecideRow: the row's text is entered into `met` only once every rule has passed.
        Optional<fext::TextToMeet> first;
        if (!fext::PassesRules(view, filter) || !fext::PassesHeadRules(view, filter, met, &first)) continue;
        if (fext::MatchesText(output.script_prefix, output.flags, filter, &cancel) != fext::MatchResult::MATCH) continue;
        if (first) met->Meet(first->text_hash, first->message_id);
        FextRowData data;
        ++g_rows_made;
        data.height = -1;
        data.time = entry.first_seen;
        data.vout = output.vout;
        data.flags = output.flags;
        data.data_size = output.data_size;
        data.value = output.value;
        data.confirming = entry.confirming;
        SetTransaction(data, entry.tx);
        SetMessage(data, output.script_prefix, output.script_size, output.flags);
        SetTextHash(data, output.script_prefix, output.flags, filter);
        rows.shown.push_back(std::move(data));
    }
    return rows;
}

//! Whether rows were removed since the snapshot was taken, so that what was read with it may name removed rows.
bool Stale(interfaces::OpReturnRecord& record, const opreturn::VisibilityRef& visibility)
{
    return record.getRemovals() != visibility->removals;
}

} // namespace

namespace fext {
void RegisterLoaderMetaTypes()
{
    qRegisterMetaType<opreturn::RecordChange>(RECORD_CHANGE_TYPE);
    qRegisterMetaType<FextJobResultPtr>(RESULT_TYPE);
}
} // namespace fext

void FextRelay::clear()
{
    LOCK(m_mutex);
    m_target = nullptr;
}

bool FextRelay::postRecordChange(const opreturn::RecordChange& change)
{
    LOCK(m_mutex);
    if (!m_target) return false;
    return QMetaObject::invokeMethod(m_target, RECORD_CHANGE_METHOD, Qt::QueuedConnection,
                                     QArgument<opreturn::RecordChange>(RECORD_CHANGE_TYPE, change));
}

bool FextRelay::postMempoolChange()
{
    LOCK(m_mutex);
    if (!m_target) return false;
    return QMetaObject::invokeMethod(m_target, MEMPOOL_CHANGE_METHOD, Qt::QueuedConnection);
}

bool FextRelay::postResult(const FextJobResultPtr& result)
{
    LOCK(m_mutex);
    if (!m_target) return false;
    return QMetaObject::invokeMethod(m_target, RESULT_METHOD, Qt::QueuedConnection, QArgument<FextJobResultPtr>(RESULT_TYPE, result));
}

/**
 * What the loader thread works with. The handle and the thread share it, so that the thread can end after the
 * handle (and the page) has gone. The members above `decisions` are guarded by `mutex`; `decisions` belongs to the
 * thread alone.
 */
struct FextLoader::Shared {
    explicit Shared(std::shared_ptr<interfaces::OpReturnRecord> record_in, std::shared_ptr<FextRelay> relay_in)
        : record(std::move(record_in)), relay(std::move(relay_in)) {}

    Mutex mutex;
    std::condition_variable wake;
    std::vector<FextJob> queue GUARDED_BY(mutex);
    bool stopping GUARDED_BY(mutex){false};
    //! Null once stopped: the thread takes its own copy for each job.
    std::shared_ptr<interfaces::OpReturnRecord> record GUARDED_BY(mutex);
    const std::shared_ptr<FextRelay> relay;
    //! The loader was stopped: the thread ends after the job it is in.
    std::atomic<bool> cancel{false};
    /**
     * The job that runs is to stop at its next read: the loader was stopped, or the model began a newer epoch than
     * the job's (setEpoch). Every read of a job, and the text search of fext::Scan, look at this flag; it is set
     * and cleared under `mutex`, and cleared only when the thread takes its next job.
     */
    std::atomic<bool> abandon{false};
    std::atomic<uint64_t> epoch{0};
    //! The epoch of the job that runs; none runs while `running` is false.
    bool running GUARDED_BY(mutex){false};
    uint64_t running_epoch GUARDED_BY(mutex){0};

    /**
     * The loader thread's memory of the unconfirmed list: for each transaction, whether it is shown and its rows,
     * with the sequence number of its entry and the generation of the snapshot of the index they were decided
     * with. A transaction is looked up again only when one of the two changed. At most one entry per transaction
     * of the list's last snapshot. The rows depend on the filter, which is the same within a model's epoch: the
     * memory is of one epoch (`decisions_job_epoch`) and forgotten in the next. The entry itself serves LookedUp.
     */
    struct Decision {
        std::shared_ptr<const opreturn::MempoolEntry> entry;
        uint64_t sequence{0};
        uint64_t generation{0};
        bool show{true};
        UnconfirmedMatches rows;
    };
    std::map<uint256, Decision> decisions;
    //! The epoch of the list that `decisions` are of.
    uint64_t decisions_epoch{0};
    //! The model's epoch whose filter `decisions` were made with.
    uint64_t decisions_job_epoch{0};
    //! The texts met, for "Hide repeated texts", in the order this thread decides rows (fext::MetTexts), and the
    //! ModerationSet::repeated_epoch they were met under.
    fext::MetTexts met;
    uint64_t met_epoch{0};
    //! The lists whose hidden messages `met` knows (MetTexts::SetHidden).
    std::shared_ptr<const fext::ModerationSet> met_lists;
};

namespace {

std::atomic<size_t> g_running_threads{0};

//! Whether the job that runs is to stop: the loader was stopped, or the model began a newer epoch.
bool Cancelled(const FextLoader::Shared& shared)
{
    return shared.abandon.load(std::memory_order_relaxed);
}

/**
 * The texts met, for a filter that hides repeated texts; null for one that does not, and then the table gives its
 * memory back. A new ModerationSet::repeated_epoch (the switch turned on again, a new key) forgets the texts met.
 */
fext::MetTexts* MetFor(FextLoader::Shared& shared, const fext::RowFilter& filter)
{
    if (!filter.hide_repeated || !filter.moderation) {
        if (shared.met.Count() > 0) shared.met.Clear();
        return nullptr;
    }
    if (shared.met_epoch != filter.moderation->repeated_epoch) {
        shared.met.Clear();
        shared.met_epoch = filter.moderation->repeated_epoch;
    }
    // The messages hidden by hand, once per change of the lists (here, not on the GUI thread).
    if (shared.met_lists != filter.moderation) {
        shared.met_lists = filter.moderation;
        shared.met.SetHidden(filter.moderation->hidden, filter.moderation->key);
    }
    return &shared.met;
}

/**
 * What the unconfirmed list had found out about a transaction it held when the loader last decided it (null when it had
 * not looked up its coins, or did not hold it). The rules decide a new block's rows by it until the index has looked
 * up the same coins (fext::PassesRules): a message that the list shows would otherwise go missing for that moment on
 * its way from the unconfirmed rows to the confirmed ones.
 */
const opreturn::TxBrief* LookedUp(const FextLoader::Shared& shared, const uint256& txid)
{
    const auto known = shared.decisions.find(txid);
    if (known == shared.decisions.end() || !known->second.entry || fext::AwaitsCoins(known->second.entry->tx)) return nullptr;
    return &known->second.entry->tx;
}

//! The queued job to run next: the most urgent kind first, the oldest first within a kind.
FextJob PopNext(std::vector<FextJob>& queue)
{
    const auto next = std::min_element(queue.begin(), queue.end(), [](const FextJob& a, const FextJob& b) {
        return Urgency(a.kind) < Urgency(b.kind) || (Urgency(a.kind) == Urgency(b.kind) && a.ticket < b.ticket);
    });
    FextJob job{std::move(*next)};
    queue.erase(next);
    return job;
}

//! The heights of [lo, hi] that `visibility` shows: those of its coverage within its floor and its tip.
std::vector<opreturn::HeightRange> Shown(const opreturn::VisibilityRef& visibility, opreturn::HeightRange range)
{
    std::vector<opreturn::HeightRange> shown;
    if (!visibility->coverage) return shown;
    const int32_t lo{std::max({range.lo, visibility->floor, int32_t{0}})};
    const int32_t hi{std::min(range.hi, visibility->live_tip)};
    if (lo > hi) return shown;
    const std::vector<opreturn::HeightRange>& coverage{*visibility->coverage};
    auto it = std::lower_bound(coverage.begin(), coverage.end(), lo, [](const opreturn::HeightRange& r, int32_t h) { return r.hi < h; });
    for (; it != coverage.end() && it->lo <= hi; ++it) shown.push_back({std::max(it->lo, lo), std::min(it->hi, hi)});
    return shown;
}

//! The position after every row of a height.
RowKey After(int32_t height)
{
    return {height, std::numeric_limits<uint32_t>::max()};
}

FextJobResult ReadRows(FextLoader::Shared& shared, interfaces::OpReturnRecord& record, const FextJob& job)
{
    FextJobResult result;
    result.visibility = record.getVisibility();
    result.rows.reserve(job.keys.size());
    for (const RowKey& key : job.keys) {
        if (Cancelled(shared)) break;
        opreturn::RowView row;
        const ReadResult read{record.readRow(key, row, result.visibility)};
        // A loader that was stopped makes nothing of what it read: the program may be ending (see RowData).
        if (Cancelled(shared)) break;
        switch (read) {
        case ReadResult::FOUND:
            result.rows.emplace_back(key, RowData(row, job.filter));
            break;
        case ReadResult::NOT_FOUND:
            result.rows.emplace_back(key, UnreadRow(FextRowData::Read::NOT_FOUND));
            break;
        case ReadResult::FAILED:
            result.rows.emplace_back(key, UnreadRow(FextRowData::Read::FAILED));
            break;
        }
    }
    // A removal while the rows were read can look like a failure or a missing row: then everything is read again.
    result.gave_up = Stale(record, result.visibility);
    return result;
}

//! The heights the snapshot shows, the highest first or the lowest first, from `height` on (`height` included).
//! -1 when there is none within `heights`.
int32_t NextShownHeight(const opreturn::VisibilityRef& visibility, int32_t height, bool older, opreturn::HeightRange heights)
{
    if (!visibility->coverage) return -1;
    const int32_t lo{std::max({heights.lo, visibility->floor, int32_t{0}})};
    const int32_t hi{std::min(heights.hi, visibility->live_tip)};
    const std::vector<opreturn::HeightRange>& coverage{*visibility->coverage};
    if (older) {
        height = std::min(height, hi);
        // The last range that starts at or below the height.
        auto it = std::upper_bound(coverage.begin(), coverage.end(), height, [](int32_t h, const opreturn::HeightRange& r) { return h < r.lo; });
        while (it != coverage.begin()) {
            --it;
            const int32_t candidate{std::min(it->hi, height)};
            if (candidate >= lo && candidate >= it->lo) return candidate;
            if (it->hi < lo) return -1;
        }
        return -1;
    }
    height = std::max(height, lo);
    auto it = std::lower_bound(coverage.begin(), coverage.end(), height, [](const opreturn::HeightRange& r, int32_t h) { return r.hi < h; });
    if (it == coverage.end()) return -1;
    const int32_t candidate{std::max(it->lo, height)};
    return candidate <= hi ? candidate : -1;
}

enum class Probe { FOUND, TRANSIENT, UNKNOWN };

/**
 * A read of rows failed somewhere after `from` (before it, for an older read). Finds the height whose rows could
 * not be read by reading the heights that read meets first, one height at a time, at most FAILED_PROBES heights:
 * FOUND with the height when a read fails again; TRANSIENT when rows read fine where the read had failed (the index
 * has read them again itself, or the failure is gone); UNKNOWN otherwise. Costs at most FAILED_PROBES reads of a
 * height's rows.
 */
Probe FindFailedHeight(FextLoader::Shared& shared, interfaces::OpReturnRecord& record, const opreturn::VisibilityRef& visibility,
                       RowKey from, bool older, opreturn::HeightRange heights, int32_t& failed)
{
    // The height `from` lies in, when the read can still meet rows of it there; else the next one.
    int32_t height{older ? (from.n == 0 ? from.height - 1 : from.height) : (from.n == std::numeric_limits<uint32_t>::max() ? from.height + 1 : from.height)};
    if (from.height < 0) height = older ? -1 : 0;
    if (from.height == std::numeric_limits<int32_t>::max()) height = older ? from.height : -1;
    for (int probe = 0; probe < fext::FAILED_PROBES && height >= 0 && !Cancelled(shared); ++probe) {
        height = NextShownHeight(visibility, height, older, heights);
        if (height < 0) return Probe::UNKNOWN;
        opreturn::RowRequest request;
        request.from = from;
        request.older = older;
        request.heights = {height, height};
        request.max_script = 0;
        request.visibility = visibility;
        bool rows{false};
        while (true) {
            const opreturn::RowBatch batch{record.readRows(request)};
            rows = rows || !batch.rows.empty();
            if (batch.failed) {
                failed = height;
                return Probe::FOUND;
            }
            if (batch.end || batch.rows.empty()) break;
            request.from = batch.next;
        }
        if (rows) return Probe::TRANSIENT;
        height = older ? height - 1 : height + 1;
    }
    return Probe::UNKNOWN;
}

//! What a read of keys found (ReadKeys).
struct KeyRead {
    //! The keys of the rows the filter shows, in the order read.
    std::vector<RowKey> keys;
    //! Where a further read continues, and whether nothing visible is left in the direction read.
    RowKey next;
    bool end{false};
    //! Heights whose rows could not be read: the read went on after each (before it, for an older read).
    std::vector<int32_t> failed_heights;
    //! Rows were removed since the snapshot was taken: nothing counts.
    bool stale{false};
    //! A read failed where no height could be found to step past, or the job was cancelled: `keys` holds what was
    //! read before.
    bool failed{false};
    //! The block time of the row at `next` (0: no row was decided), and the counts of fext::ScanResult.
    int64_t next_time{0};
    uint64_t searched_in_part{0};
    uint64_t unreadable{0};
};

//! The first height a read after `from` reads: the height after it when `from` is after every row of its height.
int32_t FirstHeightAfter(const RowKey& from)
{
    return from.n == std::numeric_limits<uint32_t>::max() ? from.height + 1 : from.height;
}

//! No limit of time for ReadKeys: it reads until it has its keys or reaches the end.
constexpr std::chrono::milliseconds NO_SLICE{std::chrono::milliseconds::max()};

/**
 * The keys of the rows the filter shows from `from` on (exclusive) in one direction, within `heights`, read with
 * `visibility` in slices of fext::Scan, until `max_found` keys (0: no bound), the end, or the end of `slice` (it
 * then returns what it found and where it stopped, and decides one row at least). A height whose rows cannot be read
 * is stepped past and named in `failed_heights` (at most FAILED_HEIGHTS_PER_JOB of them; one more failure ends the
 * read as failed). Costs the rows it reads, at most what a slice reads when it has one, and FindFailedHeight's reads
 * for each failure.
 */
KeyRead ReadKeys(FextLoader::Shared& shared, interfaces::OpReturnRecord& record, const opreturn::VisibilityRef& visibility, RowKey from,
                 bool older, opreturn::HeightRange heights, size_t max_found, const fext::RowFilter& filter,
                 std::chrono::milliseconds slice = NO_SLICE)
{
    KeyRead out;
    out.next = from;
    fext::ScanRequest request;
    request.from = from;
    request.older = older;
    request.heights = heights;
    request.visibility = visibility;
    const bool sliced{slice != NO_SLICE};
    const auto deadline{std::chrono::steady_clock::now() + (sliced ? slice : std::chrono::milliseconds{0})};
    int failures{0};
    while (true) {
        if (max_found > 0) request.max_found = max_found - out.keys.size();
        if (sliced) request.slice = std::max(std::chrono::milliseconds{1}, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()));
        const fext::ScanResult scan{fext::Scan(record, request, filter, &shared.abandon, MetFor(shared, filter))};
        if (scan.stale) {
            out.stale = true;
            return out;
        }
        out.keys.insert(out.keys.end(), scan.found.begin(), scan.found.end());
        out.next = scan.next;
        if (scan.rows > 0) out.next_time = scan.next_time;
        out.searched_in_part += scan.searched_in_part;
        out.unreadable += scan.unreadable;
        if (scan.cancelled) {
            out.failed = true;
            return out;
        }
        if (scan.failed) {
            int32_t height{-1};
            const Probe probe{++failures > fext::FAILED_HEIGHTS_PER_JOB ? Probe::UNKNOWN :
                                  FindFailedHeight(shared, record, visibility, scan.next, older, heights, height)};
            if (probe == Probe::UNKNOWN) {
                out.failed = true;
                return out;
            }
            if (probe == Probe::FOUND) {
                out.failed_heights.push_back(height);
                // On past the height: the keys of it read before the failure stay, its failed row says the rest.
                out.next = older ? RowKey{height, 0} : After(height);
            }
            request.from = out.next;
            continue;
        }
        if (scan.end) {
            out.end = true;
            return out;
        }
        if (max_found > 0 && out.keys.size() >= max_found) return out;
        // The slice is over: what was found goes back, and the model asks for the next slice if it still needs it.
        if (sliced && std::chrono::steady_clock::now() >= deadline) return out;
        request.from = scan.next;
    }
}

//! The cells of `keys`, read with `visibility`; a key whose row is not found or not read is left out.
std::vector<std::pair<RowKey, FextRowData>> ReadCells(FextLoader::Shared& shared, interfaces::OpReturnRecord& record,
                                                      const opreturn::VisibilityRef& visibility, const std::vector<RowKey>& keys,
                                                      const fext::RowFilter& filter)
{
    std::vector<std::pair<RowKey, FextRowData>> rows;
    for (const RowKey& key : keys) {
        if (Cancelled(shared)) break;
        opreturn::RowView row;
        const ReadResult read{record.readRow(key, row, visibility)};
        if (Cancelled(shared)) break;
        if (read == ReadResult::FOUND) rows.emplace_back(key, RowData(row, filter));
    }
    return rows;
}

/**
 * The hashes of the blocks of the newest heights with rows within `ranges` (at most BLOCK_HASHES heights, the newest
 * first), read with `visibility`, whatever the filter shows: the next REFRESH after a removal without a range checks
 * them. Heights with rows the list does not show count too, so that the newest block that stands is found near the
 * tip also under a search that shows few rows there (else the refresh would read the search's whole range again). One
 * read of a single row for each height found, starting below the height found last (so a block with many rows costs
 * no more), and one read of its block.
 */
std::vector<std::pair<int32_t, uint256>> NewestBlockHashes(FextLoader::Shared& shared, interfaces::OpReturnRecord& record,
                                                          const opreturn::VisibilityRef& visibility, std::vector<opreturn::HeightRange> ranges)
{
    // The ranges joined, the highest first: the heights are then found newest first.
    std::sort(ranges.begin(), ranges.end(), [](const opreturn::HeightRange& a, const opreturn::HeightRange& b) { return a.lo < b.lo; });
    std::vector<opreturn::HeightRange> joined;
    for (const opreturn::HeightRange& range : ranges) {
        if (range.lo > range.hi) continue;
        if (!joined.empty() && range.lo <= joined.back().hi + 1) {
            joined.back().hi = std::max(joined.back().hi, range.hi);
        } else {
            joined.push_back(range);
        }
    }
    std::vector<std::pair<int32_t, uint256>> hashes;
    for (auto range = joined.rbegin(); range != joined.rend() && hashes.size() < fext::BLOCK_HASHES; ++range) {
        opreturn::RowRequest request;
        request.from = After(range->hi);
        request.older = true;
        request.heights = *range;
        request.max_rows = 1;
        request.max_script = 0;
        request.visibility = visibility;
        while (hashes.size() < fext::BLOCK_HASHES && !Cancelled(shared)) {
            const opreturn::RowBatch batch{record.readRows(request)};
            if (batch.rows.empty()) break;
            const int32_t height{batch.rows.front().key.height};
            opreturn::BlockView block;
            if (record.readBlock(height, block, visibility) == ReadResult::FOUND) hashes.emplace_back(height, block.hash);
            request.from = RowKey{height, 0};
        }
    }
    return hashes;
}

/**
 * The highest of the window's remembered heights (newest first) whose block the snapshot still shows with the same
 * hash: every block below it stands too (a block's hash commits to every block below it).
 * False when none does. At most BLOCK_HASHES reads.
 */
bool FindStandingHeight(FextLoader::Shared& shared, interfaces::OpReturnRecord& record, const opreturn::VisibilityRef& visibility,
                        const std::vector<std::pair<int32_t, uint256>>& remembered, int32_t& standing)
{
    for (const auto& block_hash : remembered) {
        if (Cancelled(shared)) return false;
        opreturn::BlockView block;
        if (record.readBlock(block_hash.first, block, visibility) == ReadResult::FOUND && block.hash == block_hash.second) {
            standing = block_hash.first;
            return true;
        }
    }
    return false;
}

/**
 * The unconfirmed rows to show with the confirmed rows that `visibility` shows: those of the transactions the
 * index does not hold in it, in the list's order. As many as the list holds: the tab cuts nothing of its own and
 * relies on the bound of the interface, at most MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS outputs in a
 * snapshot. Should a snapshot ever hold more, every row of it shows all the same; the rows are those of the latest
 * snapshot only, so they never outgrow what one snapshot holds. Costs a look-up of each transaction whose entry or
 * snapshot is new.
 */
UnconfirmedMatches DecideUnconfirmed(FextLoader::Shared& shared, interfaces::OpReturnRecord& record,
                                     const opreturn::MempoolSnapshotRef& mempool, const opreturn::VisibilityRef& visibility,
                                     const FextJob& job)
{
    const fext::RowFilter& filter{job.filter};
    UnconfirmedMatches matches;
    if (!mempool) {
        shared.decisions.clear();
        return matches;
    }
    // Sequence numbers of another epoch (the list was switched off and on) say nothing of these entries, and rows
    // decided under the filter of another of the model's epochs (another search, other rules) may not pass this one.
    if (mempool->epoch != shared.decisions_epoch || job.epoch != shared.decisions_job_epoch) {
        shared.decisions.clear();
        shared.decisions_epoch = mempool->epoch;
        shared.decisions_job_epoch = job.epoch;
    }
    std::map<uint256, FextLoader::Shared::Decision> decisions;
    for (const std::shared_ptr<const opreturn::MempoolEntry>& entry : mempool->entries) {
        if (Cancelled(shared)) break;
        const uint256& txid{entry->tx.txid};
        FextLoader::Shared::Decision decision;
        const auto known = shared.decisions.find(txid);
        const bool same_entry{known != shared.decisions.end() && known->second.sequence == entry->sequence};
        if (same_entry && known->second.generation == visibility->generation) {
            decision = std::move(known->second);
        } else {
            // Shown while the index does not show the transaction in this snapshot. A failed look-up counts as not
            // found: a message shown twice for a moment is better than one not shown at all.
            opreturn::TxKey key;
            const ReadResult found{record.findTransaction(txid, key, visibility)};
            if (Cancelled(shared)) break;
            decision.show = found != ReadResult::FOUND;
            // A failed look-up is made again by the next job (no snapshot has generation 0).
            decision.generation = found == ReadResult::FAILED ? 0 : visibility->generation;
            decision.sequence = entry->sequence;
            decision.rows = same_entry ? std::move(known->second.rows) : UnconfirmedRows(*entry, filter, shared.abandon, MetFor(shared, filter));
            decision.entry = entry;
        }
        if (decision.show) {
            matches.partial |= decision.rows.partial;
            matches.shown.insert(matches.shown.end(), decision.rows.shown.begin(), decision.rows.shown.end());
        }
        decisions.emplace(txid, std::move(decision));
    }
    shared.decisions = std::move(decisions);
    return matches;
}

//! A REFRESH while the index shows nothing (off, stopped, not open yet): nothing to read, and the newest end is reached.
void ReadNothing(const FextJob& job, FextJobResult& result)
{
    result.from = job.from_newest ? opreturn::ROW_KEY_AFTER_ALL : job.newer_pos;
    result.next = result.from;
    result.end = true;
    result.reached_newest = job.from_newest || job.read_newest;
}

//! What a read of keys brings to a result of a window job: the keys (in chain order), the failed heights, where it
//! stopped and the counts of its search.
void TakeKeys(KeyRead& read, bool older, FextJobResult& result)
{
    if (older) {
        result.keys.assign(read.keys.rbegin(), read.keys.rend());
    } else {
        result.keys = std::move(read.keys);
    }
    result.failed_heights = std::move(read.failed_heights);
    result.next = read.next;
    result.end = read.end;
    result.failed = read.failed;
    result.next_time = read.next_time;
    result.searched_in_part = read.searched_in_part;
    result.unreadable = read.unreadable;
}

//! A REFRESH of a new window: its newest rows, newest first from the index's newest row, for one slice (older ones
//! as the screen needs them), the cells of the newest of them and the hashes of their newest blocks.
void ReadNewWindow(FextLoader::Shared& shared, interfaces::OpReturnRecord& record, const FextJob& job,
                   const opreturn::VisibilityRef& visibility, FextJobResult& result, bool& stale)
{
    KeyRead read{ReadKeys(shared, record, visibility, opreturn::ROW_KEY_AFTER_ALL, /*older=*/true, {0, std::numeric_limits<int32_t>::max()},
                          fext::GROW_KEYS, job.filter, fext::SCAN_SLICE)};
    stale = read.stale;
    TakeKeys(read, /*older=*/true, result);
    result.reached_newest = true;
    if (stale || result.failed) return;
    const size_t first{result.keys.size() > fext::NEWEST_ROWS_READ ? result.keys.size() - fext::NEWEST_ROWS_READ : 0};
    result.rows = ReadCells(shared, record, visibility, {result.keys.begin() + first, result.keys.end()}, job.filter);
    // The heights the slice read: from where it stopped (all of them when it reached the oldest end) to the tip.
    result.block_hashes = NewestBlockHashes(shared, record, visibility, {{result.end ? 0 : std::max(0, result.next.height), visibility->live_tip}});
}

/**
 * A REFRESH of a window that holds rows: what changed since it was last brought up to the index.
 *  1. When the removal counter is new (rows went without a range the page has heard of), the window's newest
 *     heights with rows are checked by their block hashes; every height above the highest that stands is read
 *     again, and the newest end is read from after it (if none stands, the whole window is read again).
 *  2. The heights the index named in ROWS_REMOVED (within the window) and those of the window's gap rows that the
 *     snapshot shows now, below what step 1 reads anyway.
 *  3. The rows after the window's newest one, up to the snapshot's tip, when the window reaches the newest end.
 *  4. The cells of the newest rows it read, those of heights read again included, so that a row that comes there
 *     shows no placeholder and can be counted as new by its id. And the hashes of the blocks of the newest heights
 *     with rows among all it read (NewestBlockHashes, whatever the filter shows): also of the heights read again, so
 *     that a removed range that spans the window leaves the blocks the next removal finds standing (else it would
 *     read the whole window).
 * Costs the rows it reads: those of the heights of steps 1 and 2 and the new rows of step 3, and at most
 * BLOCK_HASHES reads of a row and of a block.
 */
void ReadChanges(FextLoader::Shared& shared, interfaces::OpReturnRecord& record, const FextJob& job,
                 const opreturn::VisibilityRef& visibility, FextJobResult& result, bool& stale)
{
    std::vector<RowKey> found;
    // A refresh can miss a match even when it returns no keys. Keep the counts for each range read.
    const auto note_read = [&](const KeyRead& keys) {
        stale = keys.stale;
        result.failed = keys.failed;
        result.searched_in_part += keys.searched_in_part;
        result.unreadable += keys.unreadable;
    };
    // The heights read, for the block hashes of step 4.
    std::vector<opreturn::HeightRange> read;
    // 1.
    RowKey newest_from{std::min(job.newer_pos, After(visibility->live_tip))};
    int32_t read_below{std::numeric_limits<int32_t>::max()};
    if (visibility->removals != job.handled_removals) {
        int32_t standing{-1};
        result.reread = true;
        result.reread_from = FindStandingHeight(shared, record, visibility, job.block_hashes, standing) ? After(standing) : job.older_pos;
        newest_from = std::min(newest_from, result.reread_from);
        read_below = result.reread_from.height;
        if (!job.read_newest) {
            // A window without its newest end reads again up to its newest read position only.
            KeyRead keys{ReadKeys(shared, record, visibility, result.reread_from, false, {0, job.newer_pos.height}, 0, job.filter)};
            note_read(keys);
            found = std::move(keys.keys);
            result.failed_heights = std::move(keys.failed_heights);
            if (stale || result.failed) return;
            read.push_back({FirstHeightAfter(result.reread_from), job.newer_pos.height});
        }
    }
    // 2.
    std::vector<opreturn::HeightRange> again{job.removed};
    again.insert(again.end(), job.gap_rows.begin(), job.gap_rows.end());
    for (opreturn::HeightRange range : again) {
        range.hi = std::min(range.hi, read_below);
        for (const opreturn::HeightRange& shown : Shown(visibility, range)) {
            KeyRead keys{ReadKeys(shared, record, visibility, shown.lo > 0 ? After(shown.lo - 1) : opreturn::ROW_KEY_BEFORE_ALL, false, shown, 0, job.filter)};
            note_read(keys);
            found.insert(found.end(), keys.keys.begin(), keys.keys.end());
            result.failed_heights.insert(result.failed_heights.end(), keys.failed_heights.begin(), keys.failed_heights.end());
            if (stale || result.failed) return;
            read.push_back(shown);
        }
    }
    // 3.
    if (job.read_newest) {
        result.from = newest_from;
        KeyRead keys{ReadKeys(shared, record, visibility, newest_from, false, {0, std::numeric_limits<int32_t>::max()}, 0, job.filter)};
        note_read(keys);
        result.next = keys.next;
        result.end = keys.end && !keys.failed;
        result.reached_newest = result.end;
        found.insert(found.end(), keys.keys.begin(), keys.keys.end());
        result.failed_heights.insert(result.failed_heights.end(), keys.failed_heights.begin(), keys.failed_heights.end());
        if (stale || result.failed) return;
        // Nothing when no block came (a notification of the unconfirmed list only).
        read.push_back({FirstHeightAfter(newest_from), visibility->live_tip});
    }
    std::sort(found.begin(), found.end());
    found.erase(std::unique(found.begin(), found.end()), found.end());
    std::sort(result.failed_heights.begin(), result.failed_heights.end());
    result.failed_heights.erase(std::unique(result.failed_heights.begin(), result.failed_heights.end()), result.failed_heights.end());
    result.keys = std::move(found);
    // 4.
    const size_t first{result.keys.size() > fext::NEWEST_ROWS_READ ? result.keys.size() - fext::NEWEST_ROWS_READ : 0};
    result.rows = ReadCells(shared, record, visibility, {result.keys.begin() + first, result.keys.end()}, job.filter);
    result.block_hashes = NewestBlockHashes(shared, record, visibility, read);
}

/**
 * A REFRESH job: the window brought up to the index's current snapshot, and its newest end. The order of the
 * looks matters: the unconfirmed list first, the index second (see the top of fextloader.h). The check of the
 * removal counter comes after the last read, the look-ups of the unconfirmed transactions included.
 *
 * The first result of a new search (a REFRESH of a new window) carries the unconfirmed rows decided under its filter,
 * so it waits for the decisions of the whole unconfirmed list (a new epoch decides every transaction again): a look-up
 * of each transaction and the filter on each output's script head. Measured with the test double on a 2.1 GHz Xeon
 * beside other builds, a list of 1,000 transactions of two outputs with 4 KiB heads each (8 MiB, MEMPOOL_MAX_BYTES):
 * 105 to 118 ms when few outputs match, 435 to 439 ms when all 2,000 match (each is made into a row); 1 to 3 ms with an
 * empty list. At the list's whole bound (MEMPOOL_MAX_NEW_BYTES more) about half as much again. On the loader thread:
 * the GUI does not wait, but the search's first rows do.
 */
FextJobResult ReadRefresh(FextLoader::Shared& shared, interfaces::OpReturnRecord& record, const FextJob& job)
{
    FextJobResult result;
    const opreturn::MempoolSnapshotRef mempool{record.getMempoolSnapshot()};
    const opreturn::VisibilityRef visibility{record.getVisibility()};
    result.visibility = visibility;
    if (mempool) {
        result.mempool_epoch = mempool->epoch;
        result.mempool_sequence = mempool->sequence;
    }
    bool stale{false};
    if (visibility->live_tip < 0) {
        ReadNothing(job, result);
    } else if (job.from_newest) {
        ReadNewWindow(shared, record, job, visibility, result, stale);
    } else {
        ReadChanges(shared, record, job, visibility, result, stale);
    }
    if (result.reached_newest && !result.failed && !stale) {
        UnconfirmedMatches matches{DecideUnconfirmed(shared, record, mempool, visibility, job)};
        result.unconfirmed = std::move(matches.shown);
        result.unconfirmed_partial = matches.partial;
    }
    // After the last read and the last look-up: the whole job counts only if no row was removed meanwhile.
    result.gave_up = stale || Stale(record, visibility);
    return result;
}

//! An OLDER job: one slice of keys before the window's oldest read position.
FextJobResult ReadOlder(FextLoader::Shared& shared, interfaces::OpReturnRecord& record, const FextJob& job)
{
    FextJobResult result;
    result.visibility = record.getVisibility();
    result.from = job.older_pos;
    KeyRead read{ReadKeys(shared, record, result.visibility, job.older_pos, true, {0, std::numeric_limits<int32_t>::max()}, fext::GROW_KEYS,
                          job.filter, fext::SCAN_SLICE)};
    if (read.stale) {
        result.gave_up = true;
        return result;
    }
    TakeKeys(read, /*older=*/true, result);
    result.gave_up = Stale(record, result.visibility);
    return result;
}

//! A NEWER job: one slice of keys after the window's newest read position, in a window without its newest end.
FextJobResult ReadNewer(FextLoader::Shared& shared, interfaces::OpReturnRecord& record, const FextJob& job)
{
    FextJobResult result;
    result.visibility = record.getVisibility();
    result.from = job.newer_pos;
    KeyRead read{ReadKeys(shared, record, result.visibility, job.newer_pos, false, {0, std::numeric_limits<int32_t>::max()}, fext::GROW_KEYS,
                          job.filter, fext::SCAN_SLICE)};
    if (read.stale) {
        result.gave_up = true;
        return result;
    }
    TakeKeys(read, /*older=*/false, result);
    if (result.end && !result.failed) result.block_hashes = NewestBlockHashes(shared, record, result.visibility, {{FirstHeightAfter(job.newer_pos), result.visibility->live_tip}});
    result.gave_up = Stale(record, result.visibility);
    return result;
}

/**
 * A CHECK job: the rows of the job's keys decided again under its filter, as a scan decides them (fext::DecideRow),
 * in the order given, for one slice of fext::SCAN_SLICE (it decides one row at least); the result holds the keys of
 * those the filter hides now. A row that the snapshot no longer shows, or that cannot be read, is not decided here: it
 * stays, and the refresh after the removal, or a later read, takes care of it. Costs a read of each row decided (and
 * of the rest of a long script for the text rules), at most CHECK_KEYS.
 */
FextJobResult ReadCheck(FextLoader::Shared& shared, interfaces::OpReturnRecord& record, const FextJob& job)
{
    FextJobResult result;
    result.visibility = record.getVisibility();
    // A new rule may check the text of a row for the first time, for example ASCII only in a payer search.
    fext::ScanResult reads;
    reads.visibility = result.visibility;
    std::vector<unsigned char> script;
    fext::MetTexts* const met{MetFor(shared, job.filter)};
    const auto deadline{std::chrono::steady_clock::now() + fext::SCAN_SLICE};
    for (const RowKey& key : job.keys) {
        if (Cancelled(shared)) {
            result.failed = true;
            break;
        }
        opreturn::RowView row;
        if (record.readRow(key, row, result.visibility) == ReadResult::FOUND) {
            const fext::MatchResult match{fext::DecideRow(record, row, job.filter, &shared.abandon, met, script, reads)};
            if (match == fext::MatchResult::CANCELLED) {
                result.failed = true;
                break;
            }
            if (match != fext::MatchResult::MATCH) result.keys.push_back(key);
        }
        ++result.checked;
        if (std::chrono::steady_clock::now() >= deadline) break;
    }
    result.searched_in_part = reads.searched_in_part;
    result.unreadable = reads.unreadable;
    result.gave_up = Stale(record, result.visibility);
    return result;
}

/**
 * The first row of a transaction that the filter shows, read with `visibility`: the rows of its block are read in
 * chain order up to the transaction's last row. FOUND with the row's key; NOT_FOUND when the snapshot shows none of
 * its rows (`hidden` tells whether it holds some that the filter hides); FAILED when a read failed. Costs the rows of
 * the block up to the transaction's.
 */
ReadResult FirstShownRow(FextLoader::Shared& shared, interfaces::OpReturnRecord& record, const opreturn::VisibilityRef& visibility,
                         const opreturn::TxKey& tx, const fext::RowFilter& filter, RowKey& out, bool& hidden)
{
    hidden = false;
    opreturn::RowRequest request;
    request.from = After(tx.height - 1);
    request.heights = {tx.height, tx.height};
    request.visibility = visibility;
    while (!Cancelled(shared)) {
        const opreturn::RowBatch batch{record.readRows(request)};
        for (const opreturn::RowView& row : batch.rows) {
            if (row.txpos < tx.txpos) continue;
            if (row.txpos > tx.txpos) return ReadResult::NOT_FOUND;
            if (fext::PassesRules(row, filter) && fext::PassesHeadRules(row, filter, nullptr)) {
                out = row.key;
                return ReadResult::FOUND;
            }
            hidden = true;
        }
        if (batch.failed) return ReadResult::FAILED;
        if (batch.end || batch.rows.empty()) break;
        request.from = batch.next;
    }
    return Cancelled(shared) ? ReadResult::FAILED : ReadResult::NOT_FOUND;
}

/**
 * Whether the list of unconfirmed outputs holds the transaction, and whether the filter shows a row of it: the
 * unconfirmed rows are those the list shows at its newest end. Costs one pass over the snapshot's entries (at most
 * the list's bound of transactions) and the search of the transaction's outputs.
 */
FextJobResult::Found FindUnconfirmed(FextLoader::Shared& shared, const opreturn::MempoolSnapshotRef& mempool, const uint256& txid,
                                     const fext::RowFilter& filter)
{
    if (!mempool) return FextJobResult::Found::NONE;
    for (const std::shared_ptr<const opreturn::MempoolEntry>& entry : mempool->entries) {
        if (entry->tx.txid != txid) continue;
        // Without the texts met: a find does not decide which copy of a text the list shows first.
        return UnconfirmedRows(*entry, filter, shared.abandon, nullptr).shown.empty() ? FextJobResult::Found::HIDDEN : FextJobResult::Found::UNCONFIRMED;
    }
    return FextJobResult::Found::NONE;
}

/**
 * A FIND job: where a jump of the search goes, read with one snapshot of the index (and, for a transaction, one of
 * the list of unconfirmed outputs, taken first: see the top of fextloader.h). A transaction: findTransaction and the
 * rows of its block, else the unconfirmed list. A block: its first position, when the snapshot shows heights up to
 * it. A date: findHeightForTime, a binary search over the index's block entries.
 */
FextJobResult ReadFind(FextLoader::Shared& shared, interfaces::OpReturnRecord& record, const FextJob& job)
{
    using Found = FextJobResult::Found;
    FextJobResult result;
    const FextJob::Find& find{job.find};
    const opreturn::MempoolSnapshotRef mempool{find.what == FextJob::Find::What::TRANSACTION ? record.getMempoolSnapshot() : nullptr};
    result.visibility = record.getVisibility();
    const opreturn::VisibilityRef& visibility{result.visibility};
    switch (find.what) {
    case FextJob::Find::What::TRANSACTION: {
        opreturn::TxKey tx;
        ReadResult read{record.findTransaction(find.txid, tx, visibility)};
        bool hidden{false};
        if (read == ReadResult::FOUND) read = FirstShownRow(shared, record, visibility, tx, job.filter, result.anchor, hidden);
        if (read == ReadResult::FAILED) {
            result.failed = true;
        } else if (read == ReadResult::FOUND) {
            result.found = Found::ROW;
        } else if (hidden) {
            result.found = Found::HIDDEN;
        } else {
            result.found = FindUnconfirmed(shared, mempool, find.txid, job.filter);
        }
        break;
    }
    case FextJob::Find::What::HEIGHT:
        result.found_height = find.height;
        if (visibility->live_tip >= 0 && find.height > visibility->live_tip) {
            result.found = Found::BEYOND_TIP;
        } else if (visibility->live_tip >= 0 && find.height >= 0) {
            result.found = Found::POSITION;
            result.anchor = {find.height, 0};
        }
        break;
    case FextJob::Find::What::TIME: {
        int32_t height{-1};
        const ReadResult read{record.findHeightForTime(find.time, height, visibility)};
        if (read == ReadResult::FAILED) {
            result.failed = true;
        } else if (read == ReadResult::FOUND) {
            result.found = Found::POSITION;
            result.found_height = height;
            result.anchor = {height, 0};
        }
        break;
    }
    }
    result.gave_up = Stale(record, visibility);
    return result;
}

FextJobResultPtr Execute(FextLoader::Shared& shared, interfaces::OpReturnRecord& record, const FextJob& job)
{
    FextJobResult result;
    if (job.epoch < shared.epoch.load()) {
        result.skipped = true;
    } else {
        // One operation, one snapshot: try again while rows are removed under it, at most STALE_TRIES times.
        for (int attempt = 0; attempt < fext::STALE_TRIES; ++attempt) {
            switch (job.kind) {
            case FextJob::Kind::ROWS:
                result = ReadRows(shared, record, job);
                break;
            case FextJob::Kind::REFRESH:
                result = ReadRefresh(shared, record, job);
                break;
            case FextJob::Kind::OLDER:
                result = ReadOlder(shared, record, job);
                break;
            case FextJob::Kind::NEWER:
                result = ReadNewer(shared, record, job);
                break;
            case FextJob::Kind::FIND:
                result = ReadFind(shared, record, job);
                break;
            case FextJob::Kind::CHECK:
                result = ReadCheck(shared, record, job);
                break;
            }
            if (!result.gave_up || Cancelled(shared)) break;
        }
    }
    // A ROWS result names the keys asked for, also those it could not read before it gave up.
    if (job.kind == FextJob::Kind::ROWS) result.keys = job.keys;
    if (job.kind == FextJob::Kind::OLDER) result.from = job.older_pos;
    if (job.kind == FextJob::Kind::NEWER) result.from = job.newer_pos;
    result.kind = job.kind;
    result.ticket = job.ticket;
    result.epoch = job.epoch;
    result.repeats_untracked = shared.met.Untracked();
    result.update_count = job.update_count;
    result.from_newest = job.from_newest;
    result.read_newest = job.read_newest;
    result.removed = job.removed;
    return std::make_shared<const FextJobResult>(std::move(result));
}

//! The loader thread: one job at a time until stopped. It holds the shared state, and the index while a job runs.
void Run(std::shared_ptr<FextLoader::Shared> shared)
{
    util::ThreadRename("fext-loader");
    while (true) {
        FextJob job;
        std::shared_ptr<interfaces::OpReturnRecord> record;
        {
            WAIT_LOCK(shared->mutex, lock);
            shared->wake.wait(lock, [&]() EXCLUSIVE_LOCKS_REQUIRED(shared->mutex) { return shared->stopping || !shared->queue.empty(); });
            if (shared->stopping) break;
            job = PopNext(shared->queue);
            record = shared->record;
            // A new job begins: only a later setEpoch or stop() stops it (both set the flag under this mutex).
            shared->abandon = false;
            shared->running = true;
            shared->running_epoch = job.epoch;
        }
        job.filter.looked_up = [&shared](const uint256& txid) { return LookedUp(*shared, txid); };
        // An exception in a job (none is expected: the index's members never throw) must not end the program; the
        // job is then answered as one that gave up, so that the model asks again later.
        FextJobResultPtr result{fext::Guard(fext::GuardPlace::LOADER, FextJobResultPtr{}, [&] { return Execute(*shared, *record, job); })};
        if (!result) {
            auto failed = std::make_shared<FextJobResult>();
            failed->kind = job.kind;
            failed->ticket = job.ticket;
            failed->epoch = job.epoch;
            failed->gave_up = true;
            if (job.kind == FextJob::Kind::ROWS) failed->keys = job.keys;
            result = std::move(failed);
        }
        // The job's own reference goes before the thread waits again, or ends.
        record.reset();
        {
            LOCK(shared->mutex);
            shared->running = false;
        }
        // A stopped loader posts nothing more; the result of a job stopped by a newer epoch is posted, and the model
        // drops it (it still learns that the job is no longer out).
        if (shared->cancel.load()) break;
        shared->relay->postResult(result);
    }
    // Counted out last, once it holds nothing: WaitForThreads promises that the thread has ended, and its queue,
    // relay and rows go with the shared state when the handle has gone first.
    shared.reset();
    --g_running_threads;
}

} // namespace

FextLoader::FextLoader(std::shared_ptr<interfaces::OpReturnRecord> record, std::shared_ptr<FextRelay> relay)
    : m_shared(std::make_shared<Shared>(std::move(record), std::move(relay)))
{
    // Counted before it starts, so that it is never missed; not counted if it cannot be started.
    ++g_running_threads;
    try {
        fext::TestFaultAt(fext::TestFault::LOADER_STARTED);
        // The thread is left to end by itself (stop()): it holds everything it uses.
        std::thread(Run, m_shared).detach();
    } catch (...) {
        --g_running_threads;
        throw;
    }
}

FextLoader::~FextLoader()
{
    stop();
}

void FextLoader::submit(FextJob job)
{
    {
        LOCK(m_shared->mutex);
        if (m_shared->stopping) return;
        m_shared->queue.push_back(std::move(job));
    }
    m_shared->wake.notify_one();
}

void FextLoader::setEpoch(uint64_t epoch)
{
    LOCK(m_shared->mutex);
    m_shared->epoch.store(epoch);
    // The job that runs for an older epoch reads nothing the model would use: it stops at its next read.
    if (m_shared->running && m_shared->running_epoch < epoch) m_shared->abandon = true;
}

void FextLoader::stop()
{
    {
        LOCK(m_shared->mutex);
        if (m_shared->stopping) return;
        m_shared->stopping = true;
        m_shared->queue.clear();
        m_shared->record.reset();
        m_shared->abandon = true;
    }
    m_shared->cancel.store(true);
    m_shared->wake.notify_all();
}

size_t FextLoader::RunningThreads()
{
    return g_running_threads.load();
}

bool FextLoader::WaitForThreads(std::chrono::milliseconds limit)
{
    const auto deadline{std::chrono::steady_clock::now() + limit};
    while (g_running_threads.load() > 0) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return true;
}

uint64_t FextLoader::RowsMade()
{
    return g_rows_made.load();
}
