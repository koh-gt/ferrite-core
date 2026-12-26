// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_FEXT_MODERATION_H
#define BITCOIN_FEXT_MODERATION_H

#include <coins.h>
#include <opreturn/format.h>
#include <optional.h>
#include <script/script.h>
#include <span.h>
#include <uint256.h>

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

/**
 * The FEXT tab's local moderation, the part without Qt: what the user hid and muted, how the lists are written to
 * their files and read back, the keyed hash that finds a hidden text again, and the table of texts met that hides
 * repeated ones. It acts on this computer only: nothing is sent anywhere and the index keeps every row; a hidden
 * message is only not shown.
 *
 * The lists. Hidden messages are named by their transaction and output (txid:vout, which a reorganisation does not
 * change); muted payers by the script of the coin that paid (only a script that has an address, at most
 * MAX_MUTED_SCRIPT_BYTES); hidden texts by TextHash, a 64-bit SipHash of the text's skeleton (fext::Skeleton: texts
 * that look alike share it) under a key of 128 random bits kept in a file of its own, so that a stranger cannot make
 * a text whose hash meets one the user hid. A text whose skeleton is empty (no visible letter) has no hash, and so
 * hides nothing and is hidden by nothing.
 *
 * The files. Each list is a text file: a version line ("fext-hidden-messages 1"), then one entry per line, fields
 * apart by one space, numbers in decimal, ids and bytes in lowercase hexadecimal. A file is read whole and refused as
 * a whole: anything that is not exactly the format (another first line, a newer version, a field out of range, a
 * line too long, more entries than the list holds, more bytes than such a list can take) makes it unreadable. Its
 * caller leaves one of a newer version alone (MadeByNewerVersion: a version line whose version, digits without a
 * leading zero, is greater than this program's, however many digits it has) and sets any other aside as damaged.
 * The hidden texts' first line also holds a check of the key their hashes were made with, so a list made with another
 * key is not used with this one. Reading costs time linear in the file, which is bounded (MaxFileBytes).
 *
 * Every function here is pure: no file, no clock, no lock; any thread.
 */
namespace fext {

/**
 * What a list holds at most. Hiding more is refused until the user removes entries (nothing is dropped silently).
 * The bounds keep each change of a list near 20 ms of the GUI thread: a change writes its list whole and makes its
 * sets anew. Reading the lists whole when the page is handed the index takes longer at the bounds, up to about 55 ms,
 * once in each start of the program. Measured (FextModerationTests::largeLists, offscreen, a 2.1 GHz Xeon running
 * other builds at a load of 1 to 4), each list one below its bound and the others empty: 19,999 hidden messages read
 * in 26 to 46 ms, a message hidden or shown again in 19 to 22 ms (once 74 ms, the write waiting for the disk); 9,999
 * muted payers read in 11 to 13 ms, a payer muted or unmuted in 5 to 11 ms; 9,999 hidden texts read in 18 ms, a text
 * hidden or shown again in 10 to 16 ms. All three lists at once: read in 44 to 55 ms, a message hidden in 21 to 24 ms,
 * a payer muted in 10 to 12 ms, a text hidden in 16 to 17 ms.
 */
static constexpr size_t MAX_HIDDEN_MESSAGES{20000};
static constexpr size_t MAX_MUTED_PAYERS{10000};
static constexpr size_t MAX_HIDDEN_TEXTS{10000};
//! The longest payer script that can be muted: the longest script that has an address.
static constexpr size_t MAX_MUTED_SCRIPT_BYTES{opreturn::SPENT_SCRIPT_INLINE_SIZE};
//! A hidden text keeps at most this many bytes of the text it was hidden from (whole UTF-8 sequences), so that the
//! list can show the user which text it is.
static constexpr size_t MAX_TEXT_SAMPLE_BYTES{120};

//! The lists, by their files.
enum class ListKind : uint8_t {
    HIDDEN_MESSAGES,
    MUTED_PAYERS,
    HIDDEN_TEXTS,
    TEXT_KEY, //!< the key of the hidden texts' hashes (one line), not a list
};

struct HiddenMessage {
    uint256 txid;
    uint32_t vout{0};
    int32_t height{-1}; //!< the block it was in when hidden (-1: unconfirmed); only shown, never matched
    int64_t added{0};   //!< when it was hidden, seconds since 1970
};

struct MutedPayer {
    CScript script;
    int64_t added{0};
};

struct HiddenText {
    uint64_t hash{0};
    int64_t added{0};
    std::string sample; //!< UTF-8, at most MAX_TEXT_SAMPLE_BYTES: the start of the text, as the list showed it
};

//! The key of TextHash.
struct TextKey {
    uint64_t k0{0};
    uint64_t k1{0};
    friend bool operator==(const TextKey& a, const TextKey& b) { return a.k0 == b.k0 && a.k1 == b.k1; }
    friend bool operator!=(const TextKey& a, const TextKey& b) { return !(a == b); }
};

/**
 * The hash a text is hidden by: SipHash-2-4 under `key` of the skeleton of `data` (the message's data, of which
 * Skeleton reads at most its first SKELETON_MAX_BYTES bytes). Nothing for a text whose skeleton is empty. Costs time
 * linear in at most SKELETON_MAX_BYTES bytes.
 */
Optional<uint64_t> TextHash(const TextKey& key, Span<const unsigned char> data);

//! A message's id for the table of texts met: a keyed hash of its transaction and output.
uint64_t MessageId(const TextKey& key, const uint256& txid, uint32_t vout);

//! Whether every byte of the data is printable ASCII (0x20 to 0x7e), a tab or a line end (CR, LF): "ASCII only" shows
//! only such messages, which most people call plain ASCII text. An empty message passes. One pass.
bool IsPlainAscii(Span<const unsigned char> data);

/**
 * The texts met while the loader decided rows, for "Hide repeated texts": the first message met with a text stays
 * shown, every other message with that text met afterwards is hidden, in the order the rows are decided (newest
 * first at first, so the copy shown is usually the newest). Only a message that the list shows meets its text: one
 * that another rule hides is asked about (IsRepeat) but not entered, or it would keep every other copy of its text
 * hidden (fext::DecideRow). The table remembers which message met a text first, so that deciding that message again
 * (a list read anew, a height read again) shows it again: a row shown never turns hidden. A first message the user
 * hides by hand hands its text over to the next message met with it (SetHidden); one that another rule hides only
 * later (its payer muted, a stricter rule), or that left the chain for good (its transaction replaced), keeps its
 * text until the table is cleared. An open-addressing table of SLOTS slots of 16 bytes (8 MiB, made at the first
 * text met) holding at most MAX_TEXTS texts; once full, a new text is not remembered and stays shown (UNTRACKED), and
 * the table says so (Untracked) until it is cleared. One thread uses it.
 */
class MetTexts
{
public:
    static constexpr size_t SLOTS{size_t{1} << 19};
    static constexpr size_t MAX_TEXTS{SLOTS / 4 * 3};

    enum class Met : uint8_t {
        FIRST,     //!< this message met the text first: shown
        REPEAT,    //!< another message met it first: hidden
        UNTRACKED, //!< the table is full and the text was not in it: shown
    };
    //! Meets a text in a message. Costs one probe sequence of the table, short while it is at most 3/4 full.
    Met Meet(uint64_t text_hash, uint64_t message_id);
    //! Whether Meet would say REPEAT of this message: another message met the text first, and was not hidden by hand
    //! since. Enters nothing, for a caller that decides other rules before the message may be a text's first. Costs
    //! one probe sequence.
    bool IsRepeat(uint64_t text_hash, uint64_t message_id) const;
    /**
     * The messages the user hid by hand (ModerationSet::hidden, by their MessageId under `key`): a text whose first
     * message is one of them is taken over by the next message met with it (FIRST), so that hiding the copy shown does
     * not leave the text without one once its copies are read again. Costs a keyed hash of each; kept until the next
     * call.
     */
    void SetHidden(const std::unordered_set<COutPoint, SaltedOutpointHasher>& hidden, const TextKey& key);
    //! Whether the table is full (a new text is not remembered).
    bool Full() const { return m_count >= m_size / 4 * 3; }
    //! Whether a text was not remembered (UNTRACKED) since the table was cleared: copies of such texts show.
    bool Untracked() const { return m_untracked; }
    size_t Count() const { return m_count; }
    //! Forgets every text met, and gives the table's memory back.
    void Clear();
    //! For tests: the slots of the tables that make their memory from now on, a power of two of at least 4 (0: SLOTS).
    static void SetSlotsForTest(size_t slots);

private:
    //! A slot: the text's hash (0: empty; a hash of 0 is stored as 1) and the message that met it first.
    std::vector<std::pair<uint64_t, uint64_t>> m_slots;
    //! The slots the table has once it made its memory.
    size_t m_size{SLOTS};
    //! SetHidden's messages.
    std::unordered_set<uint64_t> m_hidden;
    size_t m_count{0};
    bool m_untracked{false};
};

/**
 * The lists as the loader uses them: sets made once from the lists when they change, shared by the jobs that read
 * with them (std::shared_ptr<const ModerationSet>). Costs per row: a hash-set look-up of the row's txid:vout, a
 * look-up of its payer's script, and of its text's hash when hidden texts exist.
 */
struct ModerationSet {
    std::unordered_set<COutPoint, SaltedOutpointHasher> hidden;
    std::set<CScript> muted;
    std::unordered_set<uint64_t> texts;
    TextKey key;
    //! Grows each time "Hide repeated texts" is switched on or the key changes: the loader forgets the texts it met
    //! when it sees a new one.
    uint64_t repeated_epoch{0};
    //! How often the store changed each list (0: a set not made by a store): two sets with the same version of a list
    //! (not 0) hold the same entries in it, so a comparison of the sets (CompareFilters) skips that list.
    uint64_t hidden_version{0};
    uint64_t muted_version{0};
    uint64_t texts_version{0};
};

//! The bytes a list's file may have at most: its first line and as many entries as the list holds, each at its
//! longest. A larger file is damaged.
size_t MaxFileBytes(ListKind kind);
/**
 * Whether a list's file (its first bytes, at least its first line) says it was made by a newer version of the format:
 * its first line names the list and a version above the one this program writes, a number in digits without a leading
 * zero, of any length (compared by its count of digits, then digit by digit). Such a file is not damaged: the program
 * leaves it as it is, unused, for the version that wrote it. Any other version (a leading zero, a sign, another
 * character, this version or a lower one) is no newer version's: its file is damaged unless it is exactly this
 * program's format. Reads the first line only, in time linear in its length.
 */
bool MadeByNewerVersion(ListKind kind, Span<const unsigned char> bytes);

//! The first line of the hidden texts' file holds this check of the key: a list made with another key is not used.
uint64_t KeyCheck(const TextKey& key);

//! The files' contents. Each Write gives a file that the matching Parse reads back as the same list.
std::string WriteHiddenMessages(const std::vector<HiddenMessage>& messages);
std::string WriteMutedPayers(const std::vector<MutedPayer>& payers);
std::string WriteHiddenTexts(const std::vector<HiddenText>& texts, const TextKey& key);
std::string WriteTextKey(const TextKey& key);

//! Read a file's contents (all of them: the caller reads at most MaxFileBytes + 1 bytes); false, with `out` empty,
//! when they are not exactly the format (the caller sets the file aside). A line ends with LF; a CR before it is
//! allowed. An entry that repeats an earlier one is left out. Never throws.
bool ParseHiddenMessages(Span<const unsigned char> bytes, std::vector<HiddenMessage>& out);
bool ParseMutedPayers(Span<const unsigned char> bytes, std::vector<MutedPayer>& out);
//! `key`: the key of this data directory; a list made with another key is refused as damaged.
bool ParseHiddenTexts(Span<const unsigned char> bytes, const TextKey& key, std::vector<HiddenText>& out);
bool ParseTextKey(Span<const unsigned char> bytes, TextKey& out);

//! The first `max_bytes` bytes of UTF-8 text, cut before a sequence that would not fit whole.
std::string CutUtf8(const std::string& text, size_t max_bytes);

} // namespace fext

#endif // BITCOIN_FEXT_MODERATION_H
