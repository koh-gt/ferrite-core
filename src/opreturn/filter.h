// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_OPRETURN_FILTER_H
#define BITCOIN_OPRETURN_FILTER_H

#include <opreturn/format.h>
#include <optional.h>
#include <script/script.h>
#include <span.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <vector>

/**
 * The filter of the rpc call searchopreturns (src/rpc/opreturn.cpp): which confirmed OP_RETURN outputs a search
 * returns. It compares bytes exactly: the data of an output with bytes to look for, the script of the coin that paid
 * for its transaction, the size of its data and its flags. It knows nothing about characters (no case folding, no
 * patterns): those searches of the FEXT tab need the GUI's Unicode tables and pattern language, which the node does
 * not take on.
 *
 * Cost. Every test is linear in the bytes it looks at, whatever the bytes are: an output's facts are compared in
 * constant time, a payer's script in at most MAX_SCRIPT_SIZE byte comparisons, and only the data within the first
 * SEARCHED_SCRIPT_BYTES bytes of the output's script is searched: it is parsed once, compared with `prefix` in at
 * most MAX_NEEDLE_SIZE byte comparisons, and searched for each of `contains` and `text` with the Knuth-Morris-Pratt
 * algorithm, in at most twice as many byte comparisons as it has bytes (a plain search could be made to take up to
 * MAX_NEEDLE_SIZE times as many). Pure functions and constant objects, safe on any thread.
 */
namespace opreturn {

struct RowView;

//! The most bytes `contains`, `prefix` and `text` may hold.
static constexpr size_t MAX_NEEDLE_SIZE{256};
//! The script bytes of an output whose data a search examines: the first piece of a script longer than its head, so
//! that an output costs at most one read of a piece, however long its script.
static constexpr size_t SEARCHED_SCRIPT_BYTES{SCRIPT_PIECE_SIZE};
//! The largest data size `min_data_size` and `max_data_size` may name: above any output's data.
static constexpr uint32_t MAX_DATA_SIZE_ARG{1000000};

//! Bytes to find in data, prepared once for a search in linear time (Knuth-Morris-Pratt).
class BytesFinder
{
public:
    //! `needle`: 1 to MAX_NEEDLE_SIZE bytes.
    explicit BytesFinder(std::vector<unsigned char> needle);

    /**
     * Whether `data` contains the needle. At most 2 * data.size() byte comparisons, whatever the bytes: each one either
     * moves on in the data or falls back in the needle, and the needle never falls back further than it moved on.
     * `comparisons`, when given, is raised by the number made, for the test of that bound.
     */
    bool FoundIn(Span<const unsigned char> data, size_t* comparisons = nullptr) const;

    const std::vector<unsigned char>& Needle() const { return m_needle; }

private:
    std::vector<unsigned char> m_needle;
    //! For each i, the length of the longest proper prefix of the needle's first i + 1 bytes that is also their
    //! suffix: where the search goes on in the needle after a byte of the data differs from byte i + 1.
    std::vector<size_t> m_fallback;
};

//! Which outputs a search returns: an output matches when it passes every key given.
struct OutputFilter {
    //! `prefix`: the data starts with these bytes; empty when not given.
    std::vector<unsigned char> prefix;
    //! `contains` and `text` (its UTF-8 bytes): the data contains each.
    std::vector<BytesFinder> contains;
    //! `paid_by`: the coin the transaction's first input spends has this script.
    Optional<CScript> paid_by;
    //! `min_data_size` and `max_data_size`.
    uint32_t min_data_size{0};
    uint32_t max_data_size{std::numeric_limits<uint32_t>::max()};
    //! `flags` and `not_flags`: RowFlag bits the output must have all of, and none of.
    uint16_t flags{0};
    uint16_t not_flags{0};

    //! Whether a key tests the data (`prefix`, `contains`, `text`): only then does a search read scripts.
    bool SearchesData() const { return !prefix.empty() || !contains.empty(); }
};

//! What a filter found for an output.
enum class Match : uint8_t {
    NO,  //!< the output does not match
    YES, //!< it matches
    //! It is not known to match: every key holds as far as the data searched shows, but a data key is not satisfied
    //! there, and the output's data goes on after the first SEARCHED_SCRIPT_BYTES bytes of its script, which were
    //! not searched. A search counts it in `partial` and does not return it.
    UNKNOWN,
    FAILED, //!< the first piece of its script could not be read
};

/**
 * Tests an output against the filter, the cheapest tests first: its flags, data size and payer, which its row holds;
 * then the data keys, on the data within the first SEARCHED_SCRIPT_BYTES bytes of its script. That data is taken from
 * the row's script head (opreturn/format.h) when the head is the whole script, or when the filter has no `contains`
 * or `text` and the head's data is at least as long as `prefix`, which is nearly always; otherwise from the first
 * piece of the script, which `read_piece` reads (the script's first SEARCHED_SCRIPT_BYTES bytes, or all of a shorter
 * one; false when the read failed). With a data key, `row` must hold its whole head.
 */
Match Examine(const OutputFilter& filter, const RowView& row,
              const std::function<bool(std::vector<unsigned char>&)>& read_piece);

//! What a `paid_by` text names.
enum class PayerText : uint8_t {
    SCRIPT,  //!< an address of this chain, or a script in hex
    INVALID, //!< neither
    //! An MWEB address. No transparent input spends its coins, and it has no script: GetScriptForDestination makes an
    //! empty script of it, which would match every output paid by a coin with an empty script.
    MWEB,
};

/**
 * Reads `paid_by`: an address of this chain, as DecodeDestination reads it, otherwise a script in hex (either case)
 * of 1 to MAX_SCRIPT_SIZE bytes, the longest script a coin that can be spent has. Sets `script` for SCRIPT only.
 */
PayerText ParsePayer(const std::string& text, CScript& script);

} // namespace opreturn

#endif // BITCOIN_OPRETURN_FILTER_H
