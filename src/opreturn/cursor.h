// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_OPRETURN_CURSOR_H
#define BITCOIN_OPRETURN_CURSOR_H

#include <uint256.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>

/**
 * The cursor of the OP_RETURN rpc calls that page through rows (src/rpc/opreturn.cpp): the text a client passes
 * back to continue where an answer ended. It names a position, a block height and a row number in that block, and
 * the hash of the block at that height, so that a call can tell whether the block is still on the active chain.
 * A cursor carries no authority: a made-up one can only select a position in public data.
 *
 * As text a cursor is CURSOR_HEX_SIZE hex digits, the hex of these 42 bytes:
 *
 *   0       the version, CURSOR_VERSION
 *   1       flags: bit 0 set for order "desc"; every other bit zero
 *   2 to 5  the height, big-endian, at most 2147483647
 *   6 to 9  the row number, big-endian. Order "asc": every row up to and including it is done, and
 *           CURSOR_ROW_ASC_DONE means the whole block is done. Order "desc": every row from it upward is done, and
 *           CURSOR_ROW_DESC_DONE means the whole block is done
 *   10..41  the block's hash, in the byte order in which rpc calls print hashes
 *
 * Clients are told that the text is opaque; a later layout gets another version byte. The row number is the
 * record's (opreturn/format.h), which depends only on the block's content, so a cursor stays valid across restarts,
 * a rebuild of the index and -reindex. Pure functions of their arguments, safe on any thread.
 */
namespace opreturn {

//! The length of a cursor as text.
static constexpr size_t CURSOR_HEX_SIZE{84};
//! The length of a block hash as text, which the calls also take in place of a cursor.
static constexpr size_t BLOCK_HASH_HEX_SIZE{64};
//! The version byte of the layout above.
static constexpr uint8_t CURSOR_VERSION{1};
//! The row numbers that mean "the whole block is done" in each order.
static constexpr uint32_t CURSOR_ROW_ASC_DONE{std::numeric_limits<uint32_t>::max()};
static constexpr uint32_t CURSOR_ROW_DESC_DONE{0};

struct Cursor {
    bool desc{false};    //!< made by an answer of order "desc"
    int32_t height{0};   //!< 0 to 2147483647
    uint32_t row{0};     //!< as the layout above says for each order
    uint256 block_hash;  //!< of the active chain's block at `height` when the cursor was made

    friend bool operator==(const Cursor& a, const Cursor& b)
    {
        return a.desc == b.desc && a.height == b.height && a.row == b.row && a.block_hash == b.block_hash;
    }
    friend bool operator!=(const Cursor& a, const Cursor& b) { return !(a == b); }
};

//! The cursor as text: CURSOR_HEX_SIZE lower-case hex digits. A negative height is written as 0; callers never make one.
std::string EncodeCursor(const Cursor& cursor);

/**
 * Reads a cursor from text. False, leaving `out` unchanged, unless the text is exactly CURSOR_HEX_SIZE hex digits
 * (either case) whose version byte is CURSOR_VERSION, whose flags have no bit but bit 0, and whose height is at most
 * 2147483647. The length is checked first, so that text of any length costs no more than a cursor.
 */
bool DecodeCursor(const std::string& text, Cursor& out);

/**
 * Reads a block hash as rpc calls print it: exactly BLOCK_HASH_HEX_SIZE hex digits, in either case. False, leaving
 * `out` unchanged, for any other text.
 */
bool DecodeBlockHash(const std::string& text, uint256& out);

} // namespace opreturn

#endif // BITCOIN_OPRETURN_CURSOR_H
