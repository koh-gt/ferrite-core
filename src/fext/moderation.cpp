// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <fext/moderation.h>

#include <crypto/siphash.h>
#include <fext/text.h>
#include <util/strencodings.h>

#include <algorithm>
#include <atomic>
#include <limits>
#include <set>
#include <unordered_set>

namespace fext {
namespace {

//! The first lines of the files, without their version; the version every file of this program writes.
constexpr const char* HIDDEN_MESSAGES_HEADER{"fext-hidden-messages"};
constexpr const char* MUTED_PAYERS_HEADER{"fext-muted-payers"};
constexpr const char* HIDDEN_TEXTS_HEADER{"fext-hidden-texts"};
constexpr const char* TEXT_KEY_HEADER{"fext-text-key"};
constexpr int FORMAT_VERSION{1};
//! What KeyCheck hashes, so that the check says nothing of the key itself.
constexpr const char* KEY_CHECK_TEXT{"fext-hidden-texts key check"};

//! The longest a field of each kind is written: a decimal int64_t with its sign, a uint32_t, 64-bit and 256-bit ids.
constexpr size_t INT64_CHARS{20};
constexpr size_t UINT32_CHARS{10};
constexpr size_t HASH64_CHARS{16};
constexpr size_t TXID_CHARS{64};
//! The longest first line, with its version and the key check.
constexpr size_t HEADER_CHARS{64};

//! A file's lines, split at LF, a CR before an LF dropped. The last line must end with LF; an empty file has none.
bool SplitLines(Span<const unsigned char> bytes, std::vector<std::string>& lines)
{
    lines.clear();
    std::string line;
    for (const unsigned char c : bytes) {
        if (c == '\n') {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(std::move(line));
            line.clear();
            continue;
        }
        // The files are ASCII: anything else is damage.
        if (c < 0x20 && c != '\r') return false;
        if (c > 0x7e) return false;
        line.push_back(char(c));
    }
    return line.empty();
}

//! The fields of a line, apart by exactly one space; no field is empty.
std::vector<std::string> Fields(const std::string& line)
{
    std::vector<std::string> fields;
    size_t start{0};
    while (true) {
        const size_t space{line.find(' ', start)};
        fields.push_back(line.substr(start, space == std::string::npos ? std::string::npos : space - start));
        if (space == std::string::npos) break;
        start = space + 1;
    }
    return fields;
}

bool IsLowerHex(const std::string& text)
{
    return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

//! A decimal number of the range, written as this program writes it: digits with an optional minus sign, no leading
//! zero (but 0 itself).
bool ParseNumber(const std::string& text, int64_t lo, int64_t hi, int64_t& out)
{
    const bool negative{!text.empty() && text[0] == '-'};
    const std::string digits{negative ? text.substr(1) : text};
    if (digits.empty() || digits.size() > INT64_CHARS - 1 || !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) return false;
    if (digits.size() > 1 && digits[0] == '0') return false;
    if (negative && digits == "0") return false;
    int64_t value{0};
    if (!ParseInt64(text, &value)) return false;
    if (value < lo || value > hi) return false;
    out = value;
    return true;
}

bool ParseHash64(const std::string& text, uint64_t& out)
{
    if (text.size() != HASH64_CHARS || !IsLowerHex(text)) return false;
    uint64_t value{0};
    for (const char c : text) value = (value << 4) | uint64_t(HexDigit(c));
    out = value;
    return true;
}

std::string Hash64(uint64_t value)
{
    static const char* const DIGITS{"0123456789abcdef"};
    std::string text(HASH64_CHARS, '0');
    for (size_t i = 0; i < HASH64_CHARS; ++i) text[HASH64_CHARS - 1 - i] = DIGITS[(value >> (4 * i)) & 0xf];
    return text;
}

//! The first line "<header> <version>[ <extra>]": the version must be this program's, `extra` is what follows.
bool ParseHeader(const std::string& line, const char* header, std::vector<std::string>& extra)
{
    std::vector<std::string> fields{Fields(line)};
    if (fields.size() < 2 || fields[0] != header || fields[1] != std::to_string(FORMAT_VERSION)) return false;
    extra.assign(fields.begin() + 2, fields.end());
    return true;
}

std::string Header(const char* header)
{
    return std::string{header} + " " + std::to_string(FORMAT_VERSION);
}

//! The name the first line of a list's file begins with.
const char* HeaderName(ListKind kind)
{
    switch (kind) {
    case ListKind::HIDDEN_MESSAGES:
        return HIDDEN_MESSAGES_HEADER;
    case ListKind::MUTED_PAYERS:
        return MUTED_PAYERS_HEADER;
    case ListKind::HIDDEN_TEXTS:
        return HIDDEN_TEXTS_HEADER;
    case ListKind::TEXT_KEY:
        break;
    }
    return TEXT_KEY_HEADER;
}

//! A txid written as the node writes it (GetHex), and read back only in that form.
bool ParseTxid(const std::string& text, uint256& out)
{
    if (text.size() != TXID_CHARS || !IsLowerHex(text)) return false;
    out = uint256S(text);
    return true;
}

} // namespace

Optional<uint64_t> TextHash(const TextKey& key, Span<const unsigned char> data)
{
    const std::string skeleton{Skeleton(data)};
    if (skeleton.empty()) return nullopt;
    return CSipHasher(key.k0, key.k1).Write(reinterpret_cast<const unsigned char*>(skeleton.data()), skeleton.size()).Finalize();
}

uint64_t MessageId(const TextKey& key, const uint256& txid, uint32_t vout)
{
    return SipHashUint256Extra(key.k0, key.k1, txid, vout);
}

bool IsPlainAscii(Span<const unsigned char> data)
{
    return std::all_of(data.begin(), data.end(), [](unsigned char c) { return (c >= 0x20 && c <= 0x7e) || c == '\t' || c == '\n' || c == '\r'; });
}

namespace {
//! MetTexts::SetSlotsForTest's value; 0 in the program.
std::atomic<size_t> g_met_slots_for_test{0};
} // namespace

void MetTexts::SetSlotsForTest(size_t slots)
{
    g_met_slots_for_test = slots;
}

MetTexts::Met MetTexts::Meet(uint64_t text_hash, uint64_t message_id)
{
    if (m_slots.empty()) {
        const size_t for_test{g_met_slots_for_test.load()};
        m_size = for_test >= 4 ? for_test : SLOTS;
        m_slots.assign(m_size, {0, 0});
    }
    const uint64_t hash{text_hash == 0 ? 1 : text_hash};
    // Linear probing from the slot the hash's low bits name; the table is never more than 3/4 full, so an empty slot
    // ends every probe sequence.
    for (size_t slot = size_t(hash) & (m_size - 1);; slot = (slot + 1) & (m_size - 1)) {
        std::pair<uint64_t, uint64_t>& entry{m_slots[slot]};
        if (entry.first == hash) {
            if (entry.second == message_id) return Met::FIRST;
            // The first copy was hidden by hand: this one is shown in its place.
            if (!m_hidden.count(entry.second)) return Met::REPEAT;
            entry.second = message_id;
            return Met::FIRST;
        }
        if (entry.first == 0) {
            if (Full()) {
                m_untracked = true;
                return Met::UNTRACKED;
            }
            entry = {hash, message_id};
            ++m_count;
            return Met::FIRST;
        }
    }
}

bool MetTexts::IsRepeat(uint64_t text_hash, uint64_t message_id) const
{
    // A table that has not made its memory yet has met no text.
    if (m_slots.empty()) return false;
    const uint64_t hash{text_hash == 0 ? 1 : text_hash};
    // Meet's probe sequence: it ends at the text's slot or at an empty one.
    for (size_t slot = size_t(hash) & (m_size - 1);; slot = (slot + 1) & (m_size - 1)) {
        const std::pair<uint64_t, uint64_t>& entry{m_slots[slot]};
        // Another message is the text's first, unless that one was hidden by hand: Meet would hand its text over.
        if (entry.first == hash) return entry.second != message_id && !m_hidden.count(entry.second);
        if (entry.first == 0) return false;
    }
}

void MetTexts::SetHidden(const std::unordered_set<COutPoint, SaltedOutpointHasher>& hidden, const TextKey& key)
{
    m_hidden.clear();
    for (const COutPoint& outpoint : hidden) m_hidden.insert(MessageId(key, outpoint.hash, outpoint.n));
}

void MetTexts::Clear()
{
    std::vector<std::pair<uint64_t, uint64_t>>().swap(m_slots);
    m_count = 0;
    m_untracked = false;
}

bool MadeByNewerVersion(ListKind kind, Span<const unsigned char> bytes)
{
    // The first line, as far as it is printable ASCII: of any length, since a newer version's may be longer.
    std::string line;
    for (const unsigned char c : bytes) {
        if (c < 0x20 || c > 0x7e) break;
        line.push_back(char(c));
    }
    const std::vector<std::string> fields{Fields(line)};
    if (fields.size() < 2 || fields[0] != HeaderName(kind)) return false;
    // A version is a number written in digits without a leading zero. Two such numbers compare by their count of
    // digits, then digit by digit, so a version of any length is compared and none overflows.
    const std::string& version{fields[1]};
    if (version.empty() || version[0] == '0' || !std::all_of(version.begin(), version.end(), [](char c) { return c >= '0' && c <= '9'; })) return false;
    const std::string mine{std::to_string(FORMAT_VERSION)};
    return version.size() > mine.size() || (version.size() == mine.size() && version > mine);
}

size_t MaxFileBytes(ListKind kind)
{
    switch (kind) {
    case ListKind::HIDDEN_MESSAGES:
        return HEADER_CHARS + MAX_HIDDEN_MESSAGES * (TXID_CHARS + UINT32_CHARS + INT64_CHARS + INT64_CHARS + 4);
    case ListKind::MUTED_PAYERS:
        return HEADER_CHARS + MAX_MUTED_PAYERS * (2 * MAX_MUTED_SCRIPT_BYTES + INT64_CHARS + 2);
    case ListKind::HIDDEN_TEXTS:
        return HEADER_CHARS + MAX_HIDDEN_TEXTS * (HASH64_CHARS + INT64_CHARS + 2 * MAX_TEXT_SAMPLE_BYTES + 3);
    case ListKind::TEXT_KEY:
        return HEADER_CHARS + 2 * HASH64_CHARS + 1;
    }
    return 0;
}

uint64_t KeyCheck(const TextKey& key)
{
    const std::string text{KEY_CHECK_TEXT};
    return CSipHasher(key.k0, key.k1).Write(reinterpret_cast<const unsigned char*>(text.data()), text.size()).Finalize();
}

std::string WriteHiddenMessages(const std::vector<HiddenMessage>& messages)
{
    std::string out{Header(HIDDEN_MESSAGES_HEADER) + "\n"};
    for (const HiddenMessage& m : messages) {
        out += m.txid.GetHex() + " " + std::to_string(m.vout) + " " + std::to_string(m.height) + " " + std::to_string(m.added) + "\n";
    }
    return out;
}

std::string WriteMutedPayers(const std::vector<MutedPayer>& payers)
{
    std::string out{Header(MUTED_PAYERS_HEADER) + "\n"};
    for (const MutedPayer& p : payers) out += HexStr(p.script) + " " + std::to_string(p.added) + "\n";
    return out;
}

std::string WriteHiddenTexts(const std::vector<HiddenText>& texts, const TextKey& key)
{
    std::string out{Header(HIDDEN_TEXTS_HEADER) + " " + Hash64(KeyCheck(key)) + "\n"};
    for (const HiddenText& t : texts) {
        // An empty sample is written as "-", so that every line has its three fields.
        const std::string sample{CutUtf8(t.sample, MAX_TEXT_SAMPLE_BYTES)};
        out += Hash64(t.hash) + " " + std::to_string(t.added) + " " + (sample.empty() ? std::string{"-"} : HexStr(sample)) + "\n";
    }
    return out;
}

std::string WriteTextKey(const TextKey& key)
{
    return Header(TEXT_KEY_HEADER) + "\n" + Hash64(key.k0) + Hash64(key.k1) + "\n";
}

bool ParseHiddenMessages(Span<const unsigned char> bytes, std::vector<HiddenMessage>& out)
{
    out.clear();
    std::vector<HiddenMessage> read;
    std::vector<std::string> lines;
    std::vector<std::string> extra;
    if (bytes.size() > MaxFileBytes(ListKind::HIDDEN_MESSAGES) || !SplitLines(bytes, lines) || lines.empty()) return false;
    if (!ParseHeader(lines[0], HIDDEN_MESSAGES_HEADER, extra) || !extra.empty()) return false;
    if (lines.size() - 1 > MAX_HIDDEN_MESSAGES) return false;
    std::set<std::pair<uint256, uint32_t>> seen;
    for (size_t i = 1; i < lines.size(); ++i) {
        const std::vector<std::string> fields{Fields(lines[i])};
        HiddenMessage m;
        int64_t vout{0};
        int64_t height{0};
        if (fields.size() != 4 || !ParseTxid(fields[0], m.txid) || !ParseNumber(fields[1], 0, std::numeric_limits<uint32_t>::max(), vout) ||
            !ParseNumber(fields[2], -1, std::numeric_limits<int32_t>::max(), height) ||
            !ParseNumber(fields[3], 0, std::numeric_limits<int64_t>::max(), m.added)) {
            return false;
        }
        m.vout = uint32_t(vout);
        m.height = int32_t(height);
        if (seen.emplace(m.txid, m.vout).second) read.push_back(m);
    }
    out = std::move(read);
    return true;
}

bool ParseMutedPayers(Span<const unsigned char> bytes, std::vector<MutedPayer>& out)
{
    out.clear();
    std::vector<MutedPayer> read;
    std::vector<std::string> lines;
    std::vector<std::string> extra;
    if (bytes.size() > MaxFileBytes(ListKind::MUTED_PAYERS) || !SplitLines(bytes, lines) || lines.empty()) return false;
    if (!ParseHeader(lines[0], MUTED_PAYERS_HEADER, extra) || !extra.empty()) return false;
    if (lines.size() - 1 > MAX_MUTED_PAYERS) return false;
    std::set<CScript> seen;
    for (size_t i = 1; i < lines.size(); ++i) {
        const std::vector<std::string> fields{Fields(lines[i])};
        MutedPayer p;
        if (fields.size() != 2 || !IsLowerHex(fields[0]) || fields[0].size() % 2 != 0 || fields[0].size() / 2 > MAX_MUTED_SCRIPT_BYTES ||
            !ParseNumber(fields[1], 0, std::numeric_limits<int64_t>::max(), p.added)) {
            return false;
        }
        const std::vector<unsigned char> script{ParseHex(fields[0])};
        p.script = CScript(script.begin(), script.end());
        if (seen.insert(p.script).second) read.push_back(std::move(p));
    }
    out = std::move(read);
    return true;
}

bool ParseHiddenTexts(Span<const unsigned char> bytes, const TextKey& key, std::vector<HiddenText>& out)
{
    out.clear();
    std::vector<HiddenText> read;
    std::vector<std::string> lines;
    std::vector<std::string> extra;
    if (bytes.size() > MaxFileBytes(ListKind::HIDDEN_TEXTS) || !SplitLines(bytes, lines) || lines.empty()) return false;
    uint64_t check{0};
    if (!ParseHeader(lines[0], HIDDEN_TEXTS_HEADER, extra) || extra.size() != 1 || !ParseHash64(extra[0], check)) return false;
    // Hashes made with another key match nothing under this one.
    if (check != KeyCheck(key)) return false;
    if (lines.size() - 1 > MAX_HIDDEN_TEXTS) return false;
    std::unordered_set<uint64_t> seen;
    for (size_t i = 1; i < lines.size(); ++i) {
        const std::vector<std::string> fields{Fields(lines[i])};
        HiddenText t;
        if (fields.size() != 3 || !ParseHash64(fields[0], t.hash) || !ParseNumber(fields[1], 0, std::numeric_limits<int64_t>::max(), t.added)) return false;
        if (fields[2] != "-") {
            if (!IsLowerHex(fields[2]) || fields[2].size() % 2 != 0 || fields[2].size() / 2 > MAX_TEXT_SAMPLE_BYTES) return false;
            const std::vector<unsigned char> sample{ParseHex(fields[2])};
            t.sample.assign(sample.begin(), sample.end());
        }
        if (seen.insert(t.hash).second) read.push_back(std::move(t));
    }
    out = std::move(read);
    return true;
}

bool ParseTextKey(Span<const unsigned char> bytes, TextKey& out)
{
    std::vector<std::string> lines;
    std::vector<std::string> extra;
    if (bytes.size() > MaxFileBytes(ListKind::TEXT_KEY) || !SplitLines(bytes, lines) || lines.size() != 2) return false;
    if (!ParseHeader(lines[0], TEXT_KEY_HEADER, extra) || !extra.empty()) return false;
    if (lines[1].size() != 2 * HASH64_CHARS) return false;
    TextKey key;
    if (!ParseHash64(lines[1].substr(0, HASH64_CHARS), key.k0) || !ParseHash64(lines[1].substr(HASH64_CHARS), key.k1)) return false;
    out = key;
    return true;
}

std::string CutUtf8(const std::string& text, size_t max_bytes)
{
    if (text.size() <= max_bytes) return text;
    size_t end{max_bytes};
    // Back to the first byte of the sequence the limit falls in (a byte 10xxxxxx continues a sequence).
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80) --end;
    return text.substr(0, end);
}

} // namespace fext
