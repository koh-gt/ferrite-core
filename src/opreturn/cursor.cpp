// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The cursor of the OP_RETURN index's rpc calls: writing it as text, and reading it back strictly. Its layout, and
// why every other text is refused: opreturn/cursor.h.

#include <opreturn/cursor.h>

#include <util/strencodings.h>

#include <algorithm>
#include <array>
#include <limits>
#include <vector>

namespace opreturn {
namespace {

//! The bytes of a cursor, as the layout in cursor.h lists them.
constexpr size_t CURSOR_BYTES{CURSOR_HEX_SIZE / 2};
constexpr size_t FLAGS_AT{1};
constexpr size_t HEIGHT_AT{2};
constexpr size_t ROW_AT{6};
constexpr size_t HASH_AT{10};
//! The only flag: the cursor was made for order "desc".
constexpr uint8_t FLAG_DESC{0x01};

//! The N bytes that 2 * N hex digits (either case) spell; false when the text is anything else.
template <size_t N>
bool HexBytes(const std::string& text, std::array<uint8_t, N>& out)
{
    if (text.size() != 2 * N) return false;
    for (size_t i = 0; i < N; ++i) {
        const signed char high = HexDigit(text[2 * i]);
        const signed char low = HexDigit(text[2 * i + 1]);
        if (high < 0 || low < 0) return false;
        out[i] = uint8_t((high << 4) | low);
    }
    return true;
}

uint32_t ReadBigEndian32(const uint8_t* bytes)
{
    return (uint32_t{bytes[0]} << 24) | (uint32_t{bytes[1]} << 16) | (uint32_t{bytes[2]} << 8) | uint32_t{bytes[3]};
}

void WriteBigEndian32(uint8_t* bytes, uint32_t value)
{
    bytes[0] = uint8_t(value >> 24);
    bytes[1] = uint8_t(value >> 16);
    bytes[2] = uint8_t(value >> 8);
    bytes[3] = uint8_t(value);
}

//! A hash as rpc calls print it: uint256::GetHex() writes the last byte first.
void ReadPrintedHash(const uint8_t* bytes, uint256& out)
{
    std::reverse_copy(bytes, bytes + out.size(), out.begin());
}

} // namespace

std::string EncodeCursor(const Cursor& cursor)
{
    std::array<uint8_t, CURSOR_BYTES> bytes{};
    bytes[0] = CURSOR_VERSION;
    bytes[FLAGS_AT] = cursor.desc ? FLAG_DESC : 0;
    WriteBigEndian32(&bytes[HEIGHT_AT], uint32_t(std::max<int32_t>(cursor.height, 0)));
    WriteBigEndian32(&bytes[ROW_AT], cursor.row);
    std::reverse_copy(cursor.block_hash.begin(), cursor.block_hash.end(), &bytes[HASH_AT]);
    return HexStr(bytes);
}

bool DecodeCursor(const std::string& text, Cursor& out)
{
    std::array<uint8_t, CURSOR_BYTES> bytes;
    if (!HexBytes(text, bytes)) return false;
    if (bytes[0] != CURSOR_VERSION || (bytes[FLAGS_AT] & ~FLAG_DESC) != 0) return false;
    const uint32_t height = ReadBigEndian32(&bytes[HEIGHT_AT]);
    if (height > uint32_t(std::numeric_limits<int32_t>::max())) return false;
    Cursor cursor;
    cursor.desc = (bytes[FLAGS_AT] & FLAG_DESC) != 0;
    cursor.height = int32_t(height);
    cursor.row = ReadBigEndian32(&bytes[ROW_AT]);
    ReadPrintedHash(&bytes[HASH_AT], cursor.block_hash);
    out = cursor;
    return true;
}

bool DecodeBlockHash(const std::string& text, uint256& out)
{
    std::array<uint8_t, BLOCK_HASH_HEX_SIZE / 2> bytes;
    if (!HexBytes(text, bytes)) return false;
    ReadPrintedHash(bytes.data(), out);
    return true;
}

} // namespace opreturn
