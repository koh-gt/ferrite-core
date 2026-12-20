// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The OP_RETURN record's speed: writing 100,000 rows, reading them newest first, and reading them in chain order
// while looking for a text in each, as a reader that filters rows does. A record of 2,000 blocks of 50 rows of 80
// bytes is written into a database of its own in a temporary data directory, through the same callback the node
// calls for a connected block; the reads then run with a warm cache. The rows are of two shapes: all in the
// coinbase (one transaction a block), and one to a transaction (50 transactions a block, each with an input and
// an output besides its row), where every row is its transaction's first and holds that transaction's details,
// which a scan reads with it. The figure of the write includes making the fixture each time (a node set up for
// tests, and the record's files opened and closed), so it is an upper bound of the record's own cost. The target
// for the reads is at least 1,000,000 rows a second. Run with: bench_ferrite -filter=OpReturn.*

#include <bench/bench.h>
#include <arith_uint256.h>
#include <chain.h>
#include <consensus/merkle.h>
#include <opreturn/record.h>
#include <primitives/block.h>
#include <test/util/opreturn.h>
#include <test/util/setup_common.h>
#include <validation.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int BLOCKS{2000};
constexpr int ROWS_PER_BLOCK{50};
constexpr size_t SCRIPT_SIZE{80};
//! Found in every 64th row.
const std::string NEEDLE{"needle"};

//! The number of rows that hold the needle.
size_t Needles()
{
    size_t needles = 0;
    for (int n = ROWS_PER_BLOCK; n < (BLOCKS + 1) * ROWS_PER_BLOCK; ++n) needles += n % 64 == 0;
    return needles;
}

//! A block whose coinbase holds the block's rows, for the record's callback only.
std::shared_ptr<const CBlock> RowsBlock(int number)
{
    CMutableTransaction coinbase;
    coinbase.vin.resize(1);
    coinbase.vin[0].scriptSig = CScript() << OP_0 << number;
    for (int i = 0; i < ROWS_PER_BLOCK; ++i) {
        std::vector<unsigned char> script = opreturn::test::MakeScript(SCRIPT_SIZE, -1, uint32_t(number * ROWS_PER_BLOCK + i));
        if ((number * ROWS_PER_BLOCK + i) % 64 == 0) std::copy(NEEDLE.begin(), NEEDLE.end(), script.end() - NEEDLE.size());
        coinbase.vout.emplace_back(0, CScript(script.begin(), script.end()));
    }
    auto block = std::make_shared<CBlock>();
    block->vtx.push_back(MakeTransactionRef(coinbase));
    block->hashMerkleRoot = BlockMerkleRoot(*block);
    return block;
}

//! A block of ROWS_PER_BLOCK transactions with one row each, besides an input and an output to an address, for the
//! record's callback only. The coins they spend are unknown to the node.
std::shared_ptr<const CBlock> TxRowsBlock(int number)
{
    auto block = std::make_shared<CBlock>();
    CMutableTransaction coinbase;
    coinbase.vin.resize(1);
    coinbase.vin[0].scriptSig = CScript() << OP_0 << number;
    coinbase.vout.emplace_back(0, CScript() << OP_TRUE);
    block->vtx.push_back(MakeTransactionRef(coinbase));
    for (int i = 0; i < ROWS_PER_BLOCK; ++i) {
        CMutableTransaction tx;
        tx.vin.resize(1);
        tx.vin[0].prevout = COutPoint(ArithToUint256(arith_uint256(uint64_t(number) * 1000 + i + 1)), 0);
        tx.vin[0].scriptSig = CScript() << std::vector<unsigned char>(72, 0x30) << std::vector<unsigned char>(33, 0x02);
        std::vector<unsigned char> script = opreturn::test::MakeScript(SCRIPT_SIZE, -1, uint32_t(number * ROWS_PER_BLOCK + i));
        if ((number * ROWS_PER_BLOCK + i) % 64 == 0) std::copy(NEEDLE.begin(), NEEDLE.end(), script.end() - NEEDLE.size());
        tx.vout.emplace_back(0, CScript(script.begin(), script.end()));
        tx.vout.emplace_back(1000, CScript() << OP_DUP << OP_HASH160 << std::vector<unsigned char>(20, 0x11) << OP_EQUALVERIFY << OP_CHECKSIG);
        block->vtx.push_back(MakeTransactionRef(tx));
    }
    block->hashMerkleRoot = BlockMerkleRoot(*block);
    return block;
}

//! Where a block's rows are.
enum class Shape { COINBASE, ONE_A_TRANSACTION };

//! A node, and a record that holds 100,000 rows on block index entries of its own.
class RecordWithRows
{
public:
    TestingSetup setup{CBaseChainParams::REGTEST, {"-nodebuglogfile", "-nodebug"}};
    std::vector<std::unique_ptr<CBlockIndex>> indexes;
    std::vector<std::unique_ptr<uint256>> hashes;
    std::shared_ptr<opreturn::Record> record;
    const Shape shape;

    explicit RecordWithRows(Shape shape_in = Shape::COINBASE) : shape{shape_in}
    {
        opreturn::Options options;
        options.record = true;
        record = std::make_shared<opreturn::Record>(GetDataDir() / "m1", options);
        record->load();
        record->start();
        Write();
        // The record looks up the coins of the transactions with rows after it wrote their blocks; the scans wait
        // until it has (it finds none), so that they do not run beside its writes.
        if (shape == Shape::ONE_A_TRANSACTION) {
            while (Pending()) std::this_thread::sleep_for(std::chrono::milliseconds{20});
        }
    }

    //! Whether a row still waits for its coins.
    bool Pending()
    {
        opreturn::RowRequest request;
        while (true) {
            const opreturn::RowBatch batch = record->readRows(request);
            assert(!batch.failed);
            for (const opreturn::RowView& row : batch.rows) {
                if (row.tx.paid_by_kind == opreturn::PaidByKind::PENDING) return true;
            }
            if (batch.end) return false;
            request.from = batch.next;
        }
    }

    //! Gives the record the blocks and waits until it has written them all.
    void Write()
    {
        const CBlockIndex* prev = WITH_LOCK(cs_main, return ::ChainActive().Tip());
        for (int i = 0; i < BLOCKS; ++i) {
            hashes.push_back(std::make_unique<uint256>(ArithToUint256(arith_uint256(uint64_t(i) + 1) << 128)));
            auto index = std::make_unique<CBlockIndex>();
            index->pprev = const_cast<CBlockIndex*>(prev);
            index->nHeight = prev->nHeight + 1;
            index->phashBlock = hashes.back().get();
            index->BuildSkip();
            prev = index.get();
            indexes.push_back(std::move(index));
            record->BlockConnected(shape == Shape::COINBASE ? RowsBlock(i + 1) : TxRowsBlock(i + 1), prev);
            // In bursts the record's queue takes whole.
            if (i % 200 == 199) WaitFor(prev->nHeight);
        }
        WaitFor(prev->nHeight);
    }

    void WaitFor(int32_t height)
    {
        while (record->getVisibility()->live_tip < height) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }

    ~RecordWithRows() { record->stop(); }
};

void OpReturnRecordWrite(benchmark::Bench& bench)
{
    bench.batch(BLOCKS * ROWS_PER_BLOCK).unit("row").epochs(1).epochIterations(1).run([&] {
        RecordWithRows record;
    });
}

//! A scan takes about 0.1 s: this many to an epoch, so that an epoch (about 5 s) is long enough to measure steadily.
constexpr int SCANS_AN_EPOCH{50};

void ScanNewestFirst(benchmark::Bench& bench, Shape shape)
{
    RecordWithRows record(shape);
    bench.batch(BLOCKS * ROWS_PER_BLOCK).unit("row").minEpochIterations(SCANS_AN_EPOCH).run([&] {
        opreturn::RowRequest request;
        request.from = opreturn::ROW_KEY_AFTER_ALL;
        request.older = true;
        size_t rows = 0;
        while (true) {
            const opreturn::RowBatch batch = record.record->readRows(request);
            assert(!batch.failed);
            rows += batch.rows.size();
            if (batch.end) break;
            request.from = batch.next;
        }
        assert(rows == size_t(BLOCKS * ROWS_PER_BLOCK));
    });
}

void ScanForwardText(benchmark::Bench& bench, Shape shape)
{
    RecordWithRows record(shape);
    bench.batch(BLOCKS * ROWS_PER_BLOCK).unit("row").minEpochIterations(SCANS_AN_EPOCH).run([&] {
        opreturn::RowRequest request;
        size_t found = 0;
        while (true) {
            const opreturn::RowBatch batch = record.record->readRows(request);
            assert(!batch.failed);
            for (const opreturn::RowView& row : batch.rows) {
                if (std::search(row.script_prefix.begin(), row.script_prefix.end(), NEEDLE.begin(), NEEDLE.end()) != row.script_prefix.end()) ++found;
            }
            if (batch.end) break;
            request.from = batch.next;
        }
        assert(found == Needles());
    });
}

void OpReturnScanNewestFirst(benchmark::Bench& bench) { ScanNewestFirst(bench, Shape::COINBASE); }
void OpReturnScanForwardText(benchmark::Bench& bench) { ScanForwardText(bench, Shape::COINBASE); }
void OpReturnScanNewestFirstTxRows(benchmark::Bench& bench) { ScanNewestFirst(bench, Shape::ONE_A_TRANSACTION); }
void OpReturnScanForwardTextTxRows(benchmark::Bench& bench) { ScanForwardText(bench, Shape::ONE_A_TRANSACTION); }

} // namespace

BENCHMARK(OpReturnRecordWrite);
BENCHMARK(OpReturnScanNewestFirst);
BENCHMARK(OpReturnScanForwardText);
BENCHMARK(OpReturnScanNewestFirstTxRows);
BENCHMARK(OpReturnScanForwardTextTxRows);
