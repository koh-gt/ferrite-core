// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The time of the OP_RETURN index's rpc calls (src/rpc/opreturn.h), each answer built and written as the rpc server
// writes it. getopreturninfo is measured at its worst: an index whose coverage has the most ranges it can hold, so
// that its snapshot has the most gaps (about 10,000, of which the answer lists 100), and a full list of unconfirmed
// outputs; its target is 1 ms. listopreturns is measured over an index of 100,000 messages of 40 bytes, pages of 100
// and 1,000 rows in either order at verbosity 1 (targets 10 ms and 50 ms), and over the largest pages: ten outputs of
// 100,000 bytes at verbosity 1, and one output of 998,000 bytes at verbosity 2. The index is the tests' fake, which
// keeps its rows in memory, so these are the call's own costs and the fake's lookups, not the disk's; the rows stand
// in the block of the test chain's genesis, so that the call's checks against the active chain pass. The memory of
// the answers is checked by the unit tests (opreturn_rpc_tests), not here.
// Run with: bench_ferrite -filter=OpReturnRpc.*

#include <bench/bench.h>
#include <chain.h>
#include <interfaces/opreturn.h>
#include <opreturn/coverage.h>
#include <opreturn/format.h>
#include <rpc/opreturn.h>
#include <test/util/opreturn.h>
#include <test/util/setup_common.h>
#include <tinyformat.h>
#include <uint256.h>
#include <univalue.h>
#include <validation.h>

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

//! A node with only its genesis block, and a fake index whose rows all stand in that block.
class IndexAtGenesis
{
public:
    TestingSetup setup{CBaseChainParams::REGTEST, {"-nodebuglogfile", "-nodebug"}};
    opreturn::test::FakeRecord record;

    //! `rows` outputs whose scripts are `script`, each of a transaction of its own paid by a key-hash coin.
    IndexAtGenesis(uint32_t rows, const std::vector<unsigned char>& script)
    {
        const CBlockIndex* genesis = WITH_LOCK(cs_main, return ::ChainActive().Genesis());
        record.SetBlock(0, genesis->GetBlockHash(), genesis->nTime);
        for (uint32_t n = 0; n < rows; ++n) {
            opreturn::TxBrief tx;
            tx.txid = uint256S(strprintf("%064x", n + 1));
            tx.n_in = 1;
            tx.n_out = 2;
            tx.n_rows = 1;
            tx.vsize = 150;
            tx.fee = 1500;
            tx.paid_by_kind = opreturn::PaidByKind::SCRIPT;
            tx.paid_by = CScript() << OP_DUP << OP_HASH160 << std::vector<unsigned char>(20, 0x42) << OP_EQUALVERIFY << OP_CHECKSIG;
            record.AddRow({0, n}, script, tx);
        }
        record.Show({{0, 0}});
    }
};

//! One page of listopreturns, written as the rpc server writes it.
void ListPage(benchmark::Bench& bench, IndexAtGenesis& index, const std::string& order, int count, int verbosity, size_t rows)
{
    UniValue params(UniValue::VARR);
    params.push_back(order);
    params.push_back("");
    params.push_back(count);
    params.push_back(NullUniValue);
    params.push_back(NullUniValue);
    params.push_back(verbosity);
    bench.run([&] {
        const UniValue answer = opreturn::rpc::ListAnswer(index.record, params);
        assert(answer["rows"].size() == rows);
        const std::string written = answer.write();
        assert(!written.empty());
    });
}

void OpReturnRpcList(benchmark::Bench& bench)
{
    IndexAtGenesis index(100000, opreturn::test::MakeScript(40, 'm'));
    for (const char* order : {"asc", "desc"}) {
        for (const int count : {100, 1000}) {
            ListPage(bench.name(strprintf("listopreturns %s, %d rows of 40 bytes", order, count)), index, order, count, 1, size_t(count));
        }
    }
}

void OpReturnRpcListLargest(benchmark::Bench& bench)
{
    {
        IndexAtGenesis index(64, opreturn::test::MakeScript(100000, 'b'));
        for (const char* order : {"asc", "desc"}) {
            ListPage(bench.name(strprintf("listopreturns %s, 10 rows of 100000 bytes", order)), index, order, 100, 1, 10);
        }
    }
    IndexAtGenesis index(1, opreturn::test::MakeScript(998000, 'h'));
    ListPage(bench.name("listopreturns asc, one row of 998000 bytes, verbosity 2"), index, "asc", 100, 2, 1);
}

} // namespace

BENCHMARK(OpReturnRpcInfo);
BENCHMARK(OpReturnRpcList);
BENCHMARK(OpReturnRpcListLargest);
