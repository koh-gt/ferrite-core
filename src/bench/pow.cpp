// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <bench/bench.h>
#include <chain.h>
#include <consensus/params.h>
#include <pow.h>
#include <primitives/block.h>
#include <uint256.h>

#include <array>

// Isolate the contextual difficulty check from scrypt, networking and index writes.
static void HeaderDifficultyDGW(benchmark::Bench& bench)
{
    Consensus::Params params{};
    params.powLimit = uint256S("00000fffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
    params.nPowTargetSpacing = 60;
    params.nPowKGWHeight = params.nPowDGWHeight = 250000;

    // A synthetic window of 24 blocks at one-minute intervals.
    std::array<CBlockIndex, 24> blocks;
    for (size_t i = 0; i < blocks.size(); ++i) {
        blocks[i].pprev = i ? &blocks[i - 1] : nullptr;
        blocks[i].nHeight = params.nPowDGWHeight - 24 + static_cast<int>(i);
        blocks[i].nTime = 1700000000 + i * params.nPowTargetSpacing;
        blocks[i].nBits = 0x1c1a3f7b;
    }
    CBlockHeader next;
    next.nTime = blocks.back().nTime + params.nPowTargetSpacing;
    bench.run([&] {
        bench.doNotOptimizeAway(GetNextWorkRequired(&blocks.back(), &next, params));
    });
}

BENCHMARK(HeaderDifficultyDGW);
