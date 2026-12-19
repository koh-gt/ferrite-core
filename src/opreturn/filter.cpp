// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <opreturn/filter.h>

#include <interfaces/opreturn.h>
#include <key_io.h>
#include <opreturn/script.h>
#include <script/standard.h>
#include <util/strencodings.h>

#include <algorithm>
#include <cassert>
#include <utility>

namespace opreturn {

BytesFinder::BytesFinder(std::vector<unsigned char> needle) : m_needle(std::move(needle)), m_fallback(m_needle.size(), 0)
{
    assert(!m_needle.empty() && m_needle.size() <= MAX_NEEDLE_SIZE);
    // The classic preparation, linear in the needle: `matched` is the longest proper prefix that ends at byte i - 1.
    size_t matched = 0;
    for (size_t i = 1; i < m_needle.size(); ++i) {
        while (matched > 0 && m_needle[i] != m_needle[matched]) matched = m_fallback[matched - 1];
        if (m_needle[i] == m_needle[matched]) ++matched;
        m_fallback[i] = matched;
    }
}

bool BytesFinder::FoundIn(Span<const unsigned char> data, size_t* comparisons) const
{
    // Each comparison either moves on in the data (the bytes are equal, or none of the needle matched) or falls back
    // in the needle; it falls back at most as often as it moved on with equal bytes. Hence at most 2 * data.size().
    size_t matched = 0;
    size_t made = 0;
    size_t i = 0;
    bool found = false;
    while (i < data.size()) {
        ++made;
        if (data[i] == m_needle[matched]) {
            ++i;
            if (++matched == m_needle.size()) {
                found = true;
                break;
            }
        } else if (matched > 0) {
            matched = m_fallback[matched - 1];
        } else {
            ++i;
        }
    }
    if (comparisons) *comparisons += made;
    return found;
}

namespace {

//! Whether the row's own facts pass the filter: flags, data size and payer. A payer that is not a known script
//! (pending, unavailable, a coinbase, the HogEx) matches no `paid_by`.
bool FactsMatch(const OutputFilter& filter, const RowView& row)
{
    if ((row.flags & filter.flags) != filter.flags || (row.flags & filter.not_flags) != 0) return false;
    if (row.data_size < filter.min_data_size || row.data_size > filter.max_data_size) return false;
    if (filter.paid_by && (row.tx.paid_by_kind != PaidByKind::SCRIPT || row.tx.paid_by != *filter.paid_by)) return false;
    return true;
}

/**
 * The data keys on `data`, the beginning of an output's data whose whole size is `data_size`. A key that the bytes at
 * hand contradict gives NO; one they do not satisfy, while the data goes on beyond them, gives UNKNOWN.
 */
Match DataMatch(const OutputFilter& filter, Span<const unsigned char> data, uint32_t data_size)
{
    const bool whole = data.size() >= data_size;
    bool unknown = false;
    if (!filter.prefix.empty()) {
        const size_t known = std::min(data.size(), filter.prefix.size());
        if (!std::equal(data.begin(), data.begin() + known, filter.prefix.begin())) return Match::NO;
        if (known < filter.prefix.size()) {
            if (whole) return Match::NO;
            unknown = true;
        }
    }
    for (const BytesFinder& finder : filter.contains) {
        if (finder.FoundIn(data)) continue;
        if (whole) return Match::NO;
        unknown = true;
    }
    return unknown ? Match::UNKNOWN : Match::YES;
}

} // namespace

Match Examine(const OutputFilter& filter, const RowView& row,
              const std::function<bool(std::vector<unsigned char>&)>& read_piece)
{
    if (!FactsMatch(filter, row)) return Match::NO;
    if (!filter.SearchesData()) return Match::YES;
    // The head decides when it is the whole script, or, for `prefix` alone, when its data is long enough. A push-only
    // script can begin with thousands of OP_0, which add no data: then its data begins after the head.
    const bool head_whole = row.script_prefix.size() >= row.script_size;
    if (head_whole || filter.contains.empty()) {
        const ParsedScript head = ParseOpReturnPrefix(row.script_prefix, row.flags);
        if (head_whole || head.data.size() >= filter.prefix.size()) return DataMatch(filter, head.data, row.data_size);
    }
    std::vector<unsigned char> piece;
    if (!read_piece(piece)) return Match::FAILED;
    return DataMatch(filter, ParseOpReturnPrefix(piece, row.flags).data, row.data_size);
}

PayerText ParsePayer(const std::string& text, CScript& script)
{
    const CTxDestination destination = DecodeDestination(text);
    if (boost::get<StealthAddress>(&destination)) return PayerText::MWEB;
    if (IsValidDestination(destination)) {
        script = GetScriptForDestination(destination);
        return PayerText::SCRIPT;
    }
    if (text.empty() || text.size() > 2 * size_t{MAX_SCRIPT_SIZE} || !IsHex(text)) return PayerText::INVALID;
    const std::vector<unsigned char> bytes = ParseHex(text);
    script = CScript(bytes.begin(), bytes.end());
    return PayerText::SCRIPT;
}

} // namespace opreturn
