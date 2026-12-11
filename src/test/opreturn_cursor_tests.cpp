// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

/**
 * The tests of the cursor of the OP_RETURN index's rpc calls (opreturn/cursor.h): its layout, which clients store,
 * and its strict reading, which refuses every text that is not exactly a cursor of this layout. Pure functions;
 * nothing here depends on time or on a node.
 */

#include <opreturn/cursor.h>

#include <test/util/setup_common.h>
#include <uint256.h>
#include <util/strencodings.h>

#include <boost/test/unit_test.hpp>

#include <string>

using namespace opreturn;

namespace {

//! The hash of the examples of the rpc calls' help and of the client reference.
const std::string EXAMPLE_HASH{"2818e597cb5da3f0f49a57a9c81a60dea3e9ee0044ec6f6180038b4d27535eca"};

Cursor Example(bool desc, int32_t height, uint32_t row)
{
    return Cursor{desc, height, row, uint256S(EXAMPLE_HASH)};
}

bool Refused(const std::string& text)
{
    Cursor cursor = Example(false, 7, 7);
    const Cursor before = cursor;
    return !DecodeCursor(text, cursor) && cursor == before;
}

} // namespace

BOOST_FIXTURE_TEST_SUITE(opreturn_cursor_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(layout)
{
    // The bytes are the version, the flags, the height and the row number big-endian, and the block hash as rpc calls
    // print it: the examples of the help and of the client reference, which clients may have stored.
    BOOST_CHECK_EQUAL(EncodeCursor(Example(false, 111, CURSOR_ROW_ASC_DONE)),
                      "01000000006fffffffff" + EXAMPLE_HASH);
    BOOST_CHECK_EQUAL(EncodeCursor(Example(true, 111, CURSOR_ROW_DESC_DONE)),
                      "01010000006f00000000" + EXAMPLE_HASH);
    BOOST_CHECK_EQUAL(EncodeCursor(Example(false, 2147483647, 0x01020304)), "01007fffffff01020304" + EXAMPLE_HASH);
    BOOST_CHECK_EQUAL(EncodeCursor(Example(true, 0, 1)).size(), CURSOR_HEX_SIZE);
    BOOST_CHECK_EQUAL(CURSOR_HEX_SIZE, 84U);
    // The two forms that mean "the whole block is done".
    BOOST_CHECK_EQUAL(CURSOR_ROW_ASC_DONE, 0xffffffffU);
    BOOST_CHECK_EQUAL(CURSOR_ROW_DESC_DONE, 0U);
}

BOOST_AUTO_TEST_CASE(round_trip)
{
    // Every cursor reads back as itself, in either order, at the edges of its height and row number, from its text
    // in lower case (as written) and in upper case.
    for (const bool desc : {false, true}) {
        for (const int32_t height : {0, 1, 111, 2147483646, 2147483647}) {
            for (const uint32_t row : {0U, 1U, 999U, 0xfffffffeU, 0xffffffffU}) {
                const Cursor cursor = Example(desc, height, row);
                const std::string text = EncodeCursor(cursor);
                BOOST_CHECK(IsHex(text));
                Cursor read;
                BOOST_CHECK(DecodeCursor(text, read));
                BOOST_CHECK(read == cursor);
                Cursor read_upper;
                BOOST_CHECK(DecodeCursor(ToUpper(text), read_upper));
                BOOST_CHECK(read_upper == cursor);
            }
        }
    }
}

BOOST_AUTO_TEST_CASE(strict_reading)
{
    // A text that is not exactly a cursor of this layout is refused, and the value given is left as it was.
    const std::string good = EncodeCursor(Example(false, 111, 5));
    BOOST_CHECK(!Refused(good));
    // Lengths: empty, a block hash, one digit less and more, twice.
    for (const std::string& text : {std::string{}, EXAMPLE_HASH, good.substr(1), good + "0", good + good, good.substr(0, 83)}) {
        BOOST_CHECK_MESSAGE(Refused(text), text);
    }
    // A digit that is not hex, at every position; a space, a sign, a NUL.
    for (size_t i = 0; i < good.size(); ++i) {
        for (const char c : {'g', 'G', ' ', '-', '+', '\0', 'x'}) {
            std::string text = good;
            text[i] = c;
            BOOST_CHECK_MESSAGE(Refused(text), i);
        }
    }
    // The version: only 01.
    for (const char* version : {"00", "02", "10", "ff"}) BOOST_CHECK(Refused(version + good.substr(2)));
    // The flags: only bit 0.
    for (const char* flags : {"02", "03", "80", "81", "ff"}) BOOST_CHECK(Refused(good.substr(0, 2) + flags + good.substr(4)));
    // The height: at most 2147483647.
    Cursor read;
    BOOST_CHECK(DecodeCursor("01007fffffff00000000" + EXAMPLE_HASH, read));
    BOOST_CHECK_EQUAL(read.height, 2147483647);
    for (const char* height : {"80000000", "ffffffff", "80000001"}) {
        BOOST_CHECK(Refused(std::string("0100") + height + "00000000" + EXAMPLE_HASH));
    }
}

BOOST_AUTO_TEST_CASE(block_hash)
{
    // A block hash is read as rpc calls print it, in either case; any other text is refused.
    uint256 hash;
    BOOST_CHECK(DecodeBlockHash(EXAMPLE_HASH, hash));
    BOOST_CHECK_EQUAL(hash.GetHex(), EXAMPLE_HASH);
    BOOST_CHECK(DecodeBlockHash(ToUpper(EXAMPLE_HASH), hash));
    BOOST_CHECK_EQUAL(hash.GetHex(), EXAMPLE_HASH);
    const uint256 before = hash;
    for (const std::string& text : {std::string{}, EXAMPLE_HASH.substr(1), EXAMPLE_HASH + "0", "0x" + EXAMPLE_HASH.substr(2),
                                    " " + EXAMPLE_HASH.substr(1), EXAMPLE_HASH.substr(0, 63) + "g",
                                    EncodeCursor(Example(false, 1, 1))}) {
        BOOST_CHECK_MESSAGE(!DecodeBlockHash(text, hash), text);
        BOOST_CHECK(hash == before);
    }
}

BOOST_AUTO_TEST_SUITE_END()
