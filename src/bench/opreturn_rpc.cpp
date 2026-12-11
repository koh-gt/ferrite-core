// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The time of the OP_RETURN index's rpc calls (src/rpc/opreturn.h), each answer built and written as the rpc server
// writes it. getopreturninfo is measured at its worst: an index whose coverage has the most ranges it can hold, so
// that its snapshot has the most gaps (about 10,000, of which the answer lists 100), and a full list of unconfirmed
// outputs. Its target is 1 ms. The memory of the answers is checked by the unit tests (opreturn_rpc_tests), not here.
// Run with: bench_ferrite -filter=OpReturnRpc.*

#include <bench/bench.h>
#include <interfaces/opreturn.h>
#include <opreturn/coverage.h>
#include <rpc/opreturn.h>
#include <test/util/opreturn.h>
#include <tinyformat.h>
#include <uint256.h>
#include <univalue.h>

#include <cassert>
#include <string>
#include <vector>

namespace {

//! A fake index with the most coverage ranges, every second height covered, and a full list of unconfirmed outputs.
void FillWorstInfo(opreturn::test::FakeRecord& record)
{
    std::vector<opreturn::HeightRange> coverage;
    for (int32_t i = 0; i < int32_t(opreturn::MAX_COVERAGE_RANGES); ++i) coverage.push_back({2 * i + 1, 2 * i + 1});
    record.Show(coverage);
    record.SetMempool(true);
    for (size_t i = 0; i < opreturn::MEMPOOL_MAX_TXS; ++i) {
        opreturn::MempoolEntry entry;
        entry.tx.txid = uint256S(strprintf("%064x", i + 1));
        entry.tx.n_rows = 1;
        entry.first_seen = 1;
        opreturn::MempoolOutput output;
        output.script_prefix = opreturn::test::MakeScript(40, 'x');
        output.script_size = 40;
        output.data_size = 38;
        entry.outputs.push_back(output);
        record.PutUnconfirmed(entry);
    }
    record.PublishMempool();
}

void OpReturnRpcInfo(benchmark::Bench& bench)
{
    opreturn::test::FakeRecord record;
    FillWorstInfo(record);
    bench.run([&] {
        const std::string answer = opreturn::rpc::InfoAnswer(record).write();
        assert(answer.size() < 100000);
    });
}

} // namespace

BENCHMARK(OpReturnRpcInfo);
