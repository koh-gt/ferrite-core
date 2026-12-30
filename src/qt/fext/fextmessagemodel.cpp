// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextmessagemodel.h>

#include <qt/fext/displaytext.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/safeconnect.h>
#include <qt/guiutil.h>

#include <algorithm>
#include <utility>

#include <QDate>
#include <QDateTime>
#include <QLocale>
#include <QPalette>
#include <QTime>

namespace {

using opreturn::HeightRange;
using opreturn::RowKey;
using opreturn::VisibilityRef;
using fext::GuardPlace;

constexpr int32_t MAX_HEIGHT{std::numeric_limits<int32_t>::max()};

//! The position after every row of a height, and before every row of one.
RowKey After(int32_t height) { return {height, FextMessageModel::GAP_N}; }
RowKey Before(int32_t height) { return {height, 0}; }
//! The position just before a key: a forward read from there reads the key first.
RowKey PositionBefore(const RowKey& key) { return key.n > 0 ? RowKey{key.height, key.n - 1} : After(key.height - 1); }

//! A number as the list shows it, with the separators of the locale.
QString Number(int64_t number)
{
    return QLocale().toString(qlonglong(number));
}

QString Ellipsis()
{
    return QString(QChar(0x2026));
}

//! An address shortened to its first `head` and last `tail` characters, or whole when that is no shorter.
QString ShortAddress(const QString& address, int head, int tail)
{
    if (address.size() <= head + tail + 1) return address;
    return address.left(head) + Ellipsis() + address.right(tail);
}

} // namespace

FextMessageModel::FextMessageModel(QObject* parent)
    : QAbstractTableModel(parent),
      m_fixed_pitch_font{fext::FixedPitchFont()}
{
    setIconColor(QPalette().color(QPalette::Text));
    // The cells that one paint missed are asked for together, once the paint is over.
    m_want_timer.setSingleShot(true);
    m_want_timer.setInterval(0);
    fext::SafeConnect(&m_want_timer, &QTimer::timeout, this, GuardPlace::LIST_MODEL, [this] { requestWanted(); });
    m_retry_timer.setSingleShot(true);
    m_retry_timer.setInterval(RETRY_MS);
    fext::SafeConnect(&m_retry_timer, &QTimer::timeout, this, GuardPlace::LIST_MODEL, [this] { retry(); });
}

FextMessageModel::~FextMessageModel() = default;

int FextMessageModel::rowCount(const QModelIndex& parent) const
{
    return fext::Guard(GuardPlace::LIST_MODEL, 0, [&] { return parent.isValid() ? 0 : int(m_window.size() + m_unconfirmed.size()); });
}

int FextMessageModel::columnCount(const QModelIndex& parent) const
{
    return fext::Guard(GuardPlace::LIST_MODEL, 0, [&] { return parent.isValid() ? 0 : int(COLUMN_COUNT); });
}

Qt::ItemFlags FextMessageModel::flags(const QModelIndex& index) const
{
    return fext::Guard(GuardPlace::LIST_MODEL, Qt::ItemFlags{}, [&] {
        return index.isValid() ? Qt::ItemFlags{Qt::ItemIsEnabled | Qt::ItemIsSelectable} : Qt::ItemFlags{};
    });
}

bool FextMessageModel::RightAligned(int column)
{
    switch (column) {
    case BLOCK_COLUMN:
    case SIZE_COLUMN:
    case FEE_RATE_COLUMN:
    case OUTPUT_COLUMN:
    case BURNED_COLUMN:
        return true;
    default:
        return false;
    }
}

QVariant FextMessageModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    return fext::Guard(GuardPlace::LIST_MODEL, QVariant{}, [&]() -> QVariant {
        if (orientation != Qt::Horizontal) return {};
        if (role == Qt::TextAlignmentRole) return int((RightAligned(section) ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignVCenter);
        if (role == Qt::ToolTipRole) return SortableColumn(section) ? tr("Click to sort the table by this column") : QVariant{};
        if (role != Qt::DisplayRole && role != Qt::AccessibleTextRole) return {};
        switch (section) {
        case STATE_COLUMN:
            return role == Qt::AccessibleTextRole ? tr("State") : QString{};
        case TIME_COLUMN:
            return tr("Time");
        case BLOCK_COLUMN:
            return tr("Block");
        case PAID_BY_COLUMN:
            return tr("Paid by");
        case MESSAGE_COLUMN:
            return tr("Message");
        case SIZE_COLUMN:
            return tr("Size");
        case FEE_RATE_COLUMN:
            return tr("Fee (atom/vB)");
        case TRANSACTION_COLUMN:
            return tr("Transaction");
        case OUTPUT_COLUMN:
            return tr("Output");
        case BURNED_COLUMN:
            return tr("Burned");
        }
        return {};
    });
}

QStringList FextMessageModel::widestTexts(int column) const
{
    switch (column) {
    case TIME_COLUMN:
        // A two-digit day, month and hour in the locale's short date.
        return {GUIUtil::dateTimeStr(QDateTime(QDate(2026, 12, 28), QTime(23, 59)))};
    case BLOCK_COLUMN:
        return {tr("unconfirmed"), Number(9999999)};
    case PAID_BY_COLUMN:
        // A shortened address, its letters and digits mixed as an address mixes them (in a fixed-pitch font any
        // would do). A count of further inputs after it makes the text wider than the column; the delegate then
        // cuts the address in its middle, so that the count shows (the column would otherwise take the message's
        // room).
        return {ShortAddress(QStringLiteral("mfhXeSLceNuePxQ7wHdMmyEM2c5"), m_short_payers ? SHORT_PAYER_HEAD : PAYER_HEAD,
                             m_short_payers ? SHORT_PAYER_TAIL : PAYER_TAIL),
                tr("new coins (coinbase)")};
    case SIZE_COLUMN:
        return {tr("%1 kB").arg(QLocale().toString(999.9, 'f', 1))};
    case FEE_RATE_COLUMN:
        return {QLocale().toString(9999.9, 'f', 1)};
    case TRANSACTION_COLUMN:
        return {QStringLiteral("f").repeated(16) + Ellipsis()};
    case OUTPUT_COLUMN:
        return {QStringLiteral("9999")};
    case BURNED_COLUMN:
        return {m_amount_formatter ? m_amount_formatter(99999999) : QString{}};
    }
    return {};
}

int FextMessageModel::spanColumn(int row) const
{
    if (row < 0 || size_t(row) >= m_window.size()) return -1;
    const RowKey& entry{m_window[size_t(row)]};
    if (!isMessage(entry)) return 0;
    const auto it = m_cache.find(entry);
    return it != m_cache.end() && it->second.data.read == FextRowData::Read::FAILED ? int(PAID_BY_COLUMN) : -1;
}

QVariant FextMessageModel::data(const QModelIndex& index, int role) const
{
    return fext::Guard(GuardPlace::LIST_MODEL, QVariant{}, [&]() -> QVariant {
        if (!index.isValid() || index.row() < 0 || index.row() >= rowCount()) return {};
        const size_t row{size_t(index.row())};
        if (row >= m_window.size()) return rowData(&m_unconfirmed[row - m_window.size()], true, index.column(), role);
        const RowKey& entry{m_window[row]};
        if (isGap(entry)) return gapData(entry, index.column(), role);
        if (isFailed(entry)) return failedData(entry, index.column(), role);
        if (role == KindRole) return int(RowKind::MESSAGE);
        if (role == KeyRole) return QVariant::fromValue(FextItemKey{RowKind::MESSAGE, entry, {}, 0});
        bool outdated{false};
        const FextRowData* cell{cached(entry, &outdated)};
        // A cell an update made outdated shows until the one read again comes.
        if (!cell || outdated) want(entry);
        // A row that is not read yet, or that was removed before the notification arrived, shows a placeholder.
        if (!cell || cell->read == FextRowData::Read::NOT_FOUND) {
            if (index.column() != MESSAGE_COLUMN) return {};
            if (role == Qt::DisplayRole) return Ellipsis();
            if (role == Qt::AccessibleTextRole) return tr("Not read yet");
            if (role == ProgramTextRole) return true;
            return {};
        }
        if (cell->read == FextRowData::Read::FAILED) {
            // The block, then the text from Paid by to the end of the row (the view spans it), with how to try again;
            // a card shows the text in the card column.
            if (index.column() == BLOCK_COLUMN && (role == Qt::DisplayRole || role == Qt::AccessibleTextRole)) return Number(entry.height);
            if (index.column() == BLOCK_COLUMN && role == Qt::TextAlignmentRole) return int(Qt::AlignRight | Qt::AlignVCenter);
            if (index.column() != PAID_BY_COLUMN && !(m_cards_shown && index.column() == CARD_COLUMN)) return {};
            if (role == Qt::DisplayRole || role == Qt::AccessibleTextRole) return tr("This message could not be read. Try again.");
            if (role == Qt::ToolTipRole) return tr("Press Enter to read it again");
            if (role == ProgramTextRole) return true;
            return {};
        }
        return rowData(cell, false, index.column(), role);
    });
}

QVariant FextMessageModel::gapData(const RowKey& entry, int column, int role) const
{
    if (role == KindRole) return int(RowKind::GAP);
    if (role == KeyRole) return QVariant::fromValue(FextItemKey{RowKind::GAP, entry, {}, 0});
    // In the table the gap row spans every column, with its text in the first; a card shows it in the card column.
    if (column != STATE_COLUMN && !(m_cards_shown && column == CARD_COLUMN)) return {};
    if (role == ProgramTextRole) return true;
    if (role != Qt::DisplayRole && role != Qt::AccessibleTextRole) return {};
    const auto it = m_gap_rows.find(entry.height);
    if (it == m_gap_rows.end()) return {};
    // The text the history dialog lists the range with too.
    return fext::GapText(it->second.kind, entry.height, it->second.hi);
}

QVariant FextMessageModel::failedData(const RowKey& entry, int column, int role) const
{
    if (role == KindRole) return int(RowKind::FAILED);
    if (role == KeyRole) return QVariant::fromValue(FextItemKey{RowKind::FAILED, entry, {}, 0});
    // In the table the failed row spans every column, with its text in the first; a card shows it in the card column.
    if (column != STATE_COLUMN && !(m_cards_shown && column == CARD_COLUMN)) return {};
    if (role == ProgramTextRole) return true;
    // The row stands for every message of its block, and spans the Block column too: it names the block.
    if (role == Qt::DisplayRole || role == Qt::AccessibleTextRole) return tr("The messages of block %1 could not be read. Try again.").arg(Number(entry.height));
    if (role == Qt::ToolTipRole) return tr("Press Enter to read it again");
    return {};
}

QString FextMessageModel::paidByText(const FextRowData& row, bool full, bool narrow) const
{
    QString payer;
    switch (row.paid_by_kind) {
    case opreturn::PaidByKind::PENDING:
        payer = tr("looking up…");
        break;
    case opreturn::PaidByKind::UNAVAILABLE:
        payer = tr("not known");
        break;
    case opreturn::PaidByKind::COINBASE:
        payer = tr("new coins (coinbase)");
        break;
    case opreturn::PaidByKind::HOGEX:
        payer = tr("MWEB peg-out");
        break;
    case opreturn::PaidByKind::SCRIPT:
        if (row.paid_by_address.isEmpty()) {
            payer = tr("script");
        } else if (full) {
            payer = row.paid_by_address;
        } else {
            // The first and the last characters: enough to tell addresses apart, short enough for the column.
            payer = ShortAddress(row.paid_by_address, narrow ? SHORT_PAYER_HEAD : PAYER_HEAD, narrow ? SHORT_PAYER_TAIL : PAYER_TAIL);
        }
        break;
    }
    // The coin of the first input paid; the transaction's other inputs are counted after it.
    if (row.inputs > 1 && row.paid_by_kind == opreturn::PaidByKind::SCRIPT) return tr("%1 +%2").arg(payer, Number(row.inputs - 1));
    return payer;
}

QString FextMessageModel::messageText(const FextRowData& row) const
{
    if (row.blank_head) return tr("(no visible text in the first %1 bytes)").arg(Number(row.head_bytes));
    if (!row.blank) return row.preview.text();
    if (row.spaces == 0) return tr("(no visible text)");
    if (row.spaces == 1) return tr("(no visible text, 1 space)");
    return tr("(no visible text, %1 spaces)").arg(Number(int64_t(row.spaces)));
}

QString FextMessageModel::sizeText(uint32_t bytes) const
{
    // Bytes of the message, in decimal units as the composer counts them.
    if (bytes < 1000) return tr("%1 B").arg(bytes);
    if (bytes < 1000000) return tr("%1 kB").arg(QLocale().toString(bytes / 1e3, 'f', 1));
    return tr("%1 MB").arg(QLocale().toString(bytes / 1e6, 'f', 1));
}

QString FextMessageModel::feeRateText(const FextRowData& row) const
{
    if (row.fee < 0 || row.vsize == 0) return {};
    return QLocale().toString(double(row.fee) / row.vsize, 'f', 1);
}

QString FextMessageModel::cardHeader(const FextRowData& row) const
{
    QStringList parts;
    if (row.time > 0) parts << GUIUtil::dateTimeStr(row.time);
    // A card's header has the card's width: the payer is shortened as on a wide page, whatever the table needs.
    parts << paidByText(row, false, false) << sizeText(row.data_size);
    const QString fee_rate{feeRateText(row)};
    if (!fee_rate.isEmpty()) parts << tr("%1 atom/vB").arg(fee_rate);
    return parts.join(QStringLiteral(" ") + QChar(0x00B7) + QStringLiteral(" "));
}

QString FextMessageModel::cardDescription(const FextRowData& row, fext::MessageState state) const
{
    // What a screen reader says of a card besides its message: when, how long, and whether it is in a block. Paid by
    // is left out (it is in the Paid by column of the table, and in the details).
    const QString time{row.time > 0 ? GUIUtil::dateTimeStr(row.time) : QString{}};
    const QString bytes{Number(int64_t(row.data_size))};
    switch (state) {
    case fext::MessageState::CONFIRMED:
        return tr("%1, %2 bytes").arg(time, bytes);
    case fext::MessageState::UNCONFIRMED:
        return tr("%1, %2 bytes, unconfirmed").arg(time, bytes);
    case fext::MessageState::CONFIRMING:
        return tr("%1, %2 bytes, confirming").arg(time, bytes);
    }
    return {};
}

QVariant FextMessageModel::rowData(const FextRowData* row, bool unconfirmed, int column, int role) const
{
    const RowKind kind{unconfirmed ? RowKind::UNCONFIRMED : RowKind::MESSAGE};
    if (role == KindRole) return int(kind);
    // A confirmed row's key is answered by data(); this is an unconfirmed row.
    if (role == KeyRole) return QVariant::fromValue(FextItemKey{kind, {}, row->txid, row->vout});
    if (role == TxidRole) return fext::TxidText(row->txid);
    if (role == PaidByRole) return paidByText(*row, true, false);
    if (role == FlagsRole) return uint(row->flags);
    if (role == ProgramTextRole) return column == MESSAGE_COLUMN && (row->blank || row->blank_head);
    if (role == CutRole) return column == MESSAGE_COLUMN && !row->blank && !row->blank_head && row->preview_cut;
    const fext::MessageState state{!unconfirmed ? fext::MessageState::CONFIRMED : row->confirming ? fext::MessageState::CONFIRMING : fext::MessageState::UNCONFIRMED};
    if (role == StateRole) return int(state);
    if (role == CardHeaderRole) return column == CARD_COLUMN ? QVariant{cardHeader(*row)} : QVariant{};
    if (role == Qt::AccessibleDescriptionRole) return m_cards_shown && column == CARD_COLUMN ? QVariant{cardDescription(*row, state)} : QVariant{};
    if (role == Qt::DecorationRole) return column == STATE_COLUMN ? QVariant{m_state_icons[int(state)]} : QVariant{};
    if (role == Qt::FontRole) return FixedPitchColumn(column) ? QVariant{m_fixed_pitch_font} : QVariant{};
    if (role == Qt::TextAlignmentRole) return int((RightAligned(column) ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignVCenter);
    if (role != Qt::DisplayRole && role != Qt::AccessibleTextRole) return {};
    switch (column) {
    case STATE_COLUMN:
        if (role != Qt::AccessibleTextRole) return {};
        switch (state) {
        case fext::MessageState::CONFIRMED:
            return tr("confirmed");
        case fext::MessageState::UNCONFIRMED:
            return tr("unconfirmed");
        case fext::MessageState::CONFIRMING:
            return tr("confirming");
        }
        return {};
    case TIME_COLUMN:
        return row->time > 0 ? GUIUtil::dateTimeStr(row->time) : QString{};
    case BLOCK_COLUMN:
        return unconfirmed ? tr("unconfirmed") : Number(row->height);
    case PAID_BY_COLUMN:
        return paidByText(*row, false, m_short_payers);
    case MESSAGE_COLUMN:
        return messageText(*row);
    case SIZE_COLUMN:
        return sizeText(row->data_size);
    case FEE_RATE_COLUMN: {
        // An en dash while the fee is not known.
        const QString fee_rate{feeRateText(*row)};
        return fee_rate.isEmpty() ? QString(QChar(0x2013)) : fee_rate;
    }
    case TRANSACTION_COLUMN:
        return fext::TxidText(row->txid).left(16) + Ellipsis();
    case OUTPUT_COLUMN:
        return QString::number(row->vout);
    case BURNED_COLUMN:
        return row->value > 0 && m_amount_formatter ? m_amount_formatter(row->value) : QString{};
    }
    return {};
}

// ---- notifications and results ----

void FextMessageModel::start(FextLoader* loader, interfaces::OpReturnRecord* record)
{
    m_loader = loader;
    m_record = record;
    m_loader->setEpoch(m_epoch);
    requestRefresh();
}

void FextMessageModel::stop()
{
    m_loader = nullptr;
    m_record = nullptr;
    m_want_timer.stop();
    m_retry_timer.stop();
}

void FextMessageModel::applyRecordChange(const opreturn::RecordChange& change)
{
    if (!m_loader) return;
    // Removed heights: the next REFRESH drops their rows and reads them again.
    if ((change.kinds & opreturn::RecordChange::ROWS_REMOVED) && change.removed.lo <= change.removed.hi) addRemoved({change.removed});
    if ((change.kinds & opreturn::RecordChange::ROWS_UPDATED) && change.updated.lo <= change.updated.hi) {
        // A rule that needs to know who paid, or the fee, held back the rows of these heights until now
        // (fext::PassesRules): the next REFRESH reads the heights again, and those that pass come in.
        if (fext::NeedsCoins(m_filter)) addRemoved({change.updated});
        // Rows got the coins their transactions spend: their cells are read again.
        ++m_update_count;
        m_updates.emplace_back(m_update_count, change.updated);
        if (m_updates.size() > UPDATES_KEPT) m_updates.pop_front();
        // The update brings only what the rows' transactions spend (Paid by, the fee), never other rows: their cells
        // stay, marked outdated, until they are read again, so that the rows on the screen do not empty meanwhile.
        // They are asked for when they are painted (the view is told they changed), and those of the screen at once
        // when the model knows the screen.
        markOutdated(change.updated.lo, change.updated.hi);
        const auto range = entriesAt(change.updated.lo, change.updated.hi);
        if (range.first < range.second) {
            Q_EMIT dataChanged(index(int(range.first), 0), index(int(range.second) - 1, COLUMN_COUNT - 1));
        }
        wantScreenCells();
    }
    // Every notification, whatever it says, brings the window up to the index's snapshot.
    requestRefresh();
    // What waited for a notification is asked again, and the retries count from nothing.
    m_retries = 0;
    if (m_growth_waits) {
        m_growth_waits = false;
        growIfNeeded();
    }
    if (!m_retry_keys.empty()) {
        for (const RowKey& key : m_retry_keys) {
            m_asked_keys.erase(key);
            want(key);
        }
        m_retry_keys.clear();
    }
}

void FextMessageModel::applyMempoolChange()
{
    if (!m_loader) return;
    requestRefresh();
}

bool FextMessageModel::stillCurrent(const FextJobResult& result) const
{
    if (!result.visibility || !m_record) return false;
    return m_record->getRemovals() == result.visibility->removals;
}

bool FextMessageModel::newerThanWindow(const FextJobResult& result) const
{
    return m_initialized && result.visibility && result.visibility->removals != m_handled_removals;
}

void FextMessageModel::afterRefresh()
{
    // Only once the window has caught up with the index: else the keys would be read again with a counter the window
    // has not reached, and wait again (and a refresh that fails would make that a loop).
    if (!m_record || !m_initialized || m_handled_removals != m_record->getRemovals()) return;
    m_growth_after_refresh = false;
    for (const RowKey& key : m_keys_after_refresh) {
        m_asked_keys.erase(key);
        want(key);
    }
    m_keys_after_refresh.clear();
    requestCheck();
}

bool FextMessageModel::olderThanApplied(const FextJobResult& result) const
{
    if (!result.visibility) return false;
    if (result.visibility->generation < m_applied_generation) return true;
    // Sequence numbers of the unconfirmed list compare within one epoch only.
    return result.kind == FextJob::Kind::REFRESH && result.mempool_epoch != 0 && result.mempool_epoch == m_applied_mempool_epoch &&
           result.mempool_sequence < m_applied_mempool_sequence;
}

void FextMessageModel::applyResult(const FextJobResultPtr& result)
{
    if (m_in_flight > 0) --m_in_flight;
    if (!m_loader || !result) return;
    // The state of the loader's table of texts met, as of this job (any kind, any epoch: it is the loader's own).
    if (result->repeats_untracked != m_repeats_untracked) {
        m_repeats_untracked = result->repeats_untracked;
        Q_EMIT progressChanged();
    }
    if (result->kind == FextJob::Kind::ROWS) {
        if (result->epoch != m_epoch || result->skipped) return;
        if (result->gave_up) {
            // Asked again by the retry timer or at the next notification; until then the rows stay asked, so that
            // no paint asks again.
            m_retry_keys.insert(result->keys.begin(), result->keys.end());
            scheduleRetry();
            return;
        }
        if (!stillCurrent(*result)) {
            // Rows were removed while the result was on its way: the cells are read again.
            for (const RowKey& key : result->keys) {
                m_asked_keys.erase(key);
                want(key);
            }
            return;
        }
        if (newerThanWindow(*result)) {
            // Read after rows were removed that the window has not dropped yet: a key may name another row by now (a
            // block replaced under the same keys). The refresh comes first; the cells are read again once the window
            // has caught up, and until then they stay asked, so that no paint asks again.
            m_keys_after_refresh.insert(result->keys.begin(), result->keys.end());
            requestRefresh();
            return;
        }
        cacheRows(result->rows, result->update_count);
        emitChanged(result->keys);
        return;
    }
    if (result->kind == FextJob::Kind::FIND) {
        applyFind(*result);
        return;
    }
    if (result->kind == FextJob::Kind::CHECK) {
        applyCheck(*result);
        return;
    }

    // A window job: none is out now.
    m_window_job_out = false;
    const bool refresh{result->kind == FextJob::Kind::REFRESH};
    std::vector<HeightRange> removed;
    if (refresh) removed.swap(m_removed_out);
    if (result->epoch == m_epoch && !result->skipped) {
        if (result->gave_up || !stillCurrent(*result)) {
            // Rows were removed under each of its tries, or while the result was on its way: it would bring back
            // rows of a block that left the chain. The heights it was to read go back, and it is asked again: by the
            // retry timer (or the next notification) when it gave up, at once when it came too late.
            if (refresh) addRemoved(removed);
            if (!refresh) m_growth_waits = true;
            if (result->gave_up) {
                scheduleRetry();
            } else {
                m_refresh_wanted = true;
            }
        } else if (olderThanApplied(*result)) {
            // Results are applied in the order their jobs took their snapshots; the newer one applied holds
            // what this one would bring.
            if (refresh) addRemoved(removed);
        } else if (!refresh && newerThanWindow(*result)) {
            // Keys read after rows were removed that the window has not dropped yet: the window would hold keys of
            // two chains. The refresh comes first; the window grows again once it has caught up.
            m_growth_after_refresh = true;
            m_refresh_wanted = true;
        } else {
            if (m_keep_window_result) m_last_window_result = result;
            m_applied_generation = std::max(m_applied_generation, result->visibility->generation);
            if (refresh && result->mempool_epoch != 0) {
                if (result->mempool_epoch != m_applied_mempool_epoch) m_applied_mempool_sequence = 0;
                m_applied_mempool_epoch = result->mempool_epoch;
                m_applied_mempool_sequence = std::max(m_applied_mempool_sequence, result->mempool_sequence);
            }
            if (refresh) {
                applyRefresh(*result);
                afterRefresh();
            } else if (result->kind == FextJob::Kind::OLDER) {
                applyOlder(*result);
            } else {
                applyNewer(*result);
            }
        }
    } else if (refresh) {
        // A refresh for a filter that came to hide more, the window kept (narrowFilter): the heights it was to read
        // again wait for the next refresh, which narrowFilter asked for. (When the window was read anew, there are
        // none: clearWindow forgot them.)
        addRemoved(removed);
    }
    if (m_refresh_wanted) requestRefresh();
    growIfNeeded();
    Q_EMIT progressChanged();
}

void FextMessageModel::applyNewWindow(const FextJobResult& result)
{
    const VisibilityRef& visibility{result.visibility};
    removeEntries(0, m_window.size());
    m_block_hashes.clear();
    if (result.failed) {
        // Nothing could be read: the window is read anew by the retry timer or the next notification.
        m_initialized = false;
        scheduleRetry();
        Q_EMIT windowChanged();
        return;
    }
    m_older_pos = result.next;
    m_older_end = result.end;
    noteSearched(result);
    m_newer_pos = After(visibility->live_tip);
    m_newer_tip = visibility->live_tip;
    m_newer_end = true;
    // A snapshot without a tip (the index off, or not open yet) leaves the window to be read again from the newest
    // end once the index has one, instead of forward from height 0. One with a tip and nothing covered yet (a
    // rebuild) starts the window: its gap rows show what is still to be read.
    m_initialized = visibility->live_tip >= 0;
    m_handled_removals = visibility->removals;
    m_visibility = visibility;
    // What a first read brings is seen; what a window read anew brings above the count's tip is new.
    if (m_unread_start_pending && m_initialized) {
        m_unread_start_pending = false;
        // Seen: the unconfirmed rows, and the newest confirmed rows read (at most NEWEST_ROWS_READ), by their ids.
        std::vector<FextUnreadCount::MessageId> seen;
        for (const FextRowData& row : result.unconfirmed) seen.emplace_back(row.txid, row.vout);
        for (const auto& row : result.rows) {
            if (row.second.read == FextRowData::Read::LOADED) seen.emplace_back(row.second.txid, row.second.vout);
        }
        m_unread.start(std::max(visibility->live_tip, m_unread_seen_tip), seen);
    }
    countNewRows(result);
    // The cells first, so that the rows have them when they appear.
    cacheRows(result.rows, result.update_count);
    std::vector<RowKey> entries{result.keys};
    const std::vector<RowKey> failed{failedEntries(result)};
    const std::vector<RowKey> gaps{gapChanges(visibility, 0, MAX_HEIGHT)};
    entries.insert(entries.end(), failed.begin(), failed.end());
    entries.insert(entries.end(), gaps.begin(), gaps.end());
    std::sort(entries.begin(), entries.end());
    insertEntries(entries);
    rememberBlockHashes(result.block_hashes);
    setUnconfirmed(result.unconfirmed, result.unconfirmed_partial);
    if (!result.failed_heights.empty()) scheduleRetry();
    Q_EMIT windowChanged();
}

void FextMessageModel::applyRefresh(const FextJobResult& result)
{
    const VisibilityRef& visibility{result.visibility};
    if (result.from_newest) {
        applyNewWindow(result);
        return;
    }
    if (!m_initialized) return; // asked before the window was emptied; the next REFRESH reads it anew
    if (visibility->live_tip < 0) {
        // The index shows nothing (it was switched off, or stopped): the window is read again from the newest end
        // once it shows something. The unconfirmed rows stay: they do not depend on the index.
        resetWindow();
        setUnconfirmed(result.unconfirmed, result.unconfirmed_partial);
        return;
    }
    // The keys read: of the heights read again, and after the newest key; those of removed heights the window has
    // not read (beyond one of its ends) stay out, so that the window keeps no row outside its ends.
    std::vector<RowKey> keys;
    for (const RowKey& key : result.keys) {
        if (inside(key) || (result.read_newest && result.from < key)) keys.push_back(key);
    }
    // Whether an entry of a height read again goes: a row the job did not find there any more, or a failed row.
    const auto gone = [&](const RowKey& entry) { return !isGap(entry) && !(isMessage(entry) && std::binary_search(keys.begin(), keys.end(), entry)); };
    // 1. The rows of the heights the index named that the job no longer found go; those it found stay, with
    //    their cells read again (a height written again may hold other messages under the same keys).
    for (const HeightRange& range : result.removed) {
        const auto entries = entriesAt(range.lo, range.hi);
        removeIf(entries.first, entries.second, gone);
        dropCached(range.lo, range.hi);
        forgetBlockHashes(range.lo, range.hi);
    }
    // 2. With a new removal counter, every row at a height the snapshot does not show goes.
    const bool counter_new{visibility->removals != m_handled_removals};
    if (counter_new) dropNotShown(visibility);
    if (result.failed) {
        // A read failed where the job could not step past it: nothing it read counts. What was dropped stays
        // dropped, and the heights it was to read again wait for the next REFRESH.
        addRemoved(result.removed);
        scheduleRetry();
        Q_EMIT windowChanged();
        return;
    }
    noteSearched(result);
    if (counter_new) m_handled_removals = visibility->removals;
    int32_t reread_lo{MAX_HEIGHT};
    if (result.reread) {
        // ... and every row after the highest block that stands is replaced by what the job read there, in the same
        // way.
        reread_lo = result.reread_from.n == GAP_N ? result.reread_from.height + 1 : std::max(0, result.reread_from.height);
        removeIf(lowerIndex(result.reread_from), m_window.size(), [&](const RowKey& entry) { return entry != result.reread_from && gone(entry); });
        dropCached(reread_lo, MAX_HEIGHT);
        forgetBlockHashes(reread_lo, MAX_HEIGHT);
    }
    if (result.read_newest && result.end) {
        m_newer_pos = std::max(result.next, After(visibility->live_tip));
        m_newer_tip = visibility->live_tip;
    }
    m_visibility = visibility;
    // The count of new messages looks at a read that reached the newest row (a failed one returned above: it brings
    // no keys, and the heights it was to read are not read).
    if (result.reached_newest) countNewRows(result);
    // 3. The cells first, then the keys, the failed rows and the gap rows as the snapshot has them, inserted
    //    together.
    cacheRows(result.rows, result.update_count);
    std::vector<RowKey> entries{keys};
    const std::vector<RowKey> failed{failedEntries(result)};
    const std::vector<RowKey> gaps{gapChanges(visibility, 0, MAX_HEIGHT)};
    entries.insert(entries.end(), failed.begin(), failed.end());
    entries.insert(entries.end(), gaps.begin(), gaps.end());
    std::sort(entries.begin(), entries.end());
    insertEntries(entries);
    // The rows whose cells changed: those read, and those that stayed at heights read again (their cells went).
    std::vector<RowKey> changed;
    for (const auto& row : result.rows) changed.push_back(row.first);
    emitChanged(changed);
    std::vector<HeightRange> again{result.removed};
    if (result.reread) again.push_back({reread_lo, MAX_HEIGHT});
    for (const HeightRange& range : again) {
        const auto entries = entriesAt(range.lo, range.hi);
        if (entries.first < entries.second) Q_EMIT dataChanged(index(int(entries.first), 0), index(int(entries.second) - 1, COLUMN_COUNT - 1));
    }
    rememberBlockHashes(result.block_hashes);
    // 4. The unconfirmed rows follow the newest confirmed one.
    if (result.reached_newest) setUnconfirmed(result.unconfirmed, result.unconfirmed_partial);
    enforceCap();
    if (!result.failed_heights.empty()) scheduleRetry();
    Q_EMIT windowChanged();
}

void FextMessageModel::applyOlder(const FextJobResult& result)
{
    if (!m_initialized || m_older_end || result.from != m_older_pos) return;
    const int32_t old_lo{m_older_pos.height};
    m_older_pos = result.next;
    m_older_end = result.end;
    noteSearched(result);
    if (result.failed) {
        m_growth_waits = true;
        scheduleRetry();
    }
    // The gap rows of the heights just read, from the snapshot they were read with; the rest of the window keeps
    // those of the snapshot it was brought up to, until the next REFRESH. All of them go in above the window's
    // first row: one insert.
    std::vector<RowKey> entries{result.keys};
    const std::vector<RowKey> failed{failedEntries(result)};
    const std::vector<RowKey> gaps{gapChanges(result.visibility, 0, old_lo)};
    entries.insert(entries.end(), failed.begin(), failed.end());
    entries.insert(entries.end(), gaps.begin(), gaps.end());
    std::sort(entries.begin(), entries.end());
    insertEntries(entries);
    if (!result.failed_heights.empty()) scheduleRetry();
    enforceCap();
    Q_EMIT windowChanged();
}

void FextMessageModel::applyNewer(const FextJobResult& result)
{
    if (!m_initialized || m_newer_end || result.from != m_newer_pos) return;
    // The rows at and after a jump's anchor came: the window may grow at its oldest end now.
    m_newer_first = false;
    noteSearched(result);
    const int32_t old_hi{m_newer_pos.height};
    m_newer_pos = result.next;
    if (result.failed) {
        m_growth_waits = true;
        scheduleRetry();
    }
    if (result.end && !result.failed) {
        // The newest end is reached again: the next REFRESH reads after it, and the unconfirmed rows.
        m_newer_tip = result.visibility->live_tip;
        m_newer_pos = std::max(m_newer_pos, After(m_newer_tip));
        setNewerEnd(true);
        m_refresh_wanted = true;
    }
    std::vector<RowKey> entries{result.keys};
    const std::vector<RowKey> failed{failedEntries(result)};
    const std::vector<RowKey> gaps{gapChanges(result.visibility, std::max(0, old_hi), MAX_HEIGHT)};
    entries.insert(entries.end(), failed.begin(), failed.end());
    entries.insert(entries.end(), gaps.begin(), gaps.end());
    std::sort(entries.begin(), entries.end());
    insertEntries(entries);
    rememberBlockHashes(result.block_hashes);
    if (!result.failed_heights.empty()) scheduleRetry();
    enforceCap();
    Q_EMIT windowChanged();
}

std::vector<RowKey> FextMessageModel::failedEntries(const FextJobResult& result) const
{
    std::vector<RowKey> entries;
    for (const int32_t height : result.failed_heights) {
        const RowKey entry{height, FAILED_N};
        if (inside(entry) || (result.read_newest && result.from < entry)) entries.push_back(entry);
    }
    return entries;
}

bool FextMessageModel::inside(const RowKey& key) const
{
    if (!m_older_end && key < m_older_pos) return false;
    return m_newer_end ? key.height <= m_newer_tip : !(m_newer_pos < key);
}

void FextMessageModel::setViewport(int first_row, int last_row, int rows_per_screen)
{
    // Whether the search goes on depends on the screen (progress()): the line under the box follows it.
    const bool growing{progress().growing};
    m_view_first = first_row;
    m_view_last = last_row;
    m_rows_per_screen = std::max(1, rows_per_screen);
    m_viewport_known = true;
    if (progress().growing != growing) Q_EMIT progressChanged();
    if (!m_loader) return;
    wantScreenCells();
    growIfNeeded();
}

void FextMessageModel::wantScreenCells()
{
    // The cells of the screen and of one screen on either side.
    if (m_view_first < 0 || m_window.empty()) return;
    const size_t from{size_t(std::max(0, m_view_first - m_rows_per_screen))};
    const size_t to{std::min(m_window.size(), size_t(std::max(0, m_view_last)) + m_rows_per_screen + 1)};
    for (size_t i = from; i < to; ++i) {
        if (isMessage(m_window[i]) && !fresh(m_window[i])) want(m_window[i]);
    }
}

void FextMessageModel::growIfNeeded()
{
    if (!m_viewport_known || m_growth_waits || m_growth_after_refresh) return;
    const int ahead{SCREENS_AHEAD * m_rows_per_screen};
    // After a jump the rows at and after the anchor come first, so that its row shows at once.
    if (m_newer_first) requestNewer();
    if (m_view_first < ahead && !m_growth_stopped) requestOlder();
    // Back at the bottom of a window that dropped its newest end: it grows towards the newest end again.
    if (m_initialized && !m_newer_end && (m_view_last < 0 || m_view_last >= rowCount() - ahead)) requestNewer();
}

void FextMessageModel::retryRow(int row)
{
    if (row < 0 || size_t(row) >= m_window.size() || isGap(m_window[row])) return;
    if (isFailed(m_window[row])) {
        // The rows of the failed row's height are read again by a REFRESH, which replaces it with them.
        addRemoved({{m_window[row].height, m_window[row].height}});
        requestRefresh();
        return;
    }
    const auto it = m_cache.find(m_window[row]);
    if (it == m_cache.end() || it->second.data.read != FextRowData::Read::FAILED) return;
    uncache(m_window[row]);
    want(m_window[row]);
    Q_EMIT dataChanged(index(row, 0), index(row, COLUMN_COUNT - 1));
}

void FextMessageModel::setAmountFormatter(std::function<QString(CAmount)> formatter)
{
    m_amount_formatter = std::move(formatter);
    if (rowCount() > 0) Q_EMIT dataChanged(index(0, BURNED_COLUMN), index(rowCount() - 1, BURNED_COLUMN));
}

void FextMessageModel::setIconColor(const QColor& color)
{
    for (const fext::MessageState state : {fext::MessageState::CONFIRMED, fext::MessageState::UNCONFIRMED, fext::MessageState::CONFIRMING}) {
        m_state_icons[int(state)] = fext::StateIcon(state, color);
    }
    if (rowCount() > 0) Q_EMIT dataChanged(index(0, STATE_COLUMN), index(rowCount() - 1, STATE_COLUMN));
}

void FextMessageModel::setShortPayers(bool short_payers)
{
    if (short_payers == m_short_payers) return;
    m_short_payers = short_payers;
    if (rowCount() > 0) Q_EMIT dataChanged(index(0, PAID_BY_COLUMN), index(rowCount() - 1, PAID_BY_COLUMN));
}

std::vector<int> FextMessageModel::spanRowNumbers() const
{
    std::vector<int> rows;
    // The gap and failed rows are keys of their own in the window; a message whose read failed is a cached row.
    for (size_t row = 0; row < m_window.size(); ++row) {
        if (!isMessage(m_window[row])) rows.push_back(int(row));
    }
    for (const auto& cached : m_cache) {
        if (cached.second.data.read != FextRowData::Read::FAILED) continue;
        const size_t row{lowerIndex(cached.first)};
        if (row < m_window.size() && m_window[row] == cached.first) rows.push_back(int(row));
    }
    std::sort(rows.begin(), rows.end());
    return rows;
}

FextMessageModel::RowKind FextMessageModel::kindAt(int row) const
{
    if (row >= 0 && size_t(row) >= m_window.size()) return RowKind::UNCONFIRMED;
    if (row >= 0 && isGap(m_window[row])) return RowKind::GAP;
    if (row >= 0 && isFailed(m_window[row])) return RowKind::FAILED;
    return RowKind::MESSAGE;
}

const FextRowData* FextMessageModel::rowDataAt(int row) const
{
    if (row < 0 || row >= rowCount()) return nullptr;
    if (size_t(row) >= m_window.size()) return &m_unconfirmed[size_t(row) - m_window.size()];
    const RowKey& entry{m_window[size_t(row)]};
    if (!isMessage(entry)) return nullptr;
    const auto it = m_cache.find(entry);
    if (it == m_cache.end() || it->second.data.read != FextRowData::Read::LOADED) return nullptr;
    return &it->second.data;
}

std::vector<FextItemKey> FextMessageModel::messageItems(int first, int last, size_t limit, size_t& total, bool newest) const
{
    std::vector<FextItemKey> items;
    first = std::max(first, 0);
    last = std::min(last, rowCount() - 1);
    // The newest are the last rows: walked from the end, then turned back into the list's order.
    const int step{newest ? -1 : 1};
    for (int row = newest ? last : first; newest ? row >= first : row <= last; row += step) {
        FextItemKey item;
        if (size_t(row) < m_window.size()) {
            if (!isMessage(m_window[size_t(row)])) continue;
            item.key = m_window[size_t(row)];
            // The message the list read at the key, so that the export writes that one or none.
            const auto cached = m_cache.find(item.key);
            if (cached != m_cache.end() && cached->second.data.read == FextRowData::Read::LOADED) {
                item.txid = cached->second.data.txid;
                item.vout = cached->second.data.vout;
            }
        } else {
            const FextRowData& unconfirmed{m_unconfirmed[size_t(row) - m_window.size()]};
            item.kind = RowKind::UNCONFIRMED;
            item.txid = unconfirmed.txid;
            item.vout = unconfirmed.vout;
        }
        ++total;
        if (items.size() < limit) items.push_back(item);
    }
    if (newest) std::reverse(items.begin(), items.end());
    return items;
}

FextMessageModel::Anchor FextMessageModel::anchorAt(int row) const
{
    Anchor anchor;
    if (row < 0) return anchor;
    if (size_t(row) < m_window.size()) {
        anchor.key = m_window[row];
    } else {
        anchor.unconfirmed = true;
        anchor.unconfirmed_index = size_t(row) - m_window.size();
    }
    return anchor;
}

int FextMessageModel::rowOf(const Anchor& anchor) const
{
    const int rows{rowCount()};
    if (rows == 0) return -1;
    if (anchor.unconfirmed) return std::min(rows - 1, int(m_window.size() + anchor.unconfirmed_index));
    return std::min(rows - 1, int(lowerIndex(anchor.key)));
}

int FextMessageModel::placeRow(const Anchor& anchor) const
{
    const int rows{rowCount()};
    if (rows == 0 || !m_initialized) return -1;
    // The unconfirmed rows follow the newest confirmed one: they are there once the window reaches the newest end.
    if (anchor.unconfirmed) return m_newer_end ? std::min(rows - 1, int(m_window.size() + anchor.unconfirmed_index)) : -1;
    // Above what the window has read, or after it while rows after it may still come (a window read anew around the
    // anchor reads the rows after it first): not yet.
    if (!m_older_end && anchor.key < m_older_pos) return -1;
    const size_t at{lowerIndex(anchor.key)};
    if (!m_newer_end && (m_newer_pos < anchor.key || at == m_window.size())) return -1;
    return std::min(rows - 1, int(at));
}

FextItemKey FextMessageModel::itemKeyAt(int row) const
{
    FextItemKey item;
    if (row < 0 || row >= rowCount()) return item;
    if (size_t(row) < m_window.size()) {
        const RowKey& entry{m_window[size_t(row)]};
        item.kind = isGap(entry) ? RowKind::GAP : isFailed(entry) ? RowKind::FAILED : RowKind::MESSAGE;
        item.key = entry;
        return item;
    }
    const FextRowData& unconfirmed{m_unconfirmed[size_t(row) - m_window.size()]};
    item.kind = RowKind::UNCONFIRMED;
    item.txid = unconfirmed.txid;
    item.vout = unconfirmed.vout;
    return item;
}

int FextMessageModel::rowOfItem(const FextItemKey& item) const
{
    if (item.kind == RowKind::UNCONFIRMED) {
        for (size_t i = 0; i < m_unconfirmed.size(); ++i) {
            if (m_unconfirmed[i].txid == item.txid && m_unconfirmed[i].vout == item.vout) return int(m_window.size() + i);
        }
        return -1;
    }
    const size_t at{lowerIndex(item.key)};
    return at < m_window.size() && m_window[at] == item.key ? int(at) : -1;
}

std::pair<int, int> FextMessageModel::rowsBetween(const FextItemKey& first, const FextItemKey& last) const
{
    const std::pair<int, int> none{0, -1};
    int top{0};
    if (first.kind == RowKind::UNCONFIRMED) {
        top = rowOfItem(first);
        if (top < 0) return none;
    } else {
        top = int(lowerIndex(first.key));
    }
    int bottom{0};
    if (last.kind == RowKind::UNCONFIRMED) {
        bottom = rowOfItem(last);
        if (bottom < 0) bottom = int(m_window.size()) - 1;
    } else {
        bottom = int(std::upper_bound(m_window.begin(), m_window.end(), last.key) - m_window.begin()) - 1;
    }
    return {top, bottom};
}

bool FextMessageModel::settled() const
{
    return m_in_flight == 0 && !m_window_job_out && m_wanted.empty() && !m_want_timer.isActive() && !m_retry_timer.isActive() &&
           m_keys_after_refresh.empty() && !m_growth_after_refresh && !m_checking && m_check_ticket == 0;
}

void FextMessageModel::setWindowCapForTest(size_t cap, size_t drop)
{
    m_cap = cap;
    m_drop = std::max<size_t>(1, std::min(drop, cap));
}

// ---- the window ----

size_t FextMessageModel::lowerIndex(const RowKey& key) const
{
    return size_t(std::lower_bound(m_window.begin(), m_window.end(), key) - m_window.begin());
}

std::pair<size_t, size_t> FextMessageModel::entriesAt(int32_t lo, int32_t hi) const
{
    if (lo > hi) return {0, 0};
    const size_t first{lowerIndex(Before(lo))};
    const size_t last{hi == MAX_HEIGHT ? m_window.size() : lowerIndex(Before(hi + 1))};
    return {first, last};
}

void FextMessageModel::removeEntries(size_t first, size_t last)
{
    if (first >= last) return;
    beginRemoveRows(QModelIndex(), int(first), int(last) - 1);
    // The same key may come back with other rows (a reorganisation and back), so the cells of the messages that go
    // go too: a look-up of each while fewer entries go than the cache holds, else one pass over the cache's keys from
    // the first entry that goes to the last (no entry that stays lies between them).
    const bool many{last - first > m_cache.size()};
    if (many) dropCachedKeys(m_window[first], m_window[last - 1]);
    for (size_t i = first; i < last; ++i) {
        const RowKey& entry{m_window[i]};
        if (isGap(entry)) {
            m_gap_rows.erase(entry.height);
        } else if (isFailed(entry)) {
            m_failed_heights.erase(entry.height);
        } else {
            if (!many) uncache(entry);
            --m_message_entries;
        }
    }
    m_window.erase(m_window.begin() + first, m_window.begin() + last);
    endRemoveRows();
    // The view keeps the rows on the screen in place, so their numbers move with the rows removed above them.
    shiftViewport(first, -int(last - first));
}

void FextMessageModel::removeRows(size_t first, size_t last)
{
    removeIf(first, last, [](const RowKey& entry) { return !isGap(entry); });
}

void FextMessageModel::removeIf(size_t first, size_t last, const std::function<bool(const RowKey&)>& drop)
{
    // From the end, run by run, so that the indexes not handled yet stay as found.
    size_t end{std::min(last, m_window.size())};
    while (end > first) {
        while (end > first && !drop(m_window[end - 1])) --end;
        size_t begin{end};
        while (begin > first && drop(m_window[begin - 1])) --begin;
        removeEntries(begin, end);
        end = begin;
    }
}

void FextMessageModel::shiftViewport(size_t at, int delta)
{
    // A screen that showed no row says nothing about where the rows that come will be on it: the page tells again
    // once the view has laid them out (at first it shows the newest end).
    if (m_view_first < 0 && delta > 0) {
        m_viewport_known = false;
        return;
    }
    const auto shift = [&](int& row) {
        if (row < 0 || size_t(row) < at) return;
        row = delta >= 0 ? row + delta : std::max(int(at), row + delta);
    };
    shift(m_view_first);
    shift(m_view_last);
}

void FextMessageModel::insertEntries(const std::vector<RowKey>& entries)
{
    size_t i{0};
    while (i < entries.size()) {
        const size_t at{lowerIndex(entries[i])};
        if (at < m_window.size() && m_window[at] == entries[i]) {
            ++i; // already in the window
            continue;
        }
        // The run of entries that all go before the entry at `at`.
        size_t j{i + 1};
        while (j < entries.size() && (at == m_window.size() || entries[j] < m_window[at]) && entries[j] != entries[j - 1]) ++j;
        beginInsertRows(QModelIndex(), int(at), int(at + (j - i)) - 1);
        m_window.insert(m_window.begin() + at, entries.begin() + i, entries.begin() + j);
        for (size_t k = i; k < j; ++k) {
            if (isFailed(entries[k])) m_failed_heights.insert(entries[k].height);
        }
        m_message_entries += size_t(std::count_if(entries.begin() + i, entries.begin() + j, isMessage));
        endInsertRows();
        shiftViewport(at, int(j - i));
        i = j;
    }
}

void FextMessageModel::clearWindow()
{
    // Not read first: while the entries go, a view that asks where a place is (placeRow) is told that the window has
    // read nothing yet, so that its place waits for the window read anew. (With unconfirmed rows after the entries the
    // list is not empty meanwhile, and an anchor's place would be taken for the first unconfirmed row.)
    m_initialized = false;
    // The cache first: then removing the window's entries looks up none of their cells.
    m_cache.clear();
    m_cache_use.clear();
    removeEntries(0, m_window.size());
    m_gap_rows.clear();
    m_block_hashes.clear();
    m_wanted.clear();
    m_asked_keys.clear();
    m_retry_keys.clear();
    m_keys_after_refresh.clear();
    m_removed.clear();
    m_growth_waits = false;
    m_growth_after_refresh = false;
    m_older_pos = m_newer_pos = RowKey{};
    m_older_end = false;
    m_newer_end = true;
    m_newer_tip = -1;
    m_newer_first = false;
    m_growth_stopped = false;
    m_older_time = 0;
    m_searched_in_part = 0;
    m_unconfirmed_partial = false;
    m_unreadable = 0;
    // A refresh out reads for the old window: what it was to read is not needed any more.
    m_removed_out.clear();
    m_checking = false;
    m_check_ticket = 0;
    m_check_keys.clear();
    // Cell reads asked before are ignored from now on, and those still queued are not made; the job that runs for
    // the old epoch stops at its next read.
    beginEpoch();
}

void FextMessageModel::beginEpoch()
{
    ++m_epoch;
    if (m_loader) m_loader->setEpoch(m_epoch);
}

void FextMessageModel::beginFilterEpoch()
{
    // The jobs of the old filter are dropped (a refresh's heights come back, and the caller asks for a refresh), and
    // the cells asked are asked again, but those that wait for the retry timer or for a refresh, which stay asked.
    beginEpoch();
    std::vector<RowKey> again;
    for (const RowKey& key : m_asked_keys) {
        if (!m_retry_keys.count(key) && !m_keys_after_refresh.count(key)) again.push_back(key);
    }
    for (const RowKey& key : again) {
        m_asked_keys.erase(key);
        want(key);
    }
}

void FextMessageModel::resetWindow()
{
    clearWindow();
    Q_EMIT windowChanged();
    requestRefresh();
    Q_EMIT progressChanged();
}

void FextMessageModel::setFilter(const fext::RowFilter& filter)
{
    // Another filter may hide the messages taken out by their ids for other reasons too: showAgain no longer knows.
    m_taken_out.clear();
    m_filter = filter;
    if (m_loader) resetWindow();
}

void FextMessageModel::setFilter(const fext::RowFilter& filter, const RowKey& anchor)
{
    m_taken_out.clear();
    m_filter = filter;
    jumpTo(anchor);
}

bool FextMessageModel::narrowFilter(const fext::RowFilter& filter)
{
    std::vector<COutPoint> hidden;
    const fext::FilterChange change{fext::CompareFilters(m_filter, filter, &hidden)};
    if (change == fext::FilterChange::OTHER || change == fext::FilterChange::SHOWS_MESSAGES) return false;
    m_filter = filter;
    if (!m_loader || change == fext::FilterChange::SAME) return true;
    beginFilterEpoch();
    bool check{change == fext::FilterChange::HIDES};
    // A rule that hides more may hide the messages taken out by their ids too: showAgain no longer knows.
    if (check) m_taken_out.clear();
    if (!check) {
        // Messages hidden by their transaction and output: their rows are among the cells the model holds (the rows
        // the user chose were read) or the unconfirmed rows. One found in neither has the loader decide the window.
        std::set<COutPoint> ids(hidden.begin(), hidden.end());
        std::vector<RowKey> keys;
        std::vector<std::pair<COutPoint, TakenOut>> taken_out;
        for (const auto& cached : m_cache) {
            const COutPoint id(cached.second.data.txid, cached.second.data.vout);
            if (!ids.erase(id)) continue;
            keys.push_back(cached.first);
            taken_out.push_back({id, {false, cached.first}});
        }
        std::vector<FextRowData> shown;
        for (const FextRowData& row : m_unconfirmed) {
            const COutPoint id(row.txid, row.vout);
            if (!ids.erase(id)) {
                shown.push_back(row);
            } else {
                taken_out.push_back({id, {true, {}}});
            }
        }
        // Where they were, for showAgain: only while the window holds keys of the index's removal counter, and all
        // under one counter and one tip (an earlier one forgets those taken out before).
        const int32_t tip{m_newer_end ? m_newer_tip : -1};
        if (!m_record || m_record->getRemovals() != m_handled_removals) {
            m_taken_out.clear();
        } else {
            if (m_taken_out_removals != m_handled_removals || m_taken_out_tip != tip) m_taken_out.clear();
            m_taken_out_removals = m_handled_removals;
            m_taken_out_tip = tip;
            m_taken_out.insert(taken_out.begin(), taken_out.end());
        }
        removeHidden(keys);
        if (shown.size() < m_unconfirmed.size()) {
            m_hiding_rows = true;
            setUnconfirmed(std::move(shown), m_unconfirmed_partial);
            m_hiding_rows = false;
        }
        check = !ids.empty();
    }
    if (check) {
        m_checking = !m_window.empty();
        m_check_screen = true;
        m_check_below = opreturn::ROW_KEY_AFTER_ALL;
        m_check_floor = m_window.empty() ? RowKey{} : m_window.front();
        m_check_ticket = 0;
        m_check_keys.clear();
        requestCheck();
    }
    // The unconfirmed rows and the newest end under the new filter.
    requestRefresh();
    Q_EMIT progressChanged();
    return true;
}

bool FextMessageModel::showAgain(const fext::RowFilter& filter)
{
    std::vector<COutPoint> shown;
    if (fext::CompareFilters(m_filter, filter, nullptr, &shown) != fext::FilterChange::SHOWS_MESSAGES) return false;
    if (!m_loader) {
        m_filter = filter;
        return true;
    }
    if (filter.hide_repeated && filter.moderation) return false;
    if (!m_record || m_record->getRemovals() != m_taken_out_removals || m_handled_removals != m_taken_out_removals) return false;
    std::vector<RowKey> keys;
    for (const COutPoint& id : shown) {
        const auto taken = m_taken_out.find(id);
        if (taken == m_taken_out.end()) return false;
        if (taken->second.unconfirmed) {
            if (!m_newer_end || m_newer_tip != m_taken_out_tip) return false;
        } else if (m_initialized && inside(taken->second.key)) {
            keys.push_back(taken->second.key);
        }
    }
    for (const COutPoint& id : shown) m_taken_out.erase(id);
    m_filter = filter;
    beginFilterEpoch();
    std::sort(keys.begin(), keys.end());
    insertInPlace(keys);
    // The unconfirmed rows and the newest end under the new filter.
    requestRefresh();
    Q_EMIT progressChanged();
    return true;
}

void FextMessageModel::removeHidden(const std::vector<RowKey>& keys)
{
    // The rows of the keys: messages the window holds, a binary search for each.
    std::vector<int> rows;
    for (const RowKey& key : keys) {
        const size_t at{lowerIndex(key)};
        if (at < m_window.size() && m_window[at] == key && isMessage(key)) rows.push_back(int(at));
    }
    std::sort(rows.begin(), rows.end());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
    if (rows.empty()) return;
    m_hiding_rows = true;
    if (rows.back() - rows.front() + 1 == int(rows.size())) {
        // Neighbours (a Delete of one row or of a run of rows): one removal.
        removeEntries(size_t(rows.front()), size_t(rows.back()) + 1);
    } else {
        // Rows in many places (a rule hides every other row): one removal per run would cost a pass over the window,
        // in the model and in Qt's views, for each run.
        removeInOnePass(rows);
    }
    m_hiding_rows = false;
}

void FextMessageModel::removeInOnePass(const std::vector<int>& rows)
{
    m_rows_change.removed = rows;
    Q_EMIT layoutAboutToBeChanged(QList<QPersistentModelIndex>(), QAbstractItemModel::VerticalSortHint);
    // Each row moves up by the rows that go before it; the persistent indexes of those that go become invalid.
    const auto gone_before = [&](int row) { return int(std::lower_bound(rows.begin(), rows.end(), row) - rows.begin()); };
    const QModelIndexList from{persistentIndexList()};
    QModelIndexList to;
    to.reserve(from.size());
    for (const QModelIndex& moved : from) {
        const int before{gone_before(moved.row())};
        const bool goes{size_t(before) < rows.size() && rows[size_t(before)] == moved.row()};
        to.append(goes ? QModelIndex() : index(moved.row() - before, moved.column()));
    }
    for (const int row : rows) {
        const RowKey& entry{m_window[size_t(row)]};
        if (isGap(entry)) {
            m_gap_rows.erase(entry.height);
        } else if (isFailed(entry)) {
            m_failed_heights.erase(entry.height);
        } else {
            uncache(entry);
            --m_message_entries;
        }
    }
    // The window in one pass from the first row that goes: each entry that stays moves up over those that go.
    size_t write{size_t(rows.front())};
    size_t next{0};
    for (size_t read = write; read < m_window.size(); ++read) {
        if (next < rows.size() && size_t(rows[next]) == read) {
            ++next;
            continue;
        }
        m_window[write++] = m_window[read];
    }
    m_window.erase(m_window.begin() + write, m_window.end());
    changePersistentIndexList(from, to);
    // The rows of the screen the model last heard of move as the rows do (one that went: to the row after it).
    for (int* const row : {&m_view_first, &m_view_last}) {
        if (*row >= 0) *row -= gone_before(*row);
    }
    Q_EMIT layoutChanged(QList<QPersistentModelIndex>(), QAbstractItemModel::VerticalSortHint);
    m_rows_change = RowsChange{};
}

int FextMessageModel::rowAfterHidden(int row) const
{
    const std::vector<int>& gone{m_rows_change.removed};
    const auto at = std::lower_bound(gone.begin(), gone.end(), row);
    if (at == gone.end() || *at != row) return row;
    // The run of rows that go around it.
    auto last = at;
    while (last + 1 != gone.end() && *(last + 1) == *last + 1) ++last;
    auto first = at;
    while (first != gone.begin() && *(first - 1) == *first - 1) --first;
    if (*last + 1 < rowCount()) return *last + 1;
    return *first - 1;
}

void FextMessageModel::insertInPlace(const std::vector<RowKey>& entries)
{
    // Where each goes: before the entry of the window at its lower bound (`points`, ascending).
    std::vector<size_t> points;
    std::vector<RowKey> added;
    for (const RowKey& entry : entries) {
        const size_t point{lowerIndex(entry)};
        if ((point < m_window.size() && m_window[point] == entry) || (!added.empty() && added.back() == entry)) continue;
        points.push_back(point);
        added.push_back(entry);
    }
    if (added.empty()) return;
    if (points.front() == points.back()) {
        // Between the same two entries: one insertion.
        insertEntries(added);
        return;
    }
    m_rows_change.inserted.clear();
    for (size_t i = 0; i < added.size(); ++i) m_rows_change.inserted.push_back(int(points[i] + i));
    Q_EMIT layoutAboutToBeChanged(QList<QPersistentModelIndex>(), QAbstractItemModel::VerticalSortHint);
    // Each row moves down by the entries that go in before it. Its index is made with createIndex, not index(): the
    // new numbers of the last rows are past the rows the model has until the window is made longer below, and index()
    // would answer an invalid index for them, which would lose the current row and the selected rows there.
    const auto added_before = [&](int row) { return int(std::upper_bound(points.begin(), points.end(), size_t(row)) - points.begin()); };
    const QModelIndexList from{persistentIndexList()};
    QModelIndexList to;
    to.reserve(from.size());
    for (const QModelIndex& moved : from) to.append(createIndex(moved.row() + added_before(moved.row()), moved.column()));
    // The window made longer, then filled from its end: the entries that move down, each added one in its place.
    size_t read{m_window.size()};
    m_window.resize(m_window.size() + added.size());
    size_t write{m_window.size()};
    for (size_t i = added.size(); i > 0; --i) {
        while (read > points[i - 1]) m_window[--write] = m_window[--read];
        m_window[--write] = added[i - 1];
    }
    for (const RowKey& entry : added) {
        if (isFailed(entry)) m_failed_heights.insert(entry.height);
        if (isMessage(entry)) ++m_message_entries;
    }
    changePersistentIndexList(from, to);
    // As shiftViewport does for an insertion: a screen that showed no row is told again by the page.
    if (m_view_first < 0) m_viewport_known = false;
    for (int* const row : {&m_view_first, &m_view_last}) {
        if (*row >= 0) *row += added_before(*row);
    }
    Q_EMIT layoutChanged(QList<QPersistentModelIndex>(), QAbstractItemModel::VerticalSortHint);
    m_rows_change = RowsChange{};
}

void FextMessageModel::requestCheck()
{
    if (!m_loader || !m_checking || m_check_ticket != 0) return;
    // Rows were removed that the window has not dropped yet, so a key may name another row: the check goes on once a
    // refresh has brought the window up to the index (afterRefresh).
    if (!m_record || m_handled_removals != m_record->getRemovals()) {
        requestRefresh();
        return;
    }
    FextJob job{makeJob(FextJob::Kind::CHECK)};
    m_check_out_screen = m_check_screen;
    if (m_check_screen) {
        // The rows of the screen and of one screen on either side first, so that the screen changes at once.
        m_check_screen = false;
        if (m_view_first >= 0) {
            const size_t from{size_t(std::max(0, m_view_first - m_rows_per_screen))};
            const size_t to{std::min(m_window.size(), size_t(std::max(0, m_view_last)) + m_rows_per_screen + 1)};
            for (size_t i = to; i > from && job.keys.size() < fext::CHECK_KEYS; --i) {
                if (isMessage(m_window[i - 1])) job.keys.push_back(m_window[i - 1]);
            }
        }
    }
    if (job.keys.empty()) {
        // Then the window from the newest end down, as the list reads it (the first copy of a repeated text met is
        // usually the newest).
        m_check_out_screen = false;
        for (size_t i = lowerIndex(m_check_below); i > 0 && job.keys.size() < fext::CHECK_KEYS; --i) {
            const RowKey& entry{m_window[i - 1]};
            if (entry < m_check_floor) break;
            if (isMessage(entry)) job.keys.push_back(entry);
        }
    }
    if (job.keys.empty()) {
        // Every row of the window has been decided again.
        m_checking = false;
        return;
    }
    m_check_ticket = job.ticket;
    m_check_keys = job.keys;
    submit(std::move(job));
}

void FextMessageModel::applyCheck(const FextJobResult& result)
{
    // A check for an earlier filter, or for a window read anew since, counts no more.
    if (result.ticket != m_check_ticket) return;
    m_check_ticket = 0;
    std::vector<RowKey> keys;
    keys.swap(m_check_keys);
    if (result.epoch != m_epoch || result.skipped || result.gave_up || !stillCurrent(result) || newerThanWindow(result)) {
        // Rows were removed under it, or while it was on its way: a key may have named another row. The same rows are
        // decided again, after the retry timer, or once a refresh has brought the window up to the index.
        if (m_check_out_screen) m_check_screen = true;
        if (result.gave_up) {
            scheduleRetry();
        } else {
            requestCheck();
        }
        return;
    }
    std::vector<RowKey> hidden{result.keys};
    std::sort(hidden.begin(), hidden.end());
    removeHidden(hidden);
    if (!m_check_out_screen && result.checked > 0) m_check_below = keys[std::min(result.checked, keys.size()) - 1];
    noteSearched(result);
    if (!hidden.empty() || result.searched_in_part || result.unreadable) Q_EMIT progressChanged();
    requestCheck();
}

void FextMessageModel::jumpTo(const RowKey& anchor)
{
    if (!m_loader) return;
    clearWindow();
    // An empty window at the anchor: it has read nothing, and grows from there in both directions (OLDER reads
    // before m_older_pos, NEWER after m_newer_pos).
    m_initialized = true;
    m_older_pos = anchor;
    m_newer_pos = PositionBefore(anchor);
    setNewerEnd(false);
    m_newer_first = true;
    // Until the window reaches the newest end again, it was last brought up to the snapshot the model knows.
    m_newer_tip = m_visibility ? m_visibility->live_tip : -1;
    if (m_visibility) m_handled_removals = m_visibility->removals;
    Q_EMIT windowChanged();
    growIfNeeded();
    Q_EMIT progressChanged();
}

void FextMessageModel::find(const FextJob::Find& find)
{
    if (!m_loader) return;
    m_find = find;
    m_find_retried = false;
    FextJob job{makeJob(FextJob::Kind::FIND)};
    job.find = find;
    m_find_ticket = job.ticket;
    submit(std::move(job));
}

void FextMessageModel::applyFind(const FextJobResult& result)
{
    // Only the find asked last counts.
    if (result.ticket != m_find_ticket) return;
    // A find that did not run (a new epoch began before it ran, or while it ran), that rows were removed under at
    // every try, or that was read before rows were removed (while it was on its way: what it found may be gone) is
    // asked once more.
    const bool not_run{result.skipped || result.epoch != m_epoch || result.gave_up || !stillCurrent(result)};
    if (not_run && !m_find_retried) {
        m_find_retried = true;
        FextJob job{makeJob(FextJob::Kind::FIND)};
        job.find = m_find;
        m_find_ticket = job.ticket;
        submit(std::move(job));
        return;
    }
    m_find_ticket = 0;
    FindOutcome outcome;
    outcome.found = not_run ? FextJobResult::Found::NONE : result.found;
    outcome.failed = not_run || result.failed;
    outcome.anchor = result.anchor;
    outcome.height = result.found_height;
    if (m_find.what == FextJob::Find::What::TRANSACTION) outcome.txid = m_find.txid;
    m_last_find = outcome;
    if (!outcome.failed) {
        if (outcome.found == FextJobResult::Found::ROW || outcome.found == FextJobResult::Found::POSITION) {
            if (result.visibility && (!m_visibility || result.visibility->generation >= m_visibility->generation)) m_visibility = result.visibility;
            jumpTo(outcome.anchor);
        } else if (outcome.found == FextJobResult::Found::UNCONFIRMED && !(m_initialized && m_newer_end)) {
            // The unconfirmed rows follow the newest confirmed one: the window is read from the newest end.
            resetWindow();
        }
    }
    Q_EMIT findFinished();
}

int FextMessageModel::rowOfFind() const
{
    switch (m_last_find.found) {
    case FextJobResult::Found::ROW: {
        const size_t at{lowerIndex(m_last_find.anchor)};
        if (at == m_window.size() || m_window[at] != m_last_find.anchor) return -1;
        // A transaction's row once its cell says it is that transaction's: a block replaced since the find may hold
        // another one under the same key. Its cell is asked for until then.
        if (!m_last_find.txid.IsNull()) {
            const FextRowData* const row{cached(m_last_find.anchor)};
            if (!row || row->read != FextRowData::Read::LOADED) {
                want(m_last_find.anchor);
                return -1;
            }
            if (row->txid != m_last_find.txid) return -1;
        }
        return int(at);
    }
    case FextJobResult::Found::POSITION: {
        // The first row at or after the block's first position, once the window holds rows there.
        const size_t at{lowerIndex(m_last_find.anchor)};
        return at < m_window.size() ? int(at) : -1;
    }
    case FextJobResult::Found::UNCONFIRMED:
        for (size_t i = 0; i < m_unconfirmed.size(); ++i) {
            if (m_unconfirmed[i].txid == m_last_find.txid) return int(m_window.size() + i);
        }
        return -1;
    case FextJobResult::Found::NONE:
    case FextJobResult::Found::HIDDEN:
    case FextJobResult::Found::BEYOND_TIP:
        break;
    }
    return -1;
}

void FextMessageModel::setJumpTarget(const RowKey& key)
{
    m_last_find = FindOutcome{};
    m_last_find.found = FextJobResult::Found::ROW;
    m_last_find.anchor = key;
}

void FextMessageModel::forgetFind()
{
    m_find_ticket = 0;
    m_last_find = FindOutcome{};
}

FextMessageModel::Progress FextMessageModel::progress() const
{
    Progress progress;
    progress.found = m_message_entries + m_unconfirmed.size();
    progress.oldest_end = m_initialized && m_older_end;
    progress.oldest_height = m_initialized && m_older_pos.height >= 0 && m_older_pos.height < MAX_HEIGHT ? m_older_pos.height : -1;
    progress.oldest_time = m_older_time;
    // The search goes on whatever job is out (a refresh after a notification comes between two of its slices), until
    // it is stopped or reaches the oldest end, while the screen is near the window's top; else it waits for the user
    // to scroll up.
    progress.growing = !progress.oldest_end && !m_growth_stopped && (!m_viewport_known || m_view_first < SCREENS_AHEAD * m_rows_per_screen);
    progress.stopped = m_growth_stopped;
    progress.searched_in_part = m_searched_in_part;
    progress.unconfirmed_partial = m_unconfirmed_partial;
    progress.unreadable = m_unreadable;
    return progress;
}

void FextMessageModel::stopGrowing()
{
    m_growth_stopped = true;
    Q_EMIT progressChanged();
}

void FextMessageModel::noteSearched(const FextJobResult& result)
{
    if ((result.from_newest || result.kind == FextJob::Kind::OLDER) && result.next_time > 0) m_older_time = result.next_time;
    m_searched_in_part += result.searched_in_part;
    m_unreadable += result.unreadable;
}

void FextMessageModel::dropNotShown(const VisibilityRef& visibility)
{
    // What the snapshot does not show: below its floor, every gap, and above its tip. From the highest range down.
    std::vector<HeightRange> hidden;
    if (visibility->floor > 0) hidden.push_back({0, visibility->floor - 1});
    if (visibility->gaps) {
        for (const opreturn::GapRange& gap : *visibility->gaps) hidden.push_back({gap.lo, gap.hi});
    }
    if (visibility->live_tip < MAX_HEIGHT) hidden.push_back({std::max(0, visibility->live_tip + 1), MAX_HEIGHT});
    for (auto range = hidden.rbegin(); range != hidden.rend(); ++range) {
        const auto entries = entriesAt(range->lo, range->hi);
        removeRows(entries.first, entries.second);
        forgetBlockHashes(range->lo, range->hi);
    }
    // The window's ends stay inside what the snapshot shows.
    if (After(visibility->live_tip) < m_newer_pos) m_newer_pos = After(visibility->live_tip);
    m_newer_tip = std::min(m_newer_tip, visibility->live_tip);
    if (!m_older_end && visibility->floor > 0 && m_older_pos < Before(visibility->floor)) m_older_pos = Before(visibility->floor);
}

std::vector<RowKey> FextMessageModel::gapChanges(const VisibilityRef& visibility, int32_t lo, int32_t hi)
{
    std::vector<RowKey> added;
    if (!m_initialized || !visibility) return added;
    // The gap rows that lie wholly inside the window's ends, with the heights below the floor at the oldest end.
    std::map<int32_t, GapRow> wanted;
    if (m_older_end && visibility->floor > 0 && lo == 0) wanted.emplace(0, GapRow{visibility->floor - 1, GapKind::TRIMMED});
    if (visibility->gaps) {
        const std::vector<opreturn::GapRange>& gaps = *visibility->gaps;
        auto gap = std::lower_bound(gaps.begin(), gaps.end(), lo, [](const opreturn::GapRange& g, int32_t h) { return g.lo < h; });
        for (; gap != gaps.end() && gap->lo <= hi; ++gap) {
            if (!m_older_end && Before(gap->lo) < m_older_pos) continue;
            const bool within{m_newer_end ? gap->hi <= m_newer_tip : !(m_newer_pos < After(gap->hi))};
            if (!within) break;
            wanted.emplace(gap->lo, GapRow{gap->hi, fext::KindOf(gap->reason)});
        }
    }
    // Remove the gap rows that are not wanted, change the reason of those whose heights stay, add the others.
    std::vector<int32_t> gone;
    for (auto it = m_gap_rows.lower_bound(lo); it != m_gap_rows.end() && it->first <= hi; ++it) {
        const auto keep = wanted.find(it->first);
        if (keep == wanted.end() || keep->second.hi != it->second.hi) gone.push_back(it->first);
    }
    for (auto first = gone.rbegin(); first != gone.rend(); ++first) {
        const size_t at{lowerIndex(After(*first))};
        removeEntries(at, at + 1);
    }
    for (const auto& gap_row : wanted) {
        const auto it = m_gap_rows.find(gap_row.first);
        if (it == m_gap_rows.end()) {
            m_gap_rows.emplace(gap_row);
            added.push_back(After(gap_row.first));
        } else if (it->second.kind != gap_row.second.kind) {
            it->second.kind = gap_row.second.kind;
            const int row{int(lowerIndex(After(gap_row.first)))};
            Q_EMIT dataChanged(index(row, 0), index(row, COLUMN_COUNT - 1));
        }
    }
    return added;
}

void FextMessageModel::enforceCap()
{
    if (m_window.size() <= m_cap) return;
    // The screen is in the older half: the newest entries go, and the window no longer reaches the newest end.
    const bool drop_newest{m_view_first >= 0 && size_t(m_view_first) < m_window.size() / 2};
    if (drop_newest) {
        size_t keep{m_window.size() - m_drop};
        while (keep > 0 && isGap(m_window[keep - 1])) --keep;
        if (keep == 0) {
            resetWindow();
            return;
        }
        m_newer_pos = m_window[keep - 1];
        setNewerEnd(false);
        removeEntries(keep, m_window.size());
        forgetBlockHashes(m_newer_pos.height + 1, MAX_HEIGHT);
    } else {
        size_t cut{m_drop};
        while (cut < m_window.size() && isGap(m_window[cut])) ++cut;
        if (cut == m_window.size()) {
            resetWindow();
            return;
        }
        m_older_pos = m_window[cut];
        m_older_end = false;
        removeEntries(0, cut);
    }
    Q_EMIT windowChanged();
}

void FextMessageModel::setUnconfirmed(std::vector<FextRowData> rows, bool partial)
{
    // A snapshot replaces the previous one, including a partial search that found no rows.
    m_unconfirmed_partial = partial;
    // Rows are compared by transaction and output, so that only those that came or went are inserted or removed,
    // each run of neighbours with one signal.
    const auto id = [](const FextRowData& row) { return std::make_pair(row.txid, row.vout); };
    std::map<std::pair<uint256, uint32_t>, size_t> order;
    for (size_t i = 0; i < rows.size(); ++i) order.emplace(id(rows[i]), i);
    const size_t base{m_window.size()};
    // 1. The rows that went.
    for (size_t end = m_unconfirmed.size(); end > 0;) {
        if (order.count(id(m_unconfirmed[end - 1]))) {
            --end;
            continue;
        }
        size_t begin{end - 1};
        while (begin > 0 && !order.count(id(m_unconfirmed[begin - 1]))) --begin;
        beginRemoveRows(QModelIndex(), int(base + begin), int(base + end) - 1);
        m_unconfirmed.erase(m_unconfirmed.begin() + begin, m_unconfirmed.begin() + end);
        endRemoveRows();
        end = begin;
    }
    // 2. The rows that stayed keep their order in the list (it only appends); should they not, all go and come again.
    for (size_t i = 1; i < m_unconfirmed.size(); ++i) {
        if (order[id(m_unconfirmed[i - 1])] > order[id(m_unconfirmed[i])]) {
            beginRemoveRows(QModelIndex(), int(base), int(base + m_unconfirmed.size()) - 1);
            m_unconfirmed.clear();
            endRemoveRows();
            break;
        }
    }
    // 3. The rows that came, run by run, and the new cells of those that stayed.
    size_t at{0};
    bool unread_changed{false};
    size_t i{0};
    while (i < rows.size()) {
        if (at < m_unconfirmed.size() && id(m_unconfirmed[at]) == id(rows[i])) {
            m_unconfirmed[at++] = std::move(rows[i++]);
            continue;
        }
        size_t j{i};
        while (j < rows.size() && !(at < m_unconfirmed.size() && id(m_unconfirmed[at]) == id(rows[j]))) ++j;
        // The rows that came: each new to the count unless it was seen or counted (by its transaction and output).
        if (!m_unread_start_pending) {
            for (size_t k = i; k < j; ++k) unread_changed |= m_unread.unconfirmedArrived({rows[k].txid, rows[k].vout});
        }
        beginInsertRows(QModelIndex(), int(base + at), int(base + at + (j - i)) - 1);
        m_unconfirmed.insert(m_unconfirmed.begin() + at, std::make_move_iterator(rows.begin() + i), std::make_move_iterator(rows.begin() + j));
        endInsertRows();
        at += j - i;
        i = j;
    }
    // A fee or a payer found, or a block that holds a transaction: the cells of the rows that stayed change.
    if (!m_unconfirmed.empty()) Q_EMIT dataChanged(index(int(base), 0), index(int(base + m_unconfirmed.size()) - 1, COLUMN_COUNT - 1));
    if (unread_changed) Q_EMIT unreadChanged();
}

void FextMessageModel::setUnreadCounting(bool counting, int32_t seen_tip)
{
    if (counting == m_unread.counting()) return;
    const bool had{m_unread.count() > 0 || m_unread.cut()};
    if (!counting) {
        m_unread.reset();
        m_unread_start_pending = false;
        if (had) Q_EMIT unreadChanged();
        return;
    }
    // Seen: the unconfirmed rows shown, and the blocks up to the tip the window was last brought up to or up to
    // `seen_tip`, whichever is higher. And the newest confirmed rows read (the cells cached at the newest end, at most
    // NEWEST_ROWS_READ), by their ids: a reorganisation can move one of them into a block above that tip.
    std::vector<FextUnreadCount::MessageId> seen;
    seen.reserve(m_unconfirmed.size() + fext::NEWEST_ROWS_READ);
    for (const FextRowData& row : m_unconfirmed) seen.emplace_back(row.txid, row.vout);
    size_t newest{0};
    for (auto cached = m_cache.rbegin(); cached != m_cache.rend() && newest < fext::NEWEST_ROWS_READ; ++cached) {
        if (cached->second.data.read != FextRowData::Read::LOADED) continue;
        seen.emplace_back(cached->second.data.txid, cached->second.data.vout);
        ++newest;
    }
    m_unread.start(std::max<int32_t>(m_initialized ? m_newer_tip : -1, seen_tip), seen);
    m_unread_start_pending = !m_initialized;
    m_unread_seen_tip = seen_tip;
}

void FextMessageModel::countNewRows(const FextJobResult& result)
{
    if (!m_unread.counting() || m_unread_start_pending || !result.visibility) return;
    // The cells the result has: those of its newest rows (at most NEWEST_ROWS_READ of them).
    std::map<RowKey, const FextRowData*> cells;
    for (const auto& row : result.rows) {
        if (row.second.read == FextRowData::Read::LOADED) cells.emplace(row.first, &row.second);
    }
    bool changed{false};
    // While a rule needs to know who paid, or the fee, a message comes later than its block, once the index has looked
    // that up (fext::PassesRules). So a row that comes at a height the count has accounted for may be new too; its id
    // tells whether it was counted, or seen, before.
    const int32_t accounted{fext::NeedsCoins(m_filter) ? m_unread.seenTip() : m_unread.tip()};
    for (const RowKey& key : result.keys) {
        if (key.height <= accounted) continue;
        const auto cell = cells.find(key);
        if (cell == cells.end()) {
            changed |= m_unread.confirmedArrived(nullptr);
        } else {
            const FextUnreadCount::MessageId id{cell->second->txid, cell->second->vout};
            changed |= m_unread.confirmedArrived(&id);
        }
    }
    // A height whose rows could not be read (the list shows a failed row there) may hold new messages that cannot be
    // checked: the count may be short. Read again later, they are below the tip and do not count.
    for (const int32_t height : result.failed_heights) {
        if (height > m_unread.tip()) changed |= m_unread.confirmedArrived(nullptr);
    }
    m_unread.tipRead(result.visibility->live_tip);
    if (changed) Q_EMIT unreadChanged();
}

void FextMessageModel::setNewerEnd(bool reached)
{
    if (!reached && (!m_unconfirmed.empty() || m_unconfirmed_partial)) setUnconfirmed({}, false);
    m_newer_end = reached;
}

void FextMessageModel::forgetBlockHashes(int32_t lo, int32_t hi)
{
    if (lo > hi) return;
    m_block_hashes.erase(m_block_hashes.lower_bound(lo), hi == MAX_HEIGHT ? m_block_hashes.end() : m_block_hashes.upper_bound(hi));
}

void FextMessageModel::rememberBlockHashes(const std::vector<std::pair<int32_t, uint256>>& hashes)
{
    for (const auto& block_hash : hashes) m_block_hashes[block_hash.first] = block_hash.second;
    while (m_block_hashes.size() > fext::BLOCK_HASHES) m_block_hashes.erase(m_block_hashes.begin());
}

void FextMessageModel::addRemoved(const std::vector<HeightRange>& ranges)
{
    m_removed.insert(m_removed.end(), ranges.begin(), ranges.end());
    std::sort(m_removed.begin(), m_removed.end(), [](const HeightRange& a, const HeightRange& b) { return a.lo < b.lo; });
    std::vector<HeightRange> joined;
    for (const HeightRange& range : m_removed) {
        if (range.lo > range.hi) continue;
        if (!joined.empty() && range.lo <= joined.back().hi + 1 && joined.back().hi < MAX_HEIGHT) {
            joined.back().hi = std::max(joined.back().hi, range.hi);
        } else if (!joined.empty() && joined.back().hi == MAX_HEIGHT) {
            continue;
        } else {
            joined.push_back(range);
        }
    }
    m_removed = std::move(joined);
}

// ---- the cell cache ----

const FextRowData* FextMessageModel::cached(const RowKey& key, bool* outdated) const
{
    const auto it = m_cache.find(key);
    if (it == m_cache.end()) return nullptr;
    // Used now: it goes last out of the cache.
    if (!m_passive && it->second.use != m_cache_use.begin()) m_cache_use.splice(m_cache_use.begin(), m_cache_use, it->second.use);
    if (outdated) *outdated = it->second.outdated;
    return &it->second.data;
}

bool FextMessageModel::fresh(const RowKey& key) const
{
    const auto it = m_cache.find(key);
    return it != m_cache.end() && !it->second.outdated;
}

void FextMessageModel::markOutdated(int32_t lo, int32_t hi)
{
    if (lo > hi) return;
    const auto last = m_cache.upper_bound(After(hi));
    for (auto it = m_cache.lower_bound(Before(lo)); it != last; ++it) it->second.outdated = true;
}

void FextMessageModel::cacheRows(const std::vector<std::pair<RowKey, FextRowData>>& rows, uint64_t update_count)
{
    // Updates handled since the job was asked, of which the model may no longer know the heights.
    const bool updates_forgotten{update_count + m_updates.size() < m_update_count};
    for (const auto& row : rows) {
        m_asked_keys.erase(row.first);
        const bool before_an_update{updates_forgotten || std::any_of(m_updates.begin(), m_updates.end(), [&](const auto& update) {
            return update.first > update_count && row.first.height >= update.second.lo && row.first.height <= update.second.hi;
        })};
        if (before_an_update) {
            want(row.first);
            continue;
        }
        const auto it = m_cache.find(row.first);
        if (it != m_cache.end()) {
            it->second.data = row.second;
            it->second.outdated = false;
            m_cache_use.splice(m_cache_use.begin(), m_cache_use, it->second.use);
        } else {
            m_cache_use.push_front(row.first);
            m_cache.emplace(row.first, CachedRow{row.second, m_cache_use.begin(), false});
        }
    }
    // The rows used least recently go. A paint touched every row of the screen, so they are not among them. Their
    // cells change (they show the placeholder until they are read again), which the view is told.
    std::vector<RowKey> gone;
    while (m_cache.size() > CACHE_ROWS) {
        gone.push_back(m_cache_use.back());
        m_cache.erase(m_cache_use.back());
        m_cache_use.pop_back();
    }
    emitChangedRuns(gone);
}

void FextMessageModel::uncache(const RowKey& key)
{
    const auto it = m_cache.find(key);
    if (it == m_cache.end()) return;
    m_cache_use.erase(it->second.use);
    m_cache.erase(it);
}

void FextMessageModel::dropCached(int32_t lo, int32_t hi)
{
    if (lo > hi) return;
    dropCachedKeys(Before(lo), After(hi));
}

void FextMessageModel::dropCachedKeys(const RowKey& first, const RowKey& last)
{
    const auto from = m_cache.lower_bound(first);
    const auto to = m_cache.upper_bound(last);
    for (auto it = from; it != to; ++it) m_cache_use.erase(it->second.use);
    m_cache.erase(from, to);
}

void FextMessageModel::emitChangedRuns(const std::vector<RowKey>& keys)
{
    std::vector<size_t> rows;
    for (const RowKey& key : keys) {
        const size_t at{lowerIndex(key)};
        if (at < m_window.size() && m_window[at] == key) rows.push_back(at);
    }
    std::sort(rows.begin(), rows.end());
    for (size_t first = 0; first < rows.size();) {
        size_t last{first};
        while (last + 1 < rows.size() && rows[last + 1] == rows[last] + 1) ++last;
        Q_EMIT dataChanged(index(int(rows[first]), 0), index(int(rows[last]), COLUMN_COUNT - 1));
        first = last + 1;
    }
}

void FextMessageModel::emitChanged(const std::vector<RowKey>& keys)
{
    size_t lo{m_window.size()};
    size_t hi{0};
    for (const RowKey& key : keys) {
        const size_t at{lowerIndex(key)};
        if (at == m_window.size() || m_window[at] != key) continue;
        lo = std::min(lo, at);
        hi = std::max(hi, at);
    }
    if (lo <= hi && lo < m_window.size()) Q_EMIT dataChanged(index(int(lo), 0), index(int(hi), COLUMN_COUNT - 1));
}

// ---- asking the loader ----

FextJob FextMessageModel::makeJob(FextJob::Kind kind)
{
    FextJob job;
    job.kind = kind;
    job.ticket = m_next_ticket++;
    job.epoch = m_epoch;
    job.update_count = m_update_count;
    job.filter = m_filter;
    return job;
}

void FextMessageModel::submit(FextJob job)
{
    if (!m_loader) return;
    ++m_in_flight;
    m_loader->submit(std::move(job));
}

void FextMessageModel::requestRefresh()
{
    if (!m_loader) return;
    if (m_window_job_out) {
        m_refresh_wanted = true;
        return;
    }
    m_refresh_wanted = false;
    FextJob job{makeJob(FextJob::Kind::REFRESH)};
    job.from_newest = !m_initialized;
    if (m_initialized) {
        job.read_newest = m_newer_end;
        job.newer_pos = m_newer_pos;
        job.older_pos = m_older_end ? opreturn::ROW_KEY_BEFORE_ALL : PositionBefore(m_older_pos);
        job.handled_removals = m_handled_removals;
        // Removed heights within the window only: those outside it are not shown, and those above its newest read
        // position are read with its newest end.
        const int32_t lo{m_older_end ? 0 : m_older_pos.height};
        const int32_t hi{m_newer_pos.height};
        for (HeightRange range : m_removed) {
            range.lo = std::max(range.lo, lo);
            range.hi = std::min(range.hi, hi);
            if (range.lo <= range.hi) job.removed.push_back(range);
        }
        m_removed.clear();
        m_removed_out = job.removed;
        for (const auto& gap_row : m_gap_rows) job.gap_rows.push_back({gap_row.first, gap_row.second.hi});
        for (auto it = m_block_hashes.rbegin(); it != m_block_hashes.rend(); ++it) job.block_hashes.emplace_back(it->first, it->second);
    } else {
        m_removed.clear();
    }
    m_window_job_out = true;
    const bool from_newest{job.from_newest};
    submit(std::move(job));
    if (from_newest) Q_EMIT progressChanged();
}

void FextMessageModel::requestOlder()
{
    if (!m_loader || !m_initialized || m_older_end || m_growth_waits) return;
    // One window job at a time; the next growth is asked when this one returns, if the screen still needs it.
    if (m_window_job_out) return;
    FextJob job{makeJob(FextJob::Kind::OLDER)};
    job.older_pos = m_older_pos;
    m_window_job_out = true;
    submit(std::move(job));
    Q_EMIT progressChanged();
}

void FextMessageModel::requestNewer()
{
    if (!m_loader || !m_initialized || m_newer_end || m_growth_waits || m_window_job_out) return;
    FextJob job{makeJob(FextJob::Kind::NEWER)};
    job.newer_pos = m_newer_pos;
    m_window_job_out = true;
    submit(std::move(job));
    Q_EMIT progressChanged();
}

void FextMessageModel::want(const RowKey& key) const
{
    if (m_passive || !m_loader || m_asked_keys.count(key)) return;
    m_wanted.insert(key);
    if (!m_want_timer.isActive()) m_want_timer.start();
}

void FextMessageModel::requestWanted()
{
    std::set<RowKey> wanted;
    wanted.swap(m_wanted);
    if (!m_loader) return;
    for (const RowKey& key : wanted) {
        const size_t at{lowerIndex(key)};
        if (at == m_window.size() || m_window[at] != key || m_asked_keys.count(key) || fresh(key)) continue;
        // The page of rows around it, so that scrolling a little needs no new read.
        const size_t first{at - at % fext::ROWS_PER_JOB};
        const size_t last{std::min(m_window.size(), first + fext::ROWS_PER_JOB)};
        FextJob job{makeJob(FextJob::Kind::ROWS)};
        for (size_t i = first; i < last; ++i) {
            const RowKey& entry{m_window[i]};
            if (!isMessage(entry) || m_asked_keys.count(entry) || fresh(entry)) continue;
            job.keys.push_back(entry);
            m_asked_keys.insert(entry);
        }
        if (!job.keys.empty()) submit(std::move(job));
    }
}

void FextMessageModel::scheduleRetry()
{
    if (!m_loader || m_retry_timer.isActive() || m_retries >= RETRIES) return;
    ++m_retries;
    m_retry_timer.start();
}

void FextMessageModel::retry()
{
    if (!m_loader) return;
    // The heights of the failed rows are read again by the next REFRESH, which also reads anew a window that could
    // not be read and brings back the heights a refresh that did not count was to read.
    std::vector<HeightRange> failed;
    for (const int32_t height : m_failed_heights) failed.push_back({height, height});
    addRemoved(failed);
    for (const RowKey& key : m_retry_keys) {
        m_asked_keys.erase(key);
        want(key);
    }
    m_retry_keys.clear();
    m_growth_waits = false;
    requestRefresh();
    growIfNeeded();
    requestCheck();
}
