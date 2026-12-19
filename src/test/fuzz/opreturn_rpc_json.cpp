// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The functions that turn the OP_RETURN index's rows and gaps into JSON (rpc/opreturn.h), fed rows whose scripts,
// paying scripts and facts are any bytes and values: every answer, at every verbosity, holds only the bytes 0x20 to
// 0x7e and reads back to itself, and a script or data leaves only as the hex of its bytes.

#include <chainparams.h>
#include <interfaces/opreturn.h>
#include <opreturn/coverage.h>
#include <opreturn/format.h>
#include <opreturn/script.h>
#include <rpc/opreturn.h>
#include <test/fuzz/FuzzedDataProvider.h>
#include <test/fuzz/fuzz.h>
#include <test/fuzz/util.h>
#include <univalue.h>
#include <util/strencodings.h>

#include <cassert>
#include <cstdint>
#include <string>
#include <vector>

using namespace opreturn;

namespace {

void CheckWritten(const UniValue& value)
{
    const std::string text = value.write();
    for (const unsigned char c : text) assert(c >= 0x20 && c <= 0x7e);
    UniValue read;
    assert(read.read(text));
    assert(read.write() == text);
}

} // namespace

void initialize()
{
    // Addresses are written with the network's prefixes.
    SelectParams(CBaseChainParams::REGTEST);
}

void test_one_input(const std::vector<uint8_t>& buffer)
{
    FuzzedDataProvider provider(buffer.data(), buffer.size());

    RowView row;
    row.key = {provider.ConsumeIntegralInRange<int32_t>(0, std::numeric_limits<int32_t>::max()), provider.ConsumeIntegral<uint32_t>()};
    row.txpos = provider.ConsumeIntegral<uint32_t>();
    row.vout = provider.ConsumeIntegral<uint32_t>();
    row.flags = provider.ConsumeIntegral<uint16_t>();
    row.value = provider.ConsumeIntegralInRange<CAmount>(0, MAX_MONEY);
    row.data_size = provider.ConsumeIntegral<uint32_t>();
    row.tx.txid = ConsumeUInt256(provider);
    row.tx.block_time = provider.ConsumeIntegral<uint32_t>();
    row.tx.tx_flags = provider.ConsumeIntegral<uint32_t>();
    row.tx.paid_by_kind = PaidByKind(provider.ConsumeIntegralInRange<uint8_t>(0, uint8_t(PaidByKind::HOGEX)));
    const std::vector<uint8_t> paid_by = provider.ConsumeBytes<uint8_t>(provider.ConsumeIntegralInRange<size_t>(0, 200));
    row.tx.paid_by = CScript(paid_by.begin(), paid_by.end());
    row.tx.fee = provider.ConsumeBool() ? -1 : provider.ConsumeIntegralInRange<CAmount>(0, MAX_MONEY);
    row.tx.vsize = provider.ConsumeIntegral<uint32_t>();
    row.tx.n_in = provider.ConsumeIntegral<uint32_t>();
    row.tx.n_out = provider.ConsumeIntegral<uint32_t>();
    row.tx.n_rows = provider.ConsumeIntegral<uint32_t>();
    const uint256 block_hash = ConsumeUInt256(provider);
    std::vector<unsigned char> script = provider.ConsumeBytes<unsigned char>(provider.ConsumeIntegralInRange<size_t>(0, 5000));
    // Mostly OP_RETURN scripts, which rows are, but any bytes too.
    if (!script.empty() && provider.ConsumeBool()) script[0] = OP_RETURN;
    row.script_size = uint32_t(script.size());

    for (int verbosity = 0; verbosity <= 2; ++verbosity) {
        const UniValue written = rpc::RowToUniv(row, block_hash, verbosity, script);
        CheckWritten(written);
        assert(written["blockhash"].get_str() == block_hash.GetHex());
        if (verbosity >= 1) assert(written["data"].get_str() == HexStr(ParseOpReturn(script).data));
        if (verbosity >= 2) assert(written["script"].get_str() == HexStr(script));
        if (row.tx.paid_by_kind == PaidByKind::SCRIPT) assert(written["paid_by"]["script"].get_str() == HexStr(paid_by));
    }

    std::vector<rpc::AnswerGap> gaps;
    while (gaps.size() < 10 && provider.ConsumeBool()) {
        gaps.push_back({provider.ConsumeIntegral<int32_t>(), provider.ConsumeIntegral<int32_t>(),
                        rpc::GapKind(provider.ConsumeIntegralInRange<uint8_t>(0, uint8_t(rpc::GapKind::TRIMMED)))});
    }
    CheckWritten(rpc::GapsToUniv(gaps));
}
