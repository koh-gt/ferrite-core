// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <fext/query.h>

#include <amount.h>
#include <fext/text.h>
#include <opreturn/format.h>
#include <opreturn/script.h>

#include <algorithm>
#include <limits>

namespace fext {
namespace {

using Clock = std::chrono::steady_clock;

//! The rows a slice asks the record for at a time.
constexpr size_t READ_ROWS{256};

bool Cancelled(const std::atomic<bool>* cancel)
{
    return cancel && cancel->load(std::memory_order_relaxed);
}

/**
 * Whether a row's text holds the needle. The row holds the head of its script; the rest that the search looks at
 * is read with the slice's snapshot. A script that cannot be read is counted and does not match; a row whose text
 * was searched only in part is counted once the search has decided.
 */
MatchResult MatchText(interfaces::OpReturnRecord& record, const opreturn::RowView& row, const RowFilter& filter,
                      std::vector<unsigned char>& script, ScanResult& out, const std::atomic<bool>* cancel)
{
    // ASCII only reads as much of a message as the text search does.
    Span<const unsigned char> bytes{row.script_prefix};
    bool in_part{false};
    if (row.script_size > row.script_prefix.size()) {
        const size_t limit = filter.whole_messages ? size_t{row.script_size} :
                                                     std::min<size_t>(row.script_size, TEXT_SEARCH_SCRIPT_BYTES);
        in_part = limit < row.script_size;
        if (limit > row.script_prefix.size()) {
            if (record.readScript(row.key, 0, limit, script, out.visibility) != opreturn::ReadResult::FOUND) {
                ++out.unreadable;
                return MatchResult::NO_MATCH;
            }
            bytes = script;
        }
    }
    const MatchResult result = MatchesText(bytes, row.flags, filter, cancel);
    if (in_part && result != MatchResult::CANCELLED) ++out.searched_in_part;
    return result;
}

} // namespace

TextNeedle::TextNeedle(Span<const unsigned char> typed)
{
    std::vector<uint32_t> decoded;
    DecodeUtf8(typed, decoded);
    m_folded = FoldForSearch(decoded, /*case_insensitive=*/true);
    m_border.assign(m_folded.size(), 0);
    size_t k = 0;
    for (size_t i = 1; i < m_folded.size(); ++i) {
        while (k > 0 && m_folded[i] != m_folded[k]) k = m_border[k - 1];
        if (m_folded[i] == m_folded[k]) ++k;
        m_border[i] = k;
    }
}

TextNeedle::TextNeedle(const std::string& typed) : TextNeedle(MakeUCharSpan(typed)) {}

MatchResult FindFolded(const std::vector<uint32_t>& text, const TextNeedle& needle, const std::atomic<bool>* cancel,
                       uint64_t* steps)
{
    const std::vector<uint32_t>& pattern = needle.Folded();
    const std::vector<size_t>& border = needle.Borders();
    if (pattern.empty()) return MatchResult::MATCH;
    uint64_t taken = 0;
    MatchResult result = MatchResult::NO_MATCH;
    // The number of the needle's first code points that the text ending at i matches.
    size_t matched = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        if (i % CANCEL_INTERVAL == 0 && Cancelled(cancel)) {
            result = MatchResult::CANCELLED;
            break;
        }
        ++taken;
        while (matched > 0 && text[i] != pattern[matched]) {
            matched = border[matched - 1];
            ++taken;
        }
        if (text[i] == pattern[matched]) ++matched;
        if (matched == pattern.size()) {
            result = MatchResult::MATCH;
            break;
        }
    }
    if (steps) *steps += taken;
    return result;
}

std::vector<uint32_t> SearchText(Span<const unsigned char> script, uint16_t flags)
{
    const opreturn::ParsedScript parsed = opreturn::ParseOpReturnPrefix(script, flags, opreturn::PARSE_DATA);
    std::vector<uint32_t> decoded;
    DecodeUtf8(parsed.data, decoded);
    return FoldForSearch(decoded, /*case_insensitive=*/true);
}

bool IsBinary(const opreturn::RowView& row)
{
    return !(row.flags & opreturn::ROW_UTF8) || (row.flags & opreturn::ROW_EMPTY);
}

bool PaidBelow(const opreturn::TxBrief& tx, int64_t min_fee_rate)
{
    constexpr uint64_t LARGEST{std::numeric_limits<uint64_t>::max()};
    static_assert(uint64_t(MAX_MONEY) <= LARGEST / 1000, "fee * 1000 must fit in 64 bits");
    static_assert(uint64_t(MAX_MIN_FEE_RATE) <= LARGEST / std::numeric_limits<uint32_t>::max(), "rate * vsize too");
    if (min_fee_rate <= 0 || tx.fee < 0 || tx.vsize == 0) return false;
    // fee / vsize < rate / 1000 without rounding. A record holds no fee above MAX_MONEY, so both products fit.
    const uint64_t rate = uint64_t(std::min(min_fee_rate, MAX_MIN_FEE_RATE));
    const uint64_t fee = uint64_t(std::min(tx.fee, MAX_MONEY));
    return fee * 1000 < rate * tx.vsize;
}

bool PaidBy(const opreturn::TxBrief& tx, const CScript& script)
{
    return tx.paid_by_kind == opreturn::PaidByKind::SCRIPT && tx.paid_by == script;
}

bool AwaitsCoins(const opreturn::TxBrief& tx)
{
    return tx.paid_by_kind == opreturn::PaidByKind::PENDING || (tx.tx_flags & opreturn::TX_SPENT_PENDING);
}

bool NeedsCoins(const RowFilter& filter)
{
    return filter.min_fee_rate > 0 || filter.paid_by || (filter.moderation && !filter.moderation->muted.empty());
}

bool PassesRules(const opreturn::RowView& row, const RowFilter& filter)
{
    if (filter.hide_binary && IsBinary(row)) return false;
    const opreturn::TxBrief* tx{&row.tx};
    if (AwaitsCoins(*tx) && NeedsCoins(filter)) {
        tx = filter.looked_up ? filter.looked_up(row.tx.txid) : nullptr;
        if (!tx) return false;
    }
    if (PaidBelow(*tx, filter.min_fee_rate)) return false;
    if (filter.paid_by && !PaidBy(*tx, *filter.paid_by)) return false;
    if (const ModerationSet* const moderation{filter.moderation.get()}) {
        if (tx->paid_by_kind == opreturn::PaidByKind::SCRIPT && moderation->muted.count(tx->paid_by)) return false;
        if (moderation->hidden.count(COutPoint(row.tx.txid, row.vout))) return false;
    }
    return true;
}

bool ReadsText(const RowFilter& filter)
{
    const bool texts{filter.moderation && (!filter.moderation->texts.empty() || filter.hide_repeated)};
    return (filter.text && !filter.text->Empty()) || filter.ascii_only || texts;
}

bool PassesHeadRules(const opreturn::RowView& row, const RowFilter& filter, MetTexts* met, Optional<TextToMeet>* later)
{
    const ModerationSet* const moderation{filter.moderation.get()};
    if (!moderation || (moderation->texts.empty() && !filter.hide_repeated)) return true;
    const opreturn::ParsedScript parsed{opreturn::ParseOpReturnPrefix(row.script_prefix, row.flags, opreturn::PARSE_DATA)};
    // A text without a skeleton (nothing visible) hides nothing and is hidden by nothing.
    const Optional<uint64_t> hash{TextHash(moderation->key, parsed.data)};
    if (!hash) return true;
    if (moderation->texts.count(*hash)) return false;
    if (!filter.hide_repeated || !met) return true;
    const uint64_t message{MessageId(moderation->key, row.tx.txid, row.vout)};
    if (!later) return met->Meet(*hash, message) != MetTexts::Met::REPEAT;
    // The caller has rules still to decide: the text is only looked up here, and the caller enters it.
    if (met->IsRepeat(*hash, message)) return false;
    *later = TextToMeet{*hash, message};
    return true;
}

MatchResult MatchesText(Span<const unsigned char> script, uint16_t flags, const RowFilter& filter, const std::atomic<bool>* cancel)
{
    const bool search{filter.text && !filter.text->Empty()};
    if (!search && !filter.ascii_only) return MatchResult::MATCH;
    const opreturn::ParsedScript parsed{opreturn::ParseOpReturnPrefix(script, flags, opreturn::PARSE_DATA)};
    if (filter.ascii_only && !IsPlainAscii(parsed.data)) return MatchResult::NO_MATCH;
    if (!search) return MatchResult::MATCH;
    std::vector<uint32_t> decoded;
    DecodeUtf8(parsed.data, decoded);
    return FindFolded(FoldForSearch(decoded, /*case_insensitive=*/true), *filter.text, cancel);
}

MatchResult DecideRow(interfaces::OpReturnRecord& record, const opreturn::RowView& row, const RowFilter& filter,
                      const std::atomic<bool>* cancel, MetTexts* met, std::vector<unsigned char>& script, ScanResult& out)
{
    if (!PassesRules(row, filter)) return MatchResult::NO_MATCH;
    // The row's text is entered into `met` last, once every rule has passed: only a row that is shown may be its
    // text's first. Were it entered before the rules that read its text, a row that one of them hides ("ASCII only",
    // a search) would stay the text's first, every other copy would be a repeat, and no copy would be shown.
    Optional<TextToMeet> first;
    if (!PassesHeadRules(row, filter, met, &first)) return MatchResult::NO_MATCH;
    MatchResult result{MatchResult::MATCH};
    if ((filter.text && !filter.text->Empty()) || filter.ascii_only) result = MatchText(record, row, filter, script, out, cancel);
    if (result == MatchResult::MATCH && first) met->Meet(first->text_hash, first->message_id);
    return result;
}

FilterChange CompareFilters(const RowFilter& before, const RowFilter& after, std::vector<COutPoint>* hidden, std::vector<COutPoint>* shown)
{
    // Another search, or another reach of it, may pass any row.
    if (before.text != after.text || before.paid_by != after.paid_by || before.whole_messages != after.whole_messages) return FilterChange::OTHER;
    bool hides{false};
    // A switch turned on hides more; turned off, it may show what it hid. Repeated texts are hidden only with lists
    // (their key).
    const bool repeated_before{before.hide_repeated && before.moderation};
    const bool repeated_after{after.hide_repeated && after.moderation};
    for (const auto& rule : {std::make_pair(before.hide_binary, after.hide_binary), std::make_pair(before.ascii_only, after.ascii_only),
                             std::make_pair(repeated_before, repeated_after)}) {
        if (rule.first && !rule.second) return FilterChange::OTHER;
        if (!rule.first && rule.second) hides = true;
    }
    const auto rate = [](int64_t rate) { return std::max<int64_t>(0, std::min(rate, MAX_MIN_FEE_RATE)); };
    if (rate(after.min_fee_rate) < rate(before.min_fee_rate)) return FilterChange::OTHER;
    if (rate(after.min_fee_rate) > rate(before.min_fee_rate)) hides = true;
    // The lists: an entry that went may show rows, one that came hides rows. Hidden messages alone, told by their ids,
    // may go or come (not both): the list can take them out or put them back where they are.
    bool hides_messages{false};
    std::vector<COutPoint> shown_messages;
    if (before.moderation != after.moderation) {
        static const ModerationSet NONE;
        const ModerationSet& was{before.moderation ? *before.moderation : NONE};
        const ModerationSet& now{after.moderation ? *after.moderation : NONE};
        // Another key gives the hidden texts other hashes; a table of texts met that starts again (the switch turned on
        // again, another key) may show other copies.
        if (!was.texts.empty() && was.key != now.key) return FilterChange::OTHER;
        if (repeated_before && repeated_after && was.repeated_epoch != now.repeated_epoch) return FilterChange::OTHER;
        // A list of the same version is the same: its entries are not looked at.
        const auto differ = [](uint64_t a, uint64_t b) { return a == 0 || a != b; };
        if (differ(was.hidden_version, now.hidden_version)) {
            for (const COutPoint& outpoint : was.hidden) {
                if (!now.hidden.count(outpoint)) shown_messages.push_back(outpoint);
            }
            // Every entry of `was` that stayed is in `now`: `now` has more entries exactly when one came.
            hides_messages = now.hidden.size() + shown_messages.size() > was.hidden.size();
        }
        if (differ(was.muted_version, now.muted_version)) {
            for (const CScript& script : was.muted) {
                if (!now.muted.count(script)) return FilterChange::OTHER;
            }
            if (now.muted.size() > was.muted.size()) hides = true;
        }
        if (differ(was.texts_version, now.texts_version)) {
            for (const uint64_t hash : was.texts) {
                if (!now.texts.count(hash)) return FilterChange::OTHER;
            }
            if (now.texts.size() > was.texts.size()) hides = true;
        }
        if (hides_messages && !hides && shown_messages.empty() && hidden) {
            for (const COutPoint& outpoint : now.hidden) {
                if (!was.hidden.count(outpoint)) hidden->push_back(outpoint);
            }
        }
    }
    if (!shown_messages.empty()) {
        // A message shown again with any other change (another hidden, a rule): which rows pass is not told by ids.
        if (hides || hides_messages) return FilterChange::OTHER;
        if (shown) *shown = std::move(shown_messages);
        return FilterChange::SHOWS_MESSAGES;
    }
    if (hides) return FilterChange::HIDES;
    return hides_messages ? FilterChange::HIDES_MESSAGES : FilterChange::SAME;
}

ScanResult Scan(interfaces::OpReturnRecord& record, const ScanRequest& request, const RowFilter& filter,
                const std::atomic<bool>* cancel, MetTexts* met)
{
    ScanResult out;
    out.next = request.from;
    out.visibility = request.visibility ? request.visibility : record.getVisibility();
    // A snapshot without coverage shows nothing.
    if (!out.visibility || !out.visibility->coverage) {
        out.end = true;
        return out;
    }
    const Clock::time_point deadline = Clock::now() + request.slice;
    const size_t max_found = std::max<size_t>(request.max_found, 1);
    std::vector<unsigned char> script;
    bool stop = false;
    while (!stop) {
        if (Cancelled(cancel)) {
            out.cancelled = true;
            break;
        }
        opreturn::RowRequest rows;
        rows.from = out.next;
        rows.older = request.older;
        rows.heights = request.heights;
        rows.max_rows = READ_ROWS;
        // Only the rules that read a message's text look at the scripts.
        rows.max_script = ReadsText(filter) ? opreturn::SCRIPT_HEAD_SIZE : 0;
        rows.visibility = out.visibility;
        const opreturn::RowBatch batch = record.readRows(rows);
        for (const opreturn::RowView& row : batch.rows) {
            const MatchResult result = DecideRow(record, row, filter, cancel, met, script, out);
            if (result == MatchResult::CANCELLED) {
                out.cancelled = true;
                stop = true;
                break;
            }
            if (result == MatchResult::MATCH) out.found.push_back(row.key);
            out.next = row.key;
            out.next_time = row.tx.block_time;
            ++out.rows;
            // The flag first: a slice that was cancelled says so, also when its time was up as well.
            if (Cancelled(cancel)) {
                out.cancelled = true;
                stop = true;
                break;
            }
            if (out.found.size() >= max_found || Clock::now() >= deadline) {
                stop = true;
                break;
            }
        }
        if (stop) break;
        if (batch.failed) {
            out.failed = true;
            break;
        }
        // The record returns at least one row unless it has ended or failed (a batch holds at least one row, and
        // max_rows is not 0). Were it ever to return none, reading on would read the same rows again: stop.
        if (batch.end || batch.rows.empty()) {
            out.end = true;
            break;
        }
    }
    // What the slice read holds only if no row was removed since its snapshot was taken (the counter is compared
    // with the snapshot's own, not with the record's current snapshot, which a removal replaces); a failed read may
    // also come from such a removal, and is then simply read again. A cancelled slice is checked too.
    if (record.getRemovals() != out.visibility->removals) {
        out.found.clear();
        out.next = request.from;
        out.next_time = 0;
        out.end = false;
        out.failed = false;
        out.stale = true;
        out.rows = 0;
        out.searched_in_part = 0;
        out.unreadable = 0;
    }
    return out;
}

} // namespace fext
