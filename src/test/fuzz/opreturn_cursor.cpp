// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The cursor of the OP_RETURN rpc calls (opreturn/cursor.h) read from any text: a text it reads is a cursor whose
// text, written again, is the same text in lower case; every cursor written reads back as itself; a block hash read
// from text is written back the same way; and nothing else is read.

#include <opreturn/cursor.h>
#include <test/fuzz/FuzzedDataProvider.h>
#include <test/fuzz/fuzz.h>
#include <test/fuzz/util.h>
#include <util/strencodings.h>

#include <cassert>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

using namespace opreturn;

void initialize() {}

void test_one_input(const std::vector<uint8_t>& buffer)
{
    FuzzedDataProvider provider(buffer.data(), buffer.size());

    // Any text, read as a cursor and as a block hash.
    const std::string text = provider.ConsumeRandomLengthString(200);
    Cursor cursor;
    if (DecodeCursor(text, cursor)) {
        assert(text.size() == CURSOR_HEX_SIZE);
        assert(cursor.height >= 0);
        assert(EncodeCursor(cursor) == ToLower(text));
    }
    uint256 hash;
    if (DecodeBlockHash(text, hash)) {
        assert(text.size() == BLOCK_HASH_HEX_SIZE);
        assert(hash.GetHex() == ToLower(text));
    }

    // Any cursor a call can make, written and read back.
    Cursor made;
    made.desc = provider.ConsumeBool();
    made.height = provider.ConsumeIntegralInRange<int32_t>(0, std::numeric_limits<int32_t>::max());
    made.row = provider.ConsumeIntegral<uint32_t>();
    made.block_hash = ConsumeUInt256(provider);
    const std::string written = EncodeCursor(made);
    assert(written.size() == CURSOR_HEX_SIZE && IsHex(written));
    Cursor read;
    assert(DecodeCursor(written, read) && read == made);
}
