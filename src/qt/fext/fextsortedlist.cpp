// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextsortedlist.h>

#include <amount.h>
#include <fext/moderation.h>
#include <opreturn/coverage.h>
#include <primitives/transaction.h>
#include <qt/fext/displaytext.h>
#include <qt/fext/safeconnect.h>
#include <script/standard.h>

#include <algorithm>
#include <limits>
#include <set>
#include <utility>

#include <QPersistentModelIndex>

using fext::GuardPlace;
using fext::SortKey;
using fext::SortOrder;
using opreturn::ReadResult;
using opreturn::RowKey;

namespace {

//! The slots the reads post to, and the names their types are registered with.
constexpr const char* PROGRESS_METHOD{"onProgress"};
constexpr const char* PROGRESS_TYPE{"fext::SortProgress"};
constexpr const char* RESULT_METHOD{"onResult"};
constexpr const char* RESULT_TYPE{"fext::SortResultPtr"};

//! What places a message in a sorted list: small enough to keep one for each row while the whole history is read.
struct Place {
    //! What the order sorts by is not known (the payer, the fee): after every message of which it is.
    bool unknown{false};
    int64_t number{0};
    QString payer;
    //! Which message it is. An unconfirmed one by its number among the unconfirmed ones read (a later one is newer).
    bool unconfirmed{false};
    size_t index{0};
    RowKey key;
    uint256 txid;
    uint32_t vout{0};
};

//! Whether `a` stands above `b`: a strict order of all messages, whichever order the user chose.
struct Above {
    SortOrder order;

    bool operator()(const Place& a, const Place& b) const
    {
        if (order.key != SortKey::NEWEST) {
            if (a.unknown != b.unknown) return b.unknown;
            if (!a.unknown) {
                const int payers{order.key == SortKey::PAID_BY ? a.payer.compare(b.payer) : 0};
                if (payers != 0) return order.descending ? payers > 0 : payers < 0;
                if (a.number != b.number) return order.descending ? a.number > b.number : a.number < b.number;
            }
        }
        if (a.unconfirmed != b.unconfirmed) return a.unconfirmed;
        if (a.unconfirmed) return a.index > b.index;
        return b.key < a.key;
    }
};

//! The first `max` places of all that were added, in memory for no more than those: a heap whose top is the last one.
class FirstPlaces
{
public:
    FirstPlaces(const SortOrder& order, size_t max) : m_above{order}, m_max(max) {}

    void add(Place place)
    {
        if (m_places.size() >= m_max) {
            if (m_max == 0 || !m_above(place, m_places.front())) return;
            std::pop_heap(m_places.begin(), m_places.end(), m_above);
            m_places.pop_back();
        }
        m_places.push_back(std::move(place));
        std::push_heap(m_places.begin(), m_places.end(), m_above);
    }
    //! The places in order; the heap is empty then.
    std::vector<Place> take()
    {
        std::sort_heap(m_places.begin(), m_places.end(), m_above);
        return std::move(m_places);
    }
    size_t size() const { return m_places.size(); }

private:
    const Above m_above;
    const size_t m_max;
    std::vector<Place> m_places;
};

//! What the order sorts a message by. The address of its payer is made with the node's chain parameters: only while the
//! read is not cancelled (fext::RowData).
void SetSortKey(Place& place, const SortOrder& order, const opreturn::TxBrief& tx, uint32_t data_size, CAmount value)
{
    switch (order.key) {
    case SortKey::CHAIN:
    case SortKey::NEWEST:
        return;
    case SortKey::SIZE:
        place.number = data_size;
        return;
    case SortKey::BURNED:
        place.number = value;
        return;
    case SortKey::FEE_RATE:
        place.unknown = tx.fee < 0 || tx.vsize == 0;
        // In atoms for 1,000 virtual bytes, as the settings count them. No fee is above MAX_MONEY, and a thousand times
        // that fits.
        static_assert(MAX_MONEY <= std::numeric_limits<int64_t>::max() / 1000, "a fee rate must fit");
        if (!place.unknown) place.number = std::min(tx.fee, MAX_MONEY) * 1000 / tx.vsize;
        return;
    case SortKey::PAID_BY: {
        CTxDestination destination;
        if (tx.paid_by_kind == opreturn::PaidByKind::SCRIPT && ExtractDestination(tx.paid_by, destination)) {
            place.payer = fext::AddressText(destination);
        }
        place.unknown = place.payer.isEmpty();
        return;
    }
    }
}

//! Whether a part of the history is not in what the index shows.
bool HistoryMissing(const opreturn::Visibility& visibility)
{
    return visibility.floor > 0 || (visibility.gaps && !visibility.gaps->empty());
}

/**
 * Whether a row that a list holds passes the filter's rules, as far as the row's facts tell: the hidden messages, the
 * muted payers, the hidden texts, the minimum fee rate and binary. See FextSortedModel::decidedFromRows for when that
 * is enough.
 */
bool Passes(const FextRowData& data, const fext::RowFilter& filter)
{
    if (filter.moderation && data.has_text_hash && filter.moderation->texts.count(data.text_hash)) return false;
    opreturn::RowView row;
    row.vout = data.vout;
    row.flags = data.flags;
    row.data_size = data.data_size;
    row.tx.txid = data.txid;
    row.tx.fee = data.fee;
    row.tx.vsize = data.vsize;
    row.tx.paid_by_kind = data.paid_by_kind;
    row.tx.paid_by = data.payer_script;
    fext::RowFilter rules{filter};
    // The payer searched for is the same as when the rows were read, and only an address can be muted.
    rules.paid_by = nullopt;
    return fext::PassesRules(row, rules);
}

} // namespace

fext::SortResultPtr fext::ReadSorted(interfaces::OpReturnRecord& record, const SortRequest& request, const std::atomic<bool>& cancel,
                                     const std::function<void(uint64_t read)>& progress)
{
    const auto cancelled = [&cancel] { return cancel.load(std::memory_order_relaxed); };
    const RowFilter& filter{request.filter};
    auto result = std::make_shared<SortResult>();
    result->request = request;
    // The unconfirmed list first, the index second: a message mined between the two is in both, and never in neither.
    const opreturn::MempoolSnapshotRef mempool{record.getMempoolSnapshot()};
    ScanResult scan;
    scan.visibility = record.getVisibility();
    if (mempool) {
        result->mempool_epoch = mempool->epoch;
        result->mempool_sequence = mempool->sequence;
    }
    if (scan.visibility) result->generation = scan.visibility->generation;

    MetTexts met;
    MetTexts* const texts{filter.hide_repeated && filter.moderation ? &met : nullptr};
    if (texts) texts->SetHidden(filter.moderation->hidden, filter.moderation->key);

    FirstPlaces places(request.order, request.max_rows);
    // The unconfirmed messages, which are newer than every other: they take part in "Hide repeated texts" first too.
    std::vector<FextRowData> unconfirmed;
    if (mempool) {
        for (auto entry = mempool->entries.rbegin(); entry != mempool->entries.rend(); ++entry) {
            if (cancelled()) return nullptr;
            opreturn::TxKey key;
            // A look-up that failed counts as not found, as in the loader.
            if (scan.visibility && record.findTransaction((*entry)->tx.txid, key, scan.visibility) == ReadResult::FOUND) continue;
            if (cancelled()) return nullptr;
            UnconfirmedMatches matches{UnconfirmedRows(**entry, filter, cancel, texts)};
            result->unconfirmed_partial |= matches.partial;
            for (auto row = matches.shown.rbegin(); row != matches.shown.rend(); ++row) {
                Place place;
                place.unconfirmed = true;
                // They come newest first, so the first gets the highest number.
                place.index = std::numeric_limits<size_t>::max() - unconfirmed.size();
                place.txid = row->txid;
                place.vout = row->vout;
                SetSortKey(place, request.order, (*entry)->tx, row->data_size, row->value);
                places.add(std::move(place));
                unconfirmed.push_back(std::move(*row));
                ++result->found;
            }
        }
    }

    // Every message of the index, newest first.
    const opreturn::HeightRange heights{0, std::numeric_limits<int32_t>::max()};
    std::vector<unsigned char> script;
    RowKey next{opreturn::ROW_KEY_AFTER_ALL};
    uint64_t read{0};
    int stale{0};
    int failures{0};
    auto told{std::chrono::steady_clock::now()};
    bool missing{false};
    while (true) {
        if (cancelled()) return nullptr;
        // A snapshot without coverage shows nothing: the index is off, or built anew.
        if (!scan.visibility || !scan.visibility->coverage) break;
        missing |= HistoryMissing(*scan.visibility);
        if (request.order.key == SortKey::NEWEST && places.size() >= request.max_rows) {
            result->read_all = false;
            break;
        }
        opreturn::RowRequest rows;
        rows.from = next;
        rows.older = true;
        rows.heights = heights;
        rows.max_script = ReadsText(filter) ? opreturn::SCRIPT_HEAD_SIZE : 0;
        rows.visibility = scan.visibility;
        const opreturn::RowBatch batch{record.readRows(rows)};
        if (cancelled()) return nullptr;
        if (record.getRemovals() != scan.visibility->removals) {
            // Rows were removed: the batch may name some of them. The same rows again, with a new snapshot.
            if (++stale > STALE_TRIES) {
                result->failed = true;
                return result;
            }
            scan.visibility = record.getVisibility();
            continue;
        }
        stale = 0;
        for (const opreturn::RowView& row : batch.rows) {
            const MatchResult match{DecideRow(record, row, filter, &cancel, texts, script, scan)};
            if (match == MatchResult::CANCELLED || cancelled()) return nullptr;
            next = row.key;
            ++read;
            if (match == MatchResult::MATCH) {
                ++result->found;
                Place place;
                place.key = row.key;
                place.txid = row.tx.txid;
                place.vout = row.vout;
                SetSortKey(place, request.order, row.tx, row.data_size, row.value);
                places.add(std::move(place));
            }
            const auto now{std::chrono::steady_clock::now()};
            if (progress && now - told >= SORT_PROGRESS) {
                told = now;
                progress(read);
            }
        }
        if (batch.failed) {
            int32_t height{-1};
            const Probe probe{++failures > FAILED_HEIGHTS_PER_JOB ? Probe::UNKNOWN : FindFailedHeight(record, scan.visibility, next, true, heights, cancel, height)};
            if (cancelled()) return nullptr;
            if (probe == Probe::UNKNOWN) {
                result->failed = true;
                return result;
            }
            if (probe == Probe::FOUND) {
                ++result->failed_blocks;
                next = RowKey{height, 0};
            }
            continue;
        }
        if (batch.end || batch.rows.empty()) break;
    }
    result->history_missing = missing;
    result->searched_in_part = scan.searched_in_part;
    result->unreadable = scan.unreadable;

    // The cells of the rows kept, with one snapshot. A row that was removed since is left out, and one whose key names
    // another output now (a block replaced at its height): the user is offered to read the list again (applyRecordChange).
    const std::vector<Place> kept{places.take()};
    for (int tries = 0;; ++tries) {
        const opreturn::VisibilityRef visibility{record.getVisibility()};
        result->rows.clear();
        result->rows.reserve(kept.size());
        std::set<std::pair<uint256, uint32_t>> confirmed;
        uint64_t unreadable{0};
        for (const Place& place : kept) {
            if (cancelled()) return nullptr;
            SortedRow row;
            row.unconfirmed = place.unconfirmed;
            if (place.unconfirmed) {
                row.data = unconfirmed[std::numeric_limits<size_t>::max() - place.index];
            } else {
                opreturn::RowView view;
                const ReadResult found{visibility ? record.readRow(place.key, view, visibility) : ReadResult::NOT_FOUND};
                if (cancelled()) return nullptr;
                if (found == ReadResult::FAILED) ++unreadable;
                if (found != ReadResult::FOUND || view.tx.txid != place.txid || view.vout != place.vout) continue;
                row.key = place.key;
                row.data = RowData(view, filter);
                confirmed.emplace(place.txid, place.vout);
            }
            result->rows.push_back(std::move(row));
        }
        const uint64_t removals{record.getRemovals()};
        result->removals = visibility ? visibility->removals : removals;
        if (removals == result->removals) {
            // A message that a block took in while the history was read can have been met in both lists.
            result->rows.erase(std::remove_if(result->rows.begin(), result->rows.end(), [&confirmed](const SortedRow& row) {
                return row.unconfirmed && confirmed.count({row.data.txid, row.data.vout});
            }), result->rows.end());
            result->unreadable += unreadable;
            break;
        }
        if (tries >= STALE_TRIES) {
            result->rows.clear();
            result->failed = true;
            break;
        }
    }
    // What went between the two reads is not counted either.
    result->found -= std::min<uint64_t>(result->found, kept.size() - result->rows.size());
    return result;
}

FextSortedModel::FextSortedModel(const FextMessageModel* cells, QObject* parent) : QAbstractTableModel(parent), m_cells(cells)
{
    qRegisterMetaType<fext::SortProgress>(PROGRESS_TYPE);
    qRegisterMetaType<fext::SortResultPtr>(RESULT_TYPE);
}

FextSortedModel::~FextSortedModel()
{
    endRead();
}

int FextSortedModel::rowCount(const QModelIndex& parent) const
{
    return fext::Guard(GuardPlace::LIST_MODEL, 0, [&] { return parent.isValid() ? 0 : rowsShown(); });
}

int FextSortedModel::columnCount(const QModelIndex& parent) const
{
    return fext::Guard(GuardPlace::LIST_MODEL, 0, [&] { return parent.isValid() ? 0 : int(FextMessageModel::COLUMN_COUNT); });
}

QVariant FextSortedModel::data(const QModelIndex& index, int role) const
{
    return fext::Guard(GuardPlace::LIST_MODEL, QVariant{}, [&]() -> QVariant {
        if (!index.isValid() || index.row() < 0 || index.row() >= rowsShown()) return {};
        const fext::SortedRow& row{m_result->rows[m_shown[size_t(index.row())]]};
        if (role == FextMessageModel::KeyRole) return QVariant::fromValue(itemKeyAt(index.row()));
        return m_cells->cellOf(row.data, row.unconfirmed, index.column(), role);
    });
}

QVariant FextSortedModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    return m_cells->headerData(section, orientation, role);
}

Qt::ItemFlags FextSortedModel::flags(const QModelIndex& index) const
{
    return fext::Guard(GuardPlace::LIST_MODEL, Qt::ItemFlags{}, [&] {
        return index.isValid() ? Qt::ItemFlags{Qt::ItemIsEnabled | Qt::ItemIsSelectable} : Qt::ItemFlags{};
    });
}

const FextRowData* FextSortedModel::rowDataAt(int row) const
{
    if (row < 0 || row >= rowsShown()) return nullptr;
    return &m_result->rows[m_shown[size_t(row)]].data;
}

FextItemKey FextSortedModel::itemKeyAt(int row) const
{
    if (row < 0 || row >= rowsShown()) return {};
    const fext::SortedRow& item{m_result->rows[m_shown[size_t(row)]]};
    // As FextMessageModel::itemKeyAt: a confirmed row by its key alone.
    if (!item.unconfirmed) return {FextMessageModel::RowKind::MESSAGE, item.key, {}, 0};
    return {FextMessageModel::RowKind::UNCONFIRMED, {}, item.data.txid, item.data.vout};
}

std::vector<FextItemKey> FextSortedModel::messageItems(int first, int last, size_t limit, size_t& total, bool newest) const
{
    first = std::max(first, 0);
    last = std::min(last, rowsShown() - 1);
    std::vector<FextItemKey> items;
    if (first > last) return items;
    const size_t count{size_t(last - first) + 1};
    total += count;
    // The last ones are "the newest" in chain order; here the first ones are what the user sorted for.
    (void)newest;
    for (int row = first; row <= last && items.size() < limit; ++row) {
        FextItemKey item{itemKeyAt(row)};
        const FextRowData& data{*rowDataAt(row)};
        item.txid = data.txid;
        item.vout = data.vout;
        items.push_back(item);
    }
    return items;
}

int FextSortedModel::rowAfterHidden(int row) const
{
    if (row < 0 || size_t(row) >= m_staying.size()) return row;
    size_t next{size_t(row)};
    while (next < m_staying.size() && !m_staying[next]) ++next;
    if (next < m_staying.size()) return int(next);
    next = size_t(row);
    while (next > 0 && !m_staying[next]) --next;
    return m_staying[next] ? int(next) : -1;
}

void FextSortedModel::start(std::shared_ptr<interfaces::OpReturnRecord> record)
{
    stop();
    m_record = std::move(record);
}

void FextSortedModel::stop()
{
    clear();
    if (m_worker) m_worker->stop();
    m_worker.reset();
    m_record.reset();
}

void FextSortedModel::endRead()
{
    if (m_cancel) m_cancel->store(true);
    m_cancel.reset();
    if (m_reply) m_reply->clear();
    m_reply.reset();
    m_read = 0;
}

void FextSortedModel::sort(const SortOrder& order, const fext::RowFilter& filter)
{
    if (!m_record || order.key == SortKey::CHAIN) return;
    endRead();
    m_order = order;
    m_filter = filter;
    m_failed = false;
    if (!m_worker) m_worker.reset(new FextWorker(m_record));
    fext::SortRequest request;
    request.ticket = ++m_ticket;
    request.order = order;
    request.filter = filter;
    if (m_max_rows > 0) request.max_rows = m_max_rows;
    m_cancel = std::make_shared<std::atomic<bool>>(false);
    m_reply = std::make_shared<FextReply>(this);
    const std::shared_ptr<std::atomic<bool>> cancel{m_cancel};
    const std::shared_ptr<FextReply> reply{m_reply};
    m_worker->submit([request, cancel, reply](interfaces::OpReturnRecord& record, const std::atomic<bool>& stop) {
        // The worker's flag is set with the read's own (stop()); a worker that ends otherwise takes the read with it.
        if (stop.load()) return;
        fext::SortResultPtr result;
        // A read that throws is one that failed.
        auto failed = std::make_shared<fext::SortResult>();
        failed->request = request;
        failed->failed = true;
        result = failed;
        fext::Guard(GuardPlace::LOADER, [&] {
            result = fext::ReadSorted(record, request, *cancel, [&](uint64_t read) {
                reply->post(PROGRESS_METHOD, PROGRESS_TYPE, fext::SortProgress{request.ticket, read});
            });
        });
        if (result && !cancel->load() && !stop.load()) reply->post(RESULT_METHOD, RESULT_TYPE, result);
    });
    Q_EMIT stateChanged();
}

void FextSortedModel::refresh()
{
    sort(m_order, m_filter);
}

void FextSortedModel::cancel()
{
    if (!m_cancel) return;
    if (!m_result || !decidedFromRows(m_filter)) {
        clear();
        return;
    }
    endRead();
    m_order = shownOrder();
    showRows(rowsPassing(m_filter));
    Q_EMIT stateChanged();
}

void FextSortedModel::clear()
{
    endRead();
    m_order = {};
    m_failed = false;
    m_new_unconfirmed = false;
    m_changed = false;
    if (m_result) {
        beginResetModel();
        m_shown.clear();
        m_result.reset();
        endResetModel();
    }
    Q_EMIT stateChanged();
}

bool FextSortedModel::decidedFromRows(const fext::RowFilter& filter) const
{
    const fext::RowFilter& read{m_result->request.filter};
    // Rules that need the whole text, or the order in which the texts were met.
    if (filter.ascii_only != read.ascii_only || filter.hide_repeated != read.hide_repeated) return false;
    // The rows hold the hash of their text under the key of the lists they were read with.
    if (filter.moderation && !filter.moderation->texts.empty() && (!read.moderation || read.moderation->key != filter.moderation->key)) return false;
    switch (fext::CompareFilters(read, filter)) {
    case fext::FilterChange::SAME:
    case fext::FilterChange::HIDES_MESSAGES:
    case fext::FilterChange::HIDES:
        return true;
    case fext::FilterChange::SHOWS_MESSAGES:
    case fext::FilterChange::OTHER:
        return false;
    }
    return false;
}

std::vector<uint32_t> FextSortedModel::rowsPassing(const fext::RowFilter& filter) const
{
    std::vector<uint32_t> rows;
    for (size_t i = 0; i < m_result->rows.size(); ++i) {
        if (Passes(m_result->rows[i].data, filter)) rows.push_back(uint32_t(i));
    }
    return rows;
}

void FextSortedModel::setFilter(const fext::RowFilter& filter)
{
    if (m_order.key == SortKey::CHAIN) return;
    // While a read is out, the rows held are of the read before it: they lose what is hidden now, so that a message
    // the user hides goes at once, and the read starts again with the new filter.
    if (m_result && decidedFromRows(filter)) showRows(rowsPassing(filter));
    if (m_result && !m_cancel && decidedFromRows(filter)) {
        m_filter = filter;
        Q_EMIT stateChanged();
        return;
    }
    sort(m_order, filter);
}

void FextSortedModel::showRows(std::vector<uint32_t> rows)
{
    if (rows == m_shown) return;
    // Both lists are sorted: one pass tells the new row of each old one, or that it goes.
    std::vector<int> new_row(m_shown.size(), -1);
    m_staying.assign(m_shown.size(), false);
    m_hiding_rows = false;
    for (size_t before = 0, after = 0; before < m_shown.size(); ++before) {
        while (after < rows.size() && rows[after] < m_shown[before]) ++after;
        if (after < rows.size() && rows[after] == m_shown[before]) {
            new_row[before] = int(after);
            m_staying[before] = true;
        } else {
            m_hiding_rows = true;
        }
    }
    Q_EMIT layoutAboutToBeChanged({}, QAbstractItemModel::VerticalSortHint);
    m_shown = std::move(rows);
    const QModelIndexList from{persistentIndexList()};
    QModelIndexList to;
    for (const QModelIndex& index : from) {
        const int row{new_row[size_t(index.row())]};
        to << (row >= 0 ? createIndex(row, index.column()) : QModelIndex{});
    }
    changePersistentIndexList(from, to);
    Q_EMIT layoutChanged({}, QAbstractItemModel::VerticalSortHint);
    m_hiding_rows = false;
    m_staying.clear();
}

FextSortedModel::State FextSortedModel::state() const
{
    State state;
    state.order = m_order;
    state.reading = bool(m_cancel);
    state.read = m_read;
    state.failed = m_failed;
    if (!m_result) return state;
    state.ready = true;
    state.shown = m_shown.size();
    state.found = m_result->found - std::min<uint64_t>(m_result->found, m_result->rows.size() - m_shown.size());
    state.read_all = m_result->read_all;
    state.history_missing = m_result->history_missing;
    state.searched_in_part = m_result->searched_in_part;
    state.unreadable = m_result->unreadable;
    state.unconfirmed_partial = m_result->unconfirmed_partial;
    state.failed_blocks = m_result->failed_blocks;
    state.new_messages = m_new_unconfirmed || m_added_generation > m_result->generation;
    state.changed = m_changed || m_changed_generation > m_result->generation;
    return state;
}

void FextSortedModel::applyRecordChange(const opreturn::RecordChange& change)
{
    if (change.kinds & opreturn::RecordChange::ROWS_ADDED) {
        // Messages of new blocks, or of older blocks that the index read now.
        uint64_t& generation{change.new_rows > 0 ? m_added_generation : m_changed_generation};
        generation = std::max(generation, change.generation);
    }
    if (change.kinds & opreturn::RecordChange::ROWS_REMOVED) m_changed_generation = std::max(m_changed_generation, change.generation);
    if (m_order.key == SortKey::CHAIN) return;
    if ((change.kinds & opreturn::RecordChange::ROWS_UPDATED) && m_result) {
        // Messages got their payer and their fee: that moves them in these orders, may let them pass a rule, and fills in
        // the cells of those that wait for them.
        const SortKey key{shownOrder().key};
        bool concerns{key == SortKey::PAID_BY || key == SortKey::FEE_RATE || fext::NeedsCoins(m_filter)};
        for (size_t i = 0; i < m_shown.size() && !concerns; ++i) {
            const FextRowData& row{m_result->rows[m_shown[i]].data};
            concerns = row.paid_by_kind == opreturn::PaidByKind::PENDING && row.height >= change.updated.lo && row.height <= change.updated.hi;
        }
        if (concerns) m_changed_generation = std::max(m_changed_generation, change.generation);
    }
    // The index was switched off or built anew: no range says so.
    if (m_result && m_record && m_record->getRemovals() != m_result->removals) m_changed = true;
    if (m_failed && !m_result && !m_cancel) {
        refresh();
        return;
    }
    Q_EMIT stateChanged();
}

void FextSortedModel::applyMempoolChange()
{
    if (!m_result || !m_record || (m_new_unconfirmed && m_changed)) return;
    const opreturn::MempoolSnapshotRef mempool{m_record->getMempoolSnapshot()};
    std::set<uint256> shown;
    for (const fext::SortedRow& row : m_result->rows) {
        if (row.unconfirmed) shown.insert(row.data.txid);
    }
    if (mempool && mempool->epoch == m_result->mempool_epoch) {
        for (const std::shared_ptr<const opreturn::MempoolEntry>& entry : mempool->entries) {
            const bool known{shown.erase(entry->tx.txid) > 0};
            if (entry->sequence <= m_result->mempool_sequence) continue;
            // A message that came, or one of the list that a block took in or whose payer was looked up.
            (known ? m_changed : m_new_unconfirmed) = true;
        }
    }
    // Those left are no longer unconfirmed.
    if (!shown.empty()) m_changed = true;
    Q_EMIT stateChanged();
}

void FextSortedModel::refreshCells()
{
    if (m_shown.empty()) return;
    Q_EMIT dataChanged(index(0, 0), index(rowsShown() - 1, FextMessageModel::COLUMN_COUNT - 1));
}

void FextSortedModel::onProgress(const fext::SortProgress& progress)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        if (!m_cancel || progress.ticket != m_ticket) return;
        m_read = progress.read;
        Q_EMIT stateChanged();
    });
}

void FextSortedModel::onResult(const fext::SortResultPtr& result)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        if (!m_cancel || !result || result->request.ticket != m_ticket) return;
        endRead();
        m_failed = result->failed;
        if (result->failed) {
            // The rows of the read before stay, in their order, as long as they go with the filter.
            if (m_result && decidedFromRows(m_filter)) {
                m_order = shownOrder();
            } else if (m_result) {
                beginResetModel();
                m_shown.clear();
                m_result.reset();
                endResetModel();
            }
        } else {
            beginResetModel();
            m_result = result;
            m_shown.resize(result->rows.size());
            for (size_t i = 0; i < m_shown.size(); ++i) m_shown[i] = uint32_t(i);
            m_new_unconfirmed = false;
            m_changed = m_record && m_record->getRemovals() != result->removals;
            endResetModel();
            // What the unconfirmed list did while the history was read.
            applyMempoolChange();
        }
        Q_EMIT stateChanged();
        Q_EMIT readFinished();
    });
}
