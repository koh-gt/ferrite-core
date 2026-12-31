// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <opreturn/record.h>

#include <arith_uint256.h>
#include <chain.h>
#include <chainparams.h>
#include <consensus/merkle.h>
#include <consensus/validation.h>
#include <crypto/common.h>
#include <dbwrapper.h>
#include <interfaces/handler.h>
#include <key.h>
#include <miner.h>
#include <node/ui_interface.h>
#include <opreturn/format.h>
#include <opreturn/log.h>
#include <opreturn/names.h>
#include <opreturn/options.h>
#include <opreturn/script.h>
#include <pow.h>
#include <shutdown.h>
#include <script/interpreter.h>
#include <streams.h>
#include <test/data/opreturn_mweb_blocks.json.h>
#include <test/util/opreturn.h>
#include <test/util/setup_common.h>
#include <test/util/validation.h>
#include <undo.h>
#include <univalue.h>
#include <util/strencodings.h>
#include <validation.h>
#include <validationinterface.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <future>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace opreturn;
using opreturn::test::LogLines;
using opreturn::test::MakeScript;
using opreturn::test::OneDataPush;

namespace {

using Ms = std::chrono::milliseconds;
using Clock = std::chrono::steady_clock;
constexpr uint32_t NO_N{std::numeric_limits<uint32_t>::max()};
//! A budget for readTransaction that reads every spent coin's script.
constexpr size_t ALL_SPENT{std::numeric_limits<size_t>::max()};

template <typename F>
bool WaitUntil(F condition, Ms timeout = Ms{20000})
{
    const auto end = Clock::now() + timeout;
    while (!condition()) {
        if (Clock::now() > end) return false;
        std::this_thread::sleep_for(Ms{1});
    }
    return true;
}

CScript OpReturn(const std::string& text)
{
    const std::vector<unsigned char> script = OneDataPush(MakeUCharSpan(text));
    return CScript(script.begin(), script.end());
}

CScript Script(const std::vector<unsigned char>& bytes) { return CScript(bytes.begin(), bytes.end()); }

//! An output the test's key can spend.
struct TestCoin {
    COutPoint outpoint;
    CAmount value{0};
};

//! Problems found on another thread, reported by the test's own thread.
class Problems
{
    Mutex m_mutex;
    std::vector<std::string> m_list GUARDED_BY(m_mutex);

public:
    void Add(const std::string& problem)
    {
        LOCK(m_mutex);
        if (m_list.size() < 20) m_list.push_back(problem);
    }
    std::vector<std::string> List()
    {
        LOCK(m_mutex);
        return m_list;
    }
};

//! Stops the record a variable holds when the guard goes: declared after what a case's hooks use, it ends the
//! record's worker before those go, also when the case ends early.
class StopAtEnd
{
    std::shared_ptr<opreturn::Record>& m_record;

public:
    explicit StopAtEnd(std::shared_ptr<opreturn::Record>& record) : m_record(record) {}
    ~StopAtEnd()
    {
        if (m_record) m_record->stop();
    }
};

//! Holds the queue of validation callbacks: no callback queued after it is delivered until Release().
class QueueHold
{
    static std::atomic<bool> s_held;
    std::promise<void> m_release;
    bool m_released{false};

public:
    //! Whether a hold keeps callbacks back now.
    static bool Held() { return s_held; }
    QueueHold()
    {
        std::promise<void> held;
        std::future<void> is_held = held.get_future();
        std::shared_future<void> release = m_release.get_future().share();
        CallFunctionInValidationInterfaceQueue([release, held = std::make_shared<std::promise<void>>(std::move(held))]() {
            held->set_value();
            release.wait();
        });
        is_held.wait();
        s_held = true;
    }
    void Release()
    {
        if (!m_released) m_release.set_value();
        m_released = true;
        s_held = false;
    }
    ~QueueHold() { Release(); }
};
std::atomic<bool> QueueHold::s_held{false};

struct RecordSetup : public TestChain100Setup {
    CScript m_script;
    std::vector<TestCoin> m_coins;
    Mutex m_blocks_mutex;
    std::map<uint256, std::shared_ptr<const CBlock>> m_blocks GUARDED_BY(m_blocks_mutex);
    fs::path m_path;
    unsigned int m_salt{0};
    //! Block index entries made by the test, which are in no block index; freed after the records.
    std::vector<std::unique_ptr<CBlockIndex>> m_fake;
    std::vector<std::unique_ptr<uint256>> m_fake_hashes;
    //! Whether the records the fixture makes read older blocks. Off unless a case turns it on, so that the cases of
    //! the live path see exactly the batches and heights their blocks make; the cases of the backfill turn it on.
    std::atomic<bool> m_backfill{false};
    //! Every record a case made through Make or Own.
    std::vector<std::weak_ptr<Record>> m_records;

    RecordSetup()
    {
        m_script = CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG;
        // Forty more blocks, so that the coinbases of the first forty are spendable from the next block on.
        for (int i = 0; i < 40; ++i) m_coinbase_txns.push_back(CreateAndProcessBlock({}, m_script).vtx[0]);
        for (size_t i = 0; i < 40; ++i) {
            m_coins.push_back({COutPoint(m_coinbase_txns[i]->GetHash(), 0), m_coinbase_txns[i]->vout[0].nValue});
        }
        m_path = GetDataDir() / "record";
        LOCK2(cs_main, m_blocks_mutex);
        for (const CBlockIndex* index = ::ChainActive().Genesis(); index; index = ::ChainActive().Next(index)) {
            auto block = std::make_shared<CBlock>();
            BOOST_REQUIRE(ReadBlockFromDisk(*block, index, Params().GetConsensus()));
            m_blocks[index->GetBlockHash()] = block;
        }
    }

    TestCoin Take()
    {
        BOOST_REQUIRE(!m_coins.empty());
        const TestCoin coin = m_coins.front();
        m_coins.erase(m_coins.begin());
        return coin;
    }

    //! A transaction spending coins of the test's key; `padding` bytes of pushes go before each signature.
    CMutableTransaction Spend(const std::vector<TestCoin>& coins, const std::vector<CTxOut>& outputs, size_t padding = 0)
    {
        CMutableTransaction tx;
        for (const TestCoin& coin : coins) tx.vin.emplace_back(coin.outpoint);
        tx.vout = outputs;
        for (size_t i = 0; i < coins.size(); ++i) {
            const uint256 hash = SignatureHash(m_script, tx, uint32_t(i), SIGHASH_ALL, coins[i].value, SigVersion::BASE);
            std::vector<unsigned char> signature;
            BOOST_REQUIRE(coinbaseKey.Sign(hash, signature));
            signature.push_back(uint8_t(SIGHASH_ALL));
            CScript script_sig;
            // Pushes of 500 bytes, then the signature: the script is evaluated as pushes, and the key's check only
            // looks at the top of the stack.
            while (padding > 0) {
                const size_t size = std::min<size_t>(500, padding - 3);
                script_sig << std::vector<unsigned char>(size, 0x55);
                padding -= std::min(padding, size + 3);
            }
            script_sig << signature;
            tx.vin[i].scriptSig = script_sig;
        }
        return tx;
    }

    //! A transaction spending one coin, with OP_RETURN outputs and its change to the test's key.
    CMutableTransaction Message(const std::vector<CScript>& scripts, CAmount value = 0)
    {
        const TestCoin coin = Take();
        std::vector<CTxOut> outputs;
        for (const CScript& script : scripts) outputs.emplace_back(value, script);
        outputs.emplace_back(coin.value - 1000 - value * CAmount(scripts.size()), m_script);
        return Spend({coin}, outputs);
    }

    //! A block on `prev`, at the time given, or at a time a little after prev's when it is 0.
    std::shared_ptr<CBlock> MakeBlock(const CBlockIndex* prev, const std::vector<CMutableTransaction>& txs,
                                      const std::vector<CTxOut>& coinbase_outputs = {}, uint32_t time = 0)
    {
        // Built from an empty pool, so that the coinbase claims no fee of transactions it does not hold.
        CTxMemPool empty_pool;
        std::unique_ptr<CBlockTemplate> block_template = BlockAssembler(empty_pool, Params()).CreateNewBlock(m_script);
        auto block = std::make_shared<CBlock>(block_template->block);
        block->hashPrevBlock = prev->GetBlockHash();
        const uint32_t step = 1 + (m_salt++ % 3);
        block->nTime = time ? time : prev->nTime + step;
        block->vtx.resize(1);
        for (const CMutableTransaction& tx : txs) block->vtx.push_back(MakeTransactionRef(tx));
        unsigned int extra_nonce = m_salt;
        IncrementExtraNonce(block.get(), prev, extra_nonce);
        // The witness commitment for these transactions, last; the coinbase's other outputs go before it, which
        // leaves the commitment as it is (it does not cover the coinbase).
        CMutableTransaction coinbase(*block->vtx[0]);
        const int commitment = GetWitnessCommitmentIndex(*block);
        BOOST_REQUIRE(commitment != NO_WITNESS_COMMITMENT);
        coinbase.vout.erase(coinbase.vout.begin() + commitment);
        block->vtx[0] = MakeTransactionRef(coinbase);
        GenerateCoinbaseCommitment(*block, prev, Params().GetConsensus());
        coinbase = CMutableTransaction(*block->vtx[0]);
        coinbase.vout.insert(coinbase.vout.end() - 1, coinbase_outputs.begin(), coinbase_outputs.end());
        block->vtx[0] = MakeTransactionRef(coinbase);
        block->hashMerkleRoot = BlockMerkleRoot(*block);
        while (!CheckProofOfWork(block->GetPoWHash(), block->nBits, Params().GetConsensus())) ++block->nNonce;
        LOCK(m_blocks_mutex);
        m_blocks[block->GetHash()] = block;
        return block;
    }

    const CBlockIndex* Process(const std::shared_ptr<CBlock>& block)
    {
        bool fresh = false;
        BOOST_REQUIRE(m_node.chainman->ProcessNewBlock(Params(), block, /*fForceProcessing=*/true, /* min_pow_checked= */ true, &fresh));
        return WITH_LOCK(cs_main, return LookupBlockIndex(block->GetHash()));
    }

    const CBlockIndex* Tip() { return WITH_LOCK(cs_main, return ::ChainActive().Tip()); }

    //! A block on the active tip, which becomes the tip.
    const CBlockIndex* Mine(const std::vector<CMutableTransaction>& txs = {}, const std::vector<CTxOut>& coinbase_outputs = {})
    {
        const CBlockIndex* index = Process(MakeBlock(Tip(), txs, coinbase_outputs));
        BOOST_REQUIRE(index == Tip());
        return index;
    }

    //! The node leaves the block's branch; its callbacks have been delivered when this returns.
    void Invalidate(const CBlockIndex* index)
    {
        BlockValidationState state;
        BOOST_REQUIRE(InvalidateBlock(state, Params(), const_cast<CBlockIndex*>(index)));
        SyncWithValidationInterfaceQueue();
    }

    void Reconsider(const CBlockIndex* index)
    {
        {
            LOCK(cs_main);
            ResetBlockFailureFlags(const_cast<CBlockIndex*>(index));
        }
        BlockValidationState state;
        BOOST_REQUIRE(ActivateBestChain(state, Params()));
        SyncWithValidationInterfaceQueue();
    }

    Options RecordOptions(bool reindex = false) const
    {
        Options options;
        options.record = true;
        options.reindex = reindex;
        options.explicit_options = EXPLICIT_RECORD;
        return options;
    }

    std::shared_ptr<Record> Make(RecordTestHooks hooks = {}, bool reindex = false)
    {
        if (!hooks.backfill_gate) hooks.backfill_gate = [this](int32_t) { return m_backfill.load(); };
        // The cases tell a record of the node's initial download by notifications (NotifyBlockTip) only: the node of
        // the tests has left it, and the worker's own look would end what a case began.
        if (!hooks.initial_download) hooks.initial_download = [] { return true; };
        return Own(std::make_shared<Record>(m_path, RecordOptions(reindex), std::move(hooks)));
    }

    //! Notes a record the case made, so that the fixture stops it before its own members go, if it still runs: a
    //! case that ends early (a failed BOOST_REQUIRE, an exception) is reported as failed and leaves no worker reading
    //! the fixture. The note does not keep the record alive (a case may let go of one without stop()).
    //!
    //! The callbacks of the blocks connected so far are delivered first, unless a case holds them back: a record that
    //! is loaded while they wait gets them, and then holds blocks that a case expects it to read from disk or to miss.
    std::shared_ptr<Record> Own(std::shared_ptr<Record> record)
    {
        if (!QueueHold::Held()) SyncWithValidationInterfaceQueue();
        m_records.push_back(record);
        return record;
    }

    std::shared_ptr<Record> Start(RecordTestHooks hooks = {}, bool reindex = false)
    {
        std::shared_ptr<Record> record = Make(std::move(hooks), reindex);
        record->load();
        record->start();
        return record;
    }

    //! Writes `bytes` over the start of a block's undo data and returns what was there.
    static std::string UndoBytes(const CBlockIndex* index, const std::string& bytes)
    {
        std::string path;
        {
            LOCK(cs_main);
            BOOST_REQUIRE(index->nStatus & BLOCK_HAVE_UNDO);
            path = GetBlockPosFilename(FlatFilePos(index->nFile, 0)).string();
        }
        path.replace(path.rfind("blk"), 3, "rev");
        std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
        BOOST_REQUIRE(file.good());
        std::string kept(bytes.size(), '\0');
        file.seekg(index->nUndoPos);
        file.read(&kept[0], kept.size());
        file.seekp(index->nUndoPos);
        file.write(bytes.data(), bytes.size());
        return kept;
    }

    //! Waits until the worker of a record made with this hold has gone round `rounds` whole times from where it is,
    //! so that what it would do in those rounds is done (or found not to happen) when this returns.
    static void Rounds(WorkerHold& hold, int rounds = 3)
    {
        BOOST_REQUIRE(hold.WaitUntilPasses(hold.Passes() + rounds + 1, Ms{20000}));
    }

    //! Starts a loaded record in a node that is in its initial download. start() asks the node, which here has left
    //! it, and the notification that says otherwise comes after: the worker does no work in between.
    void StartInDownload(Record& record, WorkerHold& hold)
    {
        hold.Close();
        record.start();
        uiInterface.NotifyBlockTip(SynchronizationState::INIT_DOWNLOAD, Tip());
        BOOST_REQUIRE(record.getStatus().initial_download);
        hold.Open();
    }

    //! Waits until the record's tip block is `tip` (the node's tip when none is given).
    void Catch(Record& record, const CBlockIndex* tip = nullptr)
    {
        if (!tip) tip = Tip();
        SyncWithValidationInterfaceQueue();
        const uint256 hash = tip->GetBlockHash();
        BOOST_REQUIRE_MESSAGE(WaitUntil([&] { return record.getVisibility()->live_tip_hash == hash; }),
                              "the record did not reach height " << tip->nHeight << ": state " << int(record.getStatus().state)
                              << " reason " << int(record.getStatus().reason) << " tip " << record.getVisibility()->live_tip);
    }

    //! A block index entry that is in no block index, on `prev`.
    const CBlockIndex* Fake(const CBlockIndex* prev, const uint256& hash)
    {
        m_fake_hashes.push_back(std::make_unique<uint256>(hash));
        auto index = std::make_unique<CBlockIndex>();
        index->pprev = const_cast<CBlockIndex*>(prev);
        index->nHeight = prev->nHeight + 1;
        index->phashBlock = m_fake_hashes.back().get();
        index->BuildSkip();
        m_fake.push_back(std::move(index));
        return m_fake.back().get();
    }

    //! The rows a block has: every output whose script begins with OP_RETURN, except the witness commitment.
    std::vector<std::pair<uint32_t, uint32_t>> Expected(const CBlock& block)
    {
        std::vector<std::pair<uint32_t, uint32_t>> rows;
        const int commitment = GetWitnessCommitmentIndex(block);
        for (size_t pos = 0; pos < block.vtx.size(); ++pos) {
            for (size_t i = 0; i < block.vtx[pos]->vout.size(); ++i) {
                const CScript& script = block.vtx[pos]->vout[i].scriptPubKey;
                if (pos == 0 && int(i) == commitment) continue;
                if (!script.empty() && script[0] == OP_RETURN) rows.emplace_back(uint32_t(pos), uint32_t(i));
            }
        }
        return rows;
    }

    //! Checks that every visible height holds exactly the rows of the block that is the ancestor of `tip` there.
    void CheckHolds(Record& record, const VisibilityRef& v, const CBlockIndex* tip, Problems& problems)
    {
        for (const HeightRange& range : *v->coverage) {
            for (int32_t h = std::max({range.lo, v->floor, 0}); h <= std::min(range.hi, v->live_tip); ++h) {
                const CBlockIndex* index = tip ? tip->GetAncestor(h) : nullptr;
                if (!index) {
                    problems.Add(strprintf("height %d is covered above the tip", h));
                    continue;
                }
                std::shared_ptr<const CBlock> block;
                {
                    LOCK(m_blocks_mutex);
                    const auto it = m_blocks.find(index->GetBlockHash());
                    if (it != m_blocks.end()) block = it->second;
                }
                const std::vector<std::pair<uint32_t, uint32_t>> expected = block ? Expected(*block) : std::vector<std::pair<uint32_t, uint32_t>>{};
                RowRequest request;
                request.from = {h - 1, NO_N};
                request.heights = {h, h};
                request.max_rows = 1 << 20;
                request.max_bytes = std::numeric_limits<size_t>::max();
                request.visibility = v;
                const RowBatch batch = record.readRows(request);
                if (batch.failed) problems.Add(strprintf("height %d could not be read", h));
                if (batch.rows.size() != expected.size()) {
                    problems.Add(strprintf("height %d holds %d rows, its block %d", h, batch.rows.size(), expected.size()));
                    continue;
                }
                for (size_t i = 0; i < expected.size(); ++i) {
                    const RowView& row = batch.rows[i];
                    const CTransaction& tx = *block->vtx[expected[i].first];
                    const CScript& script = tx.vout[expected[i].second].scriptPubKey;
                    if (row.txpos != expected[i].first || row.vout != expected[i].second || row.tx.txid != tx.GetHash() ||
                        row.script_size != script.size() ||
                        !std::equal(row.script_prefix.begin(), row.script_prefix.end(), script.begin())) {
                        problems.Add(strprintf("row %d of height %d is not its block's", i, h));
                    }
                }
            }
        }
    }

    ~RecordSetup()
    {
        // The records were stopped by the cases, unless a case ended early; the entries they pointed to go last.
        for (const std::weak_ptr<Record>& weak : m_records) {
            if (const std::shared_ptr<Record> record = weak.lock()) record->stop();
        }
        m_records.clear();
        SyncWithValidationInterfaceQueue();
    }
};

std::vector<RowView> AllRows(Record& record, bool older, size_t max_rows = 1 << 20, VisibilityRef v = nullptr)
{
    RowRequest request;
    request.from = older ? ROW_KEY_AFTER_ALL : ROW_KEY_BEFORE_ALL;
    request.older = older;
    request.max_rows = max_rows;
    request.max_bytes = std::numeric_limits<size_t>::max();
    request.visibility = v;
    const RowBatch batch = record.readRows(request);
    BOOST_CHECK(!batch.failed);
    return batch.rows;
}

std::vector<RowView> RowsAt(Record& record, int32_t height)
{
    RowRequest request;
    request.from = {height - 1, NO_N};
    request.heights = {height, height};
    request.max_rows = 1 << 20;
    request.max_bytes = std::numeric_limits<size_t>::max();
    const RowBatch batch = record.readRows(request);
    BOOST_CHECK(!batch.failed);
    return batch.rows;
}

//! The keys of a database the record has closed, as their first bytes and heights where they have one.
std::vector<std::vector<unsigned char>> Keys(const fs::path& path)
{
    std::vector<std::vector<unsigned char>> keys;
    CDBWrapper db(path, 1 << 20, false, false, true);
    std::unique_ptr<CDBIterator> it(db.NewIterator());
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
        struct Raw {
            std::vector<unsigned char> bytes;
            void Unserialize(CDataStream& s)
            {
                bytes.resize(s.size());
                if (!bytes.empty()) s.read((char*)bytes.data(), bytes.size());
            }
        } key;
        BOOST_REQUIRE(it->GetKey(key));
        keys.push_back(key.bytes);
    }
    return keys;
}

size_t CountPrefix(const std::vector<std::vector<unsigned char>>& keys, uint8_t prefix_byte)
{
    return size_t(std::count_if(keys.begin(), keys.end(), [&](const std::vector<unsigned char>& k) { return !k.empty() && k[0] == prefix_byte; }));
}

//! Waits until no record holds the database at `path` open: a record that ends on its worker closes it there.
bool WaitUntilClosed(const fs::path& path)
{
    return WaitUntil([&] {
        try {
            CDBWrapper db(path, 1 << 20, false, false, true);
            return true;
        } catch (const dbwrapper_error&) {
            return false;
        }
    });
}

//! A scriptSig of exactly `size` bytes that pushes data and then `signature`.
CScript ScriptSigOfSize(size_t size, const std::vector<unsigned char>& signature)
{
    CScript tail;
    tail << signature;
    BOOST_REQUIRE(size >= tail.size());
    const size_t padding = size - tail.size();
    CScript script;
    while (script.size() + 503 <= padding) script << std::vector<unsigned char>(500, 0x55);
    const size_t left = padding - script.size();
    if (left >= 259) {
        script << std::vector<unsigned char>(left - 3, 0x55);
    } else if (left >= 79) {
        script << std::vector<unsigned char>(std::min<size_t>(left - 2, 255), 0x55);
    } else if (left >= 2) {
        script << std::vector<unsigned char>(std::min<size_t>(left - 1, 75), 0x55);
    }
    while (script.size() < padding) script << OP_0;
    script.insert(script.end(), tail.begin(), tail.end());
    BOOST_REQUIRE_EQUAL(script.size(), size);
    return script;
}

//! A block of one transaction that spends nothing real, for the record's callbacks only.
std::shared_ptr<const CBlock> LooseBlock(const std::vector<CTxOut>& outputs, const CScript& script_sig = CScript() << OP_1)
{
    CMutableTransaction coinbase;
    coinbase.vin.resize(1);
    coinbase.vin[0].scriptSig = CScript() << OP_0 << OP_0;
    coinbase.vout.emplace_back(0, CScript() << OP_TRUE);
    CMutableTransaction tx;
    tx.vin.emplace_back(COutPoint(InsecureRand256(), 0), script_sig);
    tx.vout = outputs;
    auto block = std::make_shared<CBlock>();
    block->vtx.push_back(MakeTransactionRef(coinbase));
    block->vtx.push_back(MakeTransactionRef(tx));
    block->hashMerkleRoot = BlockMerkleRoot(*block);
    return block;
}

//! The contents of every file under a directory.
std::string FilesUnder(const fs::path& dir)
{
    std::string all;
    for (fs::recursive_directory_iterator it(dir), end; it != end; ++it) {
        if (!fs::is_regular_file(it->path())) continue;
        std::ifstream file(it->path().string(), std::ios::binary);
        all.append(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    return all;
}

//! The MWEB test vectors: blocks around MWEB's activation on regtest, their undo data and what they hold.
UniValue Vectors()
{
    UniValue vectors;
    BOOST_REQUIRE(vectors.read(std::string(json_tests::opreturn_mweb_blocks, json_tests::opreturn_mweb_blocks + sizeof(json_tests::opreturn_mweb_blocks))));
    BOOST_REQUIRE(vectors["blocks"].size() >= 5);
    return vectors;
}

std::shared_ptr<CBlock> VectorBlock(const UniValue& entry)
{
    auto block = std::make_shared<CBlock>();
    CDataStream stream(ParseHex(entry["hex"].get_str()), SER_NETWORK, PROTOCOL_VERSION);
    stream >> *block;
    BOOST_REQUIRE(stream.empty());
    BOOST_REQUIRE_EQUAL(block->GetHash().GetHex(), entry["hash"].get_str());
    return block;
}

CBlockUndo VectorUndo(const UniValue& entry)
{
    const std::vector<unsigned char> bytes = ParseHex(entry["undo"].get_str());
    CDataStream stream(bytes, SER_DISK, CLIENT_VERSION);
    CBlockUndo undo;
    UnserializeBlockUndo(undo, stream, bytes.size());
    return undo;
}

//! The whole script of row n of a block's rows.
CScript WholeScript(const BlockRows& rows, size_t n)
{
    const std::vector<unsigned char>& bytes = rows.long_scripts[n].empty() ? rows.rows[n].head : rows.long_scripts[n];
    return CScript(bytes.begin(), bytes.end());
}

//! A transaction record as the record stores it, rebuilt into the transaction it describes.
CMutableTransaction Rebuild(const TxRecord& stored, const BlockRows& rows)
{
    CDataStream stream(SER_DISK, CLIENT_VERSION);
    stream << stored;
    TxRecord record;
    stream >> Whole<TxRecord>(record);
    CMutableTransaction tx;
    tx.nVersion = record.version;
    tx.nLockTime = record.locktime;
    for (const TxInRecord& in : record.vin) tx.vin.emplace_back(in.prevout, in.script_sig, in.sequence);
    for (const TxOutRecord& o : record.vout) {
        tx.vout.emplace_back(o.out.nValue, o.kind == TxOutRecord::Kind::ROW ? WholeScript(rows, o.row_n) : o.out.scriptPubKey);
    }
    return tx;
}

//! A script of exactly `size` bytes (at least 3) that an empty scriptSig spends: a push of `salt`, pushes of 520 bytes,
//! then OP_1s, so that it leaves fewer than 1,000 items on the stack and a true one on top.
CScript SpendableScript(size_t size, uint8_t salt)
{
    std::vector<unsigned char> bytes{0x01, salt};
    while (size - bytes.size() > 523 + 1) {
        bytes.insert(bytes.end(), {OP_PUSHDATA2, 520 & 0xff, 520 >> 8});
        bytes.insert(bytes.end(), 520, salt);
    }
    while (bytes.size() < size) bytes.push_back(OP_1);
    return CScript(bytes.begin(), bytes.end());
}

struct RawKey {
    std::vector<unsigned char> bytes;
    void Unserialize(CDataStream& s)
    {
        bytes.resize(s.size());
        if (!bytes.empty()) s.read((char*)bytes.data(), bytes.size());
    }
};

//! The bytes of every key and value of a database the record has closed that belong to `height`, as the record's
//! logical bytes count them: its block entry, proof, rows, pieces, transaction records, spent scripts, pending mark,
//! and the locations of its transactions. Also the size of the largest value and the number of keys, by prefix.
struct HeightBytes {
    uint64_t total{0};
    std::map<uint8_t, size_t> keys;
    std::map<uint8_t, size_t> largest;
};

HeightBytes BytesAt(const fs::path& path, int32_t height)
{
    HeightBytes out;
    CDBWrapper db(path, 1 << 20, false, false, true);
    std::unique_ptr<CDBIterator> it(db.NewIterator());
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
        RawKey key;
        BOOST_REQUIRE(it->GetKey(key));
        const std::vector<unsigned char>& k = key.bytes;
        if (k.empty()) continue;
        bool at = false;
        if (k[0] == prefix::TXID) {
            TxLocation location;
            at = it->GetValue(location) && location.height == height;
        } else if (k.size() >= 5 && std::string("bpPrsti").find(char(k[0])) != std::string::npos) {
            at = ReadBE32(&k[1]) == uint32_t(height);
        }
        if (!at) continue;
        out.total += k.size() + it->GetValueSize();
        ++out.keys[k[0]];
        out.largest[k[0]] = std::max(out.largest[k[0]], size_t(it->GetValueSize()));
    }
    return out;
}

} // namespace

BOOST_FIXTURE_TEST_SUITE(opreturn_record_tests, RecordSetup)

BOOST_AUTO_TEST_CASE(rows_from_block)
{
    // Every OP_RETURN output is a row: empty, not push-only, value-burning, several in one transaction, and the
    // coinbase's own; the witness commitment is not, but an earlier output that looks like one is.
    const std::vector<unsigned char> look_alike = ParseHex("6a24aa21a9ed" + std::string(64, '1'));
    const CMutableTransaction many = Message({Script({OP_RETURN}), Script({OP_RETURN, OP_CHECKSIG, 0x05, 0x62}), OpReturn("hello"),
                                              CScript() << OP_RETURN << OP_1 << std::vector<unsigned char>{1, 2}});
    const TestCoin coin = Take();
    const CMutableTransaction burn = Spend({coin}, {CTxOut(5000, OpReturn("burn")), CTxOut(coin.value - 6000, m_script)});
    const CMutableTransaction none = Spend({Take()}, {CTxOut(1000, m_script)});
    const std::shared_ptr<CBlock> block = MakeBlock(Tip(), {none, many, burn}, {CTxOut(0, Script(look_alike)), CTxOut(0, OpReturn("coinbase"))});

    const std::shared_ptr<BlockRows> rows = ReadBlockRows(*block, block->GetHash());
    BOOST_REQUIRE(rows);
    const std::vector<std::pair<uint32_t, uint32_t>> expected = Expected(*block);
    BOOST_REQUIRE_EQUAL(rows->rows.size(), expected.size());
    BOOST_CHECK_EQUAL(expected.size(), 2U + 4U + 1U);
    for (size_t i = 0; i < expected.size(); ++i) {
        const Row& row = rows->rows[i];
        const CTxOut& out = block->vtx[expected[i].first]->vout[expected[i].second];
        BOOST_CHECK_EQUAL(row.txpos, expected[i].first);
        BOOST_CHECK_EQUAL(row.vout, expected[i].second);
        BOOST_CHECK_EQUAL(row.value, out.nValue);
        const ParsedScript parsed = ParseOpReturn(out.scriptPubKey, PARSE_FACTS);
        BOOST_CHECK_EQUAL(row.flags, parsed.flags);
        BOOST_CHECK_EQUAL(row.data_size, parsed.data_size);
        BOOST_CHECK(row.head == std::vector<unsigned char>(out.scriptPubKey.begin(), out.scriptPubKey.end()));
    }
    // The coinbase's look-alike and its message are rows; its last output, the commitment, is not.
    BOOST_CHECK_EQUAL(rows->rows[0].txpos, 0U);
    BOOST_CHECK(rows->rows[0].head == look_alike);
    BOOST_CHECK_EQUAL(GetWitnessCommitmentIndex(*block), int(block->vtx[0]->vout.size()) - 1);
    // A transaction's first row holds its brief, the others refer to it.
    BOOST_CHECK_EQUAL(rows->rows[2].first_delta, 0U);
    BOOST_CHECK_EQUAL(rows->rows[2].brief.n_rows, 4U);
    BOOST_CHECK_EQUAL(rows->rows[5].first_delta, 3U);
    BOOST_CHECK(rows->rows[2].brief.tx_flags & TX_MULTI_OPRETURN);
    BOOST_CHECK(rows->rows[0].brief.paid_by_kind == PaidByKind::COINBASE);
    BOOST_CHECK(rows->rows[2].brief.paid_by_kind == PaidByKind::PENDING);
    BOOST_CHECK_EQUAL(rows->rows[6].value, 5000);
    BOOST_CHECK(rows->pending);
    // The transaction without a row has no record; the proof proves exactly the transactions with rows.
    BOOST_REQUIRE_EQUAL(rows->txs.size(), 3U);
    BOOST_CHECK_EQUAL(rows->txs[0].first, 0U);
    BOOST_CHECK_EQUAL(rows->txs[1].first, 2U);
    BOOST_CHECK_EQUAL(rows->txs[2].first, 3U);
    std::vector<uint256> matched;
    std::vector<unsigned int> positions;
    CPartialMerkleTree proof = rows->proof;
    BOOST_CHECK(proof.ExtractMatches(matched, positions) == block->hashMerkleRoot);
    BOOST_CHECK(positions == std::vector<unsigned int>({0, 2, 3}));

    // Through the running record, in chain order.
    std::shared_ptr<Record> record = Start();
    const CBlockIndex* index = Process(block);
    Catch(*record, index);
    const std::vector<RowView> read = RowsAt(*record, index->nHeight);
    BOOST_REQUIRE_EQUAL(read.size(), expected.size());
    for (size_t i = 0; i < read.size(); ++i) {
        BOOST_CHECK_EQUAL(read[i].txpos, expected[i].first);
        BOOST_CHECK_EQUAL(read[i].vout, expected[i].second);
        BOOST_CHECK(read[i].tx.txid == block->vtx[expected[i].first]->GetHash());
        BOOST_CHECK(read[i].key == RowKey({index->nHeight, uint32_t(i)}));
    }
    record->stop();
}

//! Collects the record's notifications.
class Changes
{
    Mutex m_mutex;
    std::vector<RecordChange> m_list GUARDED_BY(m_mutex);
    std::unique_ptr<interfaces::Handler> m_handler;

public:
    explicit Changes(Record& record)
    {
        m_handler = record.handleChanged([this](const RecordChange& change) {
            LOCK(m_mutex);
            m_list.push_back(change);
        });
    }
    ~Changes() { m_handler->disconnect(); }
    std::vector<RecordChange> List()
    {
        LOCK(m_mutex);
        return m_list;
    }
    //! Whether every height from lo to hi was reported as `kind`, in one notification or in several.
    bool ReportedAll(RecordChange::Kind kind, int32_t lo, int32_t hi)
    {
        const std::vector<RecordChange> list = List();
        for (int32_t h = lo; h <= hi; ++h) {
            const bool reported = std::any_of(list.begin(), list.end(), [&](const RecordChange& change) {
                const HeightRange& range = kind == RecordChange::ROWS_ADDED ? change.added : kind == RecordChange::ROWS_REMOVED ? change.removed : change.updated;
                return (change.kinds & kind) && range.lo <= h && h <= range.hi;
            });
            if (!reported) return false;
        }
        return true;
    }
    //! The rows of the blocks the node connected, as the notifications counted them.
    uint32_t NewRows()
    {
        uint32_t rows = 0;
        for (const RecordChange& change : List()) rows += change.new_rows;
        return rows;
    }
    //! Whether the heights lo to hi were reported, together, as `kind`.
    bool Reported(RecordChange::Kind kind, int32_t lo, int32_t hi)
    {
        for (const RecordChange& change : List()) {
            const HeightRange& range = kind == RecordChange::ROWS_ADDED ? change.added : kind == RecordChange::ROWS_REMOVED ? change.removed : change.updated;
            if ((change.kinds & kind) && range.lo <= lo && hi <= range.hi) return true;
        }
        return false;
    }
};

//! A thread that reads all the time and reports what a reader must never see.
class Watcher
{
    std::atomic<bool> m_done{false};
    std::thread m_thread;

public:
    Problems problems;
    std::atomic<uint64_t> reads{0};

    explicit Watcher(Record& record)
    {
        m_thread = std::thread([this, &record] {
            while (!m_done) {
                const VisibilityRef v = record.getVisibility();
                for (const bool older : {false, true}) {
                    RowRequest request;
                    request.from = older ? ROW_KEY_AFTER_ALL : ROW_KEY_BEFORE_ALL;
                    request.older = older;
                    request.max_rows = 1000;
                    request.visibility = v;
                    const RowBatch batch = record.readRows(request);
                    if (batch.failed) problems.Add("a read failed");
                    for (const RowView& row : batch.rows) {
                        if (row.key.height > v->live_tip) problems.Add(strprintf("a row at height %d above the tip %d", row.key.height, v->live_tip));
                        if (!v->IsVisible(row.key.height)) problems.Add(strprintf("a row at height %d, which is not visible", row.key.height));
                        if (row.tx.n_rows == 0) problems.Add("a row without its brief");
                    }
                    ++reads;
                }
            }
        });
    }
    void Stop()
    {
        m_done = true;
        if (m_thread.joinable()) m_thread.join();
    }
    ~Watcher() { Stop(); }
};

BOOST_AUTO_TEST_CASE(live_connect_visible)
{
    std::shared_ptr<Record> record = Start();
    BOOST_CHECK(record->getStatus().state == State::BACKFILLING);
    {
        // A new record at a tip of 50: every height below is still to be read, nothing is visible.
        const VisibilityRef v = record->getVisibility();
        BOOST_CHECK_EQUAL(v->live_tip, 50);
        BOOST_CHECK(v->live_tip_hash == Tip()->GetBlockHash());
        BOOST_REQUIRE_EQUAL(v->gaps->size(), 1U);
        BOOST_CHECK(v->gaps->front() == GapRange({0, 50, GapReason::PENDING}));
        BOOST_CHECK(v->coverage->empty());
    }
    Watcher watcher(*record);
    for (int i = 0; i < 5; ++i) {
        const CBlockIndex* index = Mine({Message({OpReturn("one"), OpReturn("two")})});
        Catch(*record, index);
        // Readable as soon as the batch that wrote them is published.
        BOOST_CHECK_EQUAL(RowsAt(*record, index->nHeight).size(), 2U);
        BOOST_CHECK(record->getVisibility()->IsVisible(index->nHeight));
    }
    BOOST_CHECK(WaitUntil([&] { return watcher.reads > 10; }));
    watcher.Stop();
    for (const std::string& problem : watcher.problems.List()) BOOST_ERROR(problem);
    const VisibilityRef v = record->getVisibility();
    BOOST_CHECK(v->coverage->size() == 1 && v->coverage->front() == HeightRange({51, 55}));
    BOOST_CHECK_EQUAL(AllRows(*record, false).size(), 10U);
    const RecordStatus status = record->getStatus();
    BOOST_CHECK_EQUAL(status.live_tip, 55);
    BOOST_CHECK_EQUAL(status.rows, 10U);
    BOOST_CHECK_EQUAL(status.txs, 5U);
    BOOST_CHECK_EQUAL(status.oldest_visible, 51);
    BOOST_CHECK_EQUAL(status.oldest_visible_time, WITH_LOCK(cs_main, return ::ChainActive()[51]->GetBlockTime()));
    BOOST_CHECK_EQUAL(status.backfill_height, 50);
    record->stop();
    BOOST_CHECK(record->getStatus().state == State::STOPPED);
    // After stop() reads find nothing.
    BOOST_CHECK(AllRows(*record, false).empty());
    RowView row;
    BOOST_CHECK(record->readRow({51, 0}, row, nullptr) == ReadResult::NOT_FOUND);
}

BOOST_AUTO_TEST_CASE(reorg_disconnect_connect)
{
    std::shared_ptr<Record> record = Start();
    Changes changes(*record);
    const CMutableTransaction moved = Message({OpReturn("moved")});
    const CBlockIndex* first = Mine({moved});
    const CBlockIndex* second = Mine({Message({OpReturn("gone")})});
    Catch(*record);
    TxKey key;
    BOOST_CHECK(record->findTransaction(moved.GetHash(), key, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(key == TxKey({first->nHeight, 1}));

    // Both blocks leave the chain: their rows leave the record, and listeners are told.
    Invalidate(first);
    Catch(*record, first->pprev);
    BOOST_CHECK(RowsAt(*record, first->nHeight).empty());
    BOOST_CHECK(RowsAt(*record, second->nHeight).empty());
    BOOST_CHECK(record->findTransaction(moved.GetHash(), key, nullptr) == ReadResult::NOT_FOUND);
    BOOST_CHECK(WaitUntil([&] { return changes.ReportedAll(RecordChange::ROWS_REMOVED, first->nHeight, second->nHeight); }));
    BOOST_CHECK_EQUAL(record->getStatus().rows, 0U);

    // The moved transaction is mined one block later on the new branch: its location follows it.
    Mine();
    const CBlockIndex* again = Mine({moved});
    Catch(*record);
    BOOST_CHECK(record->findTransaction(moved.GetHash(), key, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(key == TxKey({again->nHeight, 1}));
    BOOST_CHECK_EQUAL(RowsAt(*record, again->nHeight).size(), 1U);
    BOOST_CHECK(RowsAt(*record, first->nHeight).empty());
    BOOST_CHECK(WaitUntil([&] { return changes.Reported(RecordChange::ROWS_ADDED, again->nHeight, again->nHeight); }));

    // Blocks disconnected and a block without rows connected at the same height, all in one queue: the totals
    // stay those of the rows stored.
    record->stop();
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    record = Start(hooks);
    const CBlockIndex* b1 = Mine({Message({OpReturn("b1")})});
    Mine({Message({OpReturn("b2")})});
    Catch(*record);
    hooks.hold->Close();
    BOOST_REQUIRE(hooks.hold->WaitUntilHeld(Ms{5000}));
    Invalidate(b1);
    Mine();
    SyncWithValidationInterfaceQueue();
    hooks.hold->Open();
    Catch(*record);
    const RecordStatus status = record->getStatus();
    record->stop();
    const std::vector<std::vector<unsigned char>> keys = Keys(m_path);
    BOOST_CHECK_EQUAL(status.rows, CountPrefix(keys, 'r'));
    BOOST_CHECK_EQUAL(status.txs, CountPrefix(keys, 't'));
    // A block's proof goes with its entry.
    BOOST_CHECK_EQUAL(CountPrefix(keys, 'p'), CountPrefix(keys, 'b'));
}

BOOST_AUTO_TEST_CASE(replace_rule)
{
    // Keys and values of one height, read from the closed database.
    const auto height_keys = [&](int32_t height) {
        std::map<std::vector<unsigned char>, std::vector<unsigned char>> found;
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        std::unique_ptr<CDBIterator> it(db.NewIterator());
        struct Raw {
            std::vector<unsigned char> bytes;
            void Unserialize(CDataStream& s)
            {
                bytes.resize(s.size());
                if (!bytes.empty()) s.read((char*)bytes.data(), bytes.size());
            }
        };
        for (it->SeekToFirst(); it->Valid(); it->Next()) {
            Raw key, value;
            BOOST_REQUIRE(it->GetKey(key) && it->GetValue(value));
            const uint8_t p = key.bytes[0];
            if ((p == 'b' || p == 'p' || p == 'r' || p == 's' || p == 't' || p == 'P') && key.bytes.size() >= 5) {
                const int32_t h = int32_t(ReadBE32(key.bytes.data() + 1));
                if (h == height) found[key.bytes] = value.bytes;
            }
        }
        return found;
    };
    const auto resolved = [&](Record& record, int32_t height) {
        return WaitUntil([&] {
            RowView row;
            return record.readRow({height, 0}, row, nullptr) == ReadResult::FOUND && row.tx.paid_by_kind != PaidByKind::PENDING;
        });
    };

    const CMutableTransaction long_tx = Message({Script(MakeScript(5000, 0x41)), OpReturn("a"), OpReturn("b")});
    std::shared_ptr<Record> record = Start();
    const CBlockIndex* a = Mine({long_tx});
    Catch(*record);
    BOOST_REQUIRE(resolved(*record, a->nHeight));
    record->stop();
    const auto keys_a = height_keys(a->nHeight);
    BOOST_CHECK_EQUAL(CountPrefix(Keys(m_path), 's'), 1U); // a script of 5,000 bytes lies in one piece

    // Another block at the same height, with one short row: nothing of the first block stays.
    record = Start();
    Invalidate(a);
    const CBlockIndex* b = Mine({Message({OpReturn("short")})});
    Catch(*record);
    BOOST_REQUIRE(resolved(*record, b->nHeight));
    BOOST_CHECK_EQUAL(RowsAt(*record, b->nHeight).size(), 1U);
    record->stop();
    const auto keys_b = height_keys(b->nHeight);
    BOOST_CHECK_EQUAL(keys_b.size(), 4U); // its block entry, proof, row and transaction record
    BOOST_CHECK_EQUAL(CountPrefix(Keys(m_path), 's'), 0U);
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        TxLocation location;
        BOOST_CHECK(!db.Read(TxidDbKey(long_tx.GetHash()), location));
    }

    // The first block again: the height holds exactly what it held the first time.
    record = Start();
    Reconsider(a);
    Mine();
    Catch(*record);
    BOOST_REQUIRE(resolved(*record, a->nHeight));
    record->stop();
    BOOST_CHECK(height_keys(a->nHeight) == keys_a);

    // A height that holds the rows of a block no longer covered (left from before a restart) is written with
    // another block, without a disconnection first: the old rows go too.
    record = Start();
    const CBlockIndex* c = Mine({Message({Script(MakeScript(5000, 0x46)), OpReturn("c1"), OpReturn("c2")})});
    Catch(*record);
    BOOST_REQUIRE(resolved(*record, c->nHeight));
    record->stop();
    BOOST_CHECK_EQUAL(height_keys(c->nHeight).size(), 7U); // block entry, proof, three rows, a piece, a record
    Invalidate(c);
    const CBlockIndex* d = Mine({Message({OpReturn("d")})});
    record = Start();
    BOOST_CHECK(!record->getVisibility()->IsVisible(c->nHeight));
    Invalidate(d);
    const CBlockIndex* e = Mine({Message({OpReturn("e")})});
    Catch(*record, e);
    BOOST_REQUIRE(resolved(*record, e->nHeight));
    BOOST_CHECK_EQUAL(RowsAt(*record, e->nHeight).size(), 1U);
    record->stop();
    BOOST_CHECK_EQUAL(height_keys(e->nHeight).size(), 4U);
}

BOOST_AUTO_TEST_CASE(tip_hash_follows_live_path)
{
    Problems problems;
    std::atomic<int> batches{0};
    Record* raw = nullptr;
    RecordTestHooks hooks;
    hooks.queue_bound = 5000;
    hooks.hold = std::make_shared<WorkerHold>();
    hooks.after_write = [&](const BatchInfo& info) {
        const VisibilityRef v = raw->getVisibility();
        if (!info.tip) return;
        ++batches;
        if (v->live_tip != info.tip->nHeight || v->live_tip_hash != info.tip->GetBlockHash()) problems.Add("the tip hash is not the tip block's");
        if (raw->getStatus().live_tip_hash != info.tip->GetBlockHash()) problems.Add("the status has another tip hash");
    };
    std::shared_ptr<Record> record = Make(hooks);
    raw = record.get();
    record->load();
    record->start();
    // Connected blocks with and without rows, a block left out of a full queue, and disconnected blocks.
    const CBlockIndex* a = Mine({Message({OpReturn("a")})});
    Catch(*record);
    BOOST_CHECK(record->getVisibility()->live_tip_hash == a->GetBlockHash());
    hooks.hold->Close();
    BOOST_REQUIRE(WaitUntil([&] { return hooks.hold->WaitUntilHeld(Ms{10}); }));
    const CBlockIndex* big = Mine({Message({Script(MakeScript(3000, 0x42))})});
    const CBlockIndex* left = Mine({Message({Script(MakeScript(3000, 0x43))})});
    SyncWithValidationInterfaceQueue();
    hooks.hold->Open();
    Catch(*record, left);
    // The second block did not fit in the queue: its height is not covered, the tip is its block.
    const VisibilityRef v = record->getVisibility();
    BOOST_CHECK(v->IsVisible(big->nHeight));
    BOOST_CHECK(!v->IsVisible(left->nHeight));
    BOOST_CHECK(v->live_tip_hash == left->GetBlockHash());
    Mine();
    Catch(*record);
    Invalidate(left);
    Catch(*record, big);
    BOOST_CHECK(record->getVisibility()->live_tip_hash == big->GetBlockHash());
    Invalidate(a);
    Catch(*record, a->pprev);
    BOOST_CHECK(record->getVisibility()->live_tip_hash == a->pprev->GetBlockHash());
    record->stop();
    BOOST_CHECK(batches > 4);
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
}

BOOST_AUTO_TEST_CASE(removals_counter)
{
    Problems problems;
    std::atomic<int> raised{0}, kept{0}, pending{0}, uncover_only{0};
    // A reader's read that the test holds (the close schedule at the end).
    std::atomic<bool> hold_next_read{false}, read_held{false}, release_read{false};
    Record* raw = nullptr;
    RecordTestHooks hooks;
    hooks.on_read = [&](uint8_t, bool worker) {
        if (worker || !hold_next_read.exchange(false)) return;
        read_held = true;
        while (!release_read) std::this_thread::sleep_for(Ms{1});
    };
    hooks.before_write = [&](const BatchInfo& info) {
        // Compared with the snapshot readers still see: the one published after the batch before.
        const uint64_t published = raw->getVisibility()->removals;
        const bool must_raise = info.erases || info.uncovers;
        // Raised before the batch reaches the database, by one.
        if (must_raise && (info.removals != published + 1 || raw->getRemovals() != info.removals)) problems.Add("not raised before the batch");
        if (!must_raise && info.removals != published) problems.Add("raised for a batch that removes nothing");
        if (info.kind == BatchInfo::Kind::PENDING && must_raise) problems.Add("filling in coins removed something");
        (must_raise ? raised : kept)++;
        if (info.uncovers && !info.erases) ++uncover_only;
        if (info.kind == BatchInfo::Kind::PENDING) ++pending;
    };
    hooks.after_write = [&](const BatchInfo& info) {
        if (raw->getVisibility()->removals != info.removals) problems.Add("the snapshot does not carry the counter");
    };
    std::shared_ptr<Record> record = Make(hooks);
    raw = record.get();
    record->load();
    record->start();
    const CBlockIndex* a = Mine({Message({OpReturn("a")})});
    Mine({Message({OpReturn("b")})});
    Catch(*record);
    BOOST_CHECK(WaitUntil([&] { return pending >= 2; }));
    // Opening the database counts as a removal: nothing a reader saw before it holds.
    const uint64_t before = record->getRemovals();
    BOOST_CHECK_EQUAL(before, 1U);
    // A disconnection erases rows and uncovers; replacing a covered height erases.
    Invalidate(a);
    Catch(*record, a->pprev);
    BOOST_CHECK(record->getRemovals() > before);
    Mine({Message({OpReturn("c")})});
    Catch(*record);
    // A block without rows disconnected: its batch erases nothing and only uncovers.
    const CBlockIndex* empty = Mine();
    Catch(*record);
    const uint64_t before_empty = record->getRemovals();
    Invalidate(empty);
    Catch(*record, empty->pprev);
    BOOST_CHECK(record->getRemovals() > before_empty);
    // Switched off and on: a snapshot from before does not match the counter afterwards.
    const VisibilityRef old = record->getVisibility();
    record->setRecordEnabled(false);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::OFF; }));
    BOOST_CHECK(record->getRemovals() > old->removals);
    record->setRecordEnabled(true);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::BACKFILLING; }));
    BOOST_CHECK(record->getRemovals() > old->removals + 1);

    // Closing the files: the counter rises before the database is taken away. Reader A is held in a read while the
    // record is switched off, so that the worker waits for it with the database already gone; reader B, which takes
    // the snapshot of before meanwhile, reads nothing, and its check of the counter must tell it so.
    BOOST_REQUIRE(WaitUntil([&] { return !AllRows(*record, false).empty(); }));
    hold_next_read = true;
    std::thread reader_a([&] {
        RowRequest request;
        request.max_rows = 10;
        record->readRows(request);
    });
    BOOST_REQUIRE(WaitUntil([&] { return read_held.load(); }));
    record->setRecordEnabled(false);
    bool window_seen = false;
    for (const auto end = std::chrono::steady_clock::now() + Ms{20000}; !window_seen && std::chrono::steady_clock::now() < end;) {
        const VisibilityRef v = record->getVisibility();
        RowRequest request;
        request.max_rows = 10;
        request.visibility = v;
        const RowBatch batch = record->readRows(request);
        if (!v->coverage->empty() && batch.rows.empty() && !batch.failed) {
            // The snapshot shows rows and the read found none: the database is gone.
            window_seen = true;
            BOOST_CHECK_MESSAGE(record->getRemovals() != v->removals, "reader B read nothing and its check passed");
        }
    }
    BOOST_CHECK(window_seen);
    release_read = true;
    reader_a.join();
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::OFF; }));
    record->stop();
    // Only counts that do not depend on how the worker joins queued blocks into batches: the two disconnections
    // above may be one batch or two, and the disconnection without rows is one; the first batch and those of the
    // blocks with rows, which are never joined, remove nothing.
    BOOST_CHECK(raised >= 2);
    BOOST_CHECK(uncover_only >= 1);
    BOOST_CHECK(kept >= 3);
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
}

BOOST_AUTO_TEST_CASE(invariant_after_every_batch)
{
    Problems problems;
    std::atomic<int> checked{0};
    Record* raw = nullptr;
    RecordTestHooks hooks;
    hooks.queue_bound = 3000;
    hooks.hold = std::make_shared<WorkerHold>();
    hooks.after_write = [&](const BatchInfo& info) {
        CheckHolds(*raw, raw->getVisibility(), info.tip, problems);
        ++checked;
    };
    const auto start = [&]() {
        std::shared_ptr<Record> record = Make(hooks);
        raw = record.get();
        record->load();
        record->start();
        CheckHolds(*record, record->getVisibility(), Tip(), problems);
        return record;
    };
    std::shared_ptr<Record> record = start();
    // Blocks with rows, then a reorganisation of one block and one of three.
    const CBlockIndex* a1 = Mine({Message({OpReturn("a1")})});
    const CBlockIndex* a2 = Mine({Message({OpReturn("a2"), OpReturn("a2b")})});
    Mine({Message({OpReturn("a3")})});
    Catch(*record);
    Invalidate(Tip());
    Mine({Message({OpReturn("b3")})});
    Mine({Message({OpReturn("b4")})});
    Catch(*record);
    Invalidate(a1);
    for (int i = 0; i < 5; ++i) Mine({Message({OpReturn(strprintf("c%d", i))})});
    Catch(*record);
    // Blocks left out of a full queue.
    hooks.hold->Close();
    BOOST_REQUIRE(WaitUntil([&] { return hooks.hold->WaitUntilHeld(Ms{10}); }));
    Mine({Message({Script(MakeScript(2500, 0x44))})});
    Mine({Message({Script(MakeScript(2500, 0x45))})});
    Mine({Message({OpReturn("d")})});
    SyncWithValidationInterfaceQueue();
    hooks.hold->Open();
    Catch(*record);
    record->stop();
    // Restarts: normal, after a reorganisation while stopped, and with the record's tip ahead of the node.
    record = start();
    Catch(*record);
    record->stop();
    Reconsider(a1);
    for (int i = 0; i < 6; ++i) Mine({Message({OpReturn(strprintf("e%d", i))})});
    record = start();
    Mine({Message({OpReturn("f")})});
    Catch(*record);
    record->stop();
    Invalidate(Tip()->pprev);
    record = start();
    Mine({Message({OpReturn("g")})});
    Catch(*record);
    record->stop();
    BOOST_CHECK(a2->nHeight > 0);
    BOOST_CHECK(checked > 15);
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
}

//! Bytes written to a value as they are, for values the record would refuse to write.
struct RawValue {
    std::vector<unsigned char> bytes;
    template <typename Stream>
    void Serialize(Stream& s) const
    {
        if (!bytes.empty()) s.write((const char*)bytes.data(), bytes.size());
    }
};

BOOST_AUTO_TEST_CASE(startup_cases)
{
    const std::thread::id test_thread = std::this_thread::get_id();
    std::atomic<int> writes_here{0};
    RecordTestHooks hooks;
    hooks.before_write = [&](const BatchInfo&) {
        if (std::this_thread::get_id() == test_thread) ++writes_here;
    };
    const auto covered = [](Record& record) { return *record.getVisibility()->coverage; };

    // A new record: nothing is covered, every height up to the node's tip is still to be read.
    std::shared_ptr<Record> record = Start(hooks);
    BOOST_CHECK(covered(*record).empty());
    BOOST_CHECK(*record->getVisibility()->gaps == std::vector<GapRange>({{0, 50, GapReason::PENDING}}));
    for (int i = 0; i < 3; ++i) Mine({Message({OpReturn(strprintf("a%d", i))})});
    Catch(*record);
    record->stop();

    // Case A: the record's tip is on the active chain. Nothing is cut; what connected meanwhile is a hole.
    Mine();
    Mine({Message({OpReturn("b")})});
    record = Start(hooks);
    BOOST_CHECK(covered(*record) == std::vector<HeightRange>({{51, 53}}));
    BOOST_CHECK(*record->getVisibility()->gaps == std::vector<GapRange>({{0, 50, GapReason::PENDING}, {54, 55, GapReason::PENDING}}));
    BOOST_CHECK_EQUAL(record->getVisibility()->live_tip, 55);
    const CBlockIndex* c = Mine({Message({OpReturn("c")})});
    Catch(*record);
    record->stop();

    // Case B: the node is behind the record's tip, on its branch. Nothing is cut; what lies above the node's tip
    // is invisible until its block connects again.
    Invalidate(c->pprev);
    BOOST_REQUIRE(Tip() == c->pprev->pprev);
    record = Start(hooks);
    BOOST_CHECK(covered(*record) == std::vector<HeightRange>({{51, 53}, {56, 56}}));
    BOOST_CHECK(!record->getVisibility()->IsVisible(56));
    BOOST_CHECK(RowsAt(*record, 56).empty());
    Reconsider(c->pprev);
    Catch(*record, c);
    BOOST_CHECK_EQUAL(RowsAt(*record, 56).size(), 1U);
    BOOST_CHECK(covered(*record) == std::vector<HeightRange>({{51, 53}, {55, 56}}));
    record->stop();

    // Case C: the chain reorganised while the record was stopped: heights above the fork leave coverage.
    const CBlockIndex* fork = WITH_LOCK(cs_main, return ::ChainActive()[52]);
    Invalidate(WITH_LOCK(cs_main, return ::ChainActive()[53]));
    for (int i = 0; i < 5; ++i) Mine({Message({OpReturn(strprintf("d%d", i))})});
    record = Start(hooks);
    BOOST_CHECK(covered(*record) == std::vector<HeightRange>({{51, fork->nHeight}}));
    BOOST_CHECK_EQUAL(record->getVisibility()->live_tip, 57);
    record->stop();
    {
        // The cut was written by the worker's first batch.
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        StoredCoverage stored;
        BOOST_REQUIRE(db.Read(uint8_t{'C'}, stored));
        BOOST_CHECK(stored.ranges == std::vector<HeightRange>({{51, 52}}));
    }

    // Case D: no block of the record's locator is known (the block index was built again): nothing is covered.
    CBlockLocator saved;
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Read(uint8_t{'T'}, saved));
        BOOST_REQUIRE(db.Write(uint8_t{'T'}, CBlockLocator({InsecureRand256(), InsecureRand256()})));
    }
    record = Start(hooks);
    BOOST_CHECK(covered(*record).empty());
    record->stop();

    // A covered range above the record's tip (damage) is cut there.
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Write(uint8_t{'T'}, saved));
        StoredCoverage stored;
        stored.ranges = {{51, 52}, {100, 120}};
        BOOST_REQUIRE(db.Write(uint8_t{'C'}, stored));
    }
    record = Start(hooks);
    BOOST_CHECK(covered(*record) == std::vector<HeightRange>({{51, 52}}));
    record->stop();

    // The active chain is empty (as under -reindex-chainstate): nothing is cut and nothing is visible.
    const CBlockIndex* tip = Tip();
    {
        LOCK(cs_main);
        ::ChainActive().SetTip(nullptr);
    }
    record = Make(hooks);
    record->load();
    BOOST_CHECK(covered(*record) == std::vector<HeightRange>({{51, 52}}));
    BOOST_CHECK_EQUAL(record->getVisibility()->live_tip, -1);
    BOOST_CHECK(!record->getVisibility()->IsVisible(51));
    BOOST_CHECK(record->getVisibility()->gaps->empty());
    record->stop();
    // The active chain is empty and no block of the locator is known (as under -reindex): nothing is covered.
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Write(uint8_t{'T'}, CBlockLocator({InsecureRand256()})));
    }
    record = Make(hooks);
    record->load();
    BOOST_CHECK(covered(*record).empty());
    BOOST_CHECK_EQUAL(record->getVisibility()->live_tip, -1);
    BOOST_CHECK(record->getVisibility()->gaps->empty());
    record->stop();
    // The active chain is empty, and the record's tip block is not known while an older block of its locator is (a
    // start in the middle of -reindex): as in case C, nothing above the fork stays covered, and the empty chain has
    // no fork.
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Write(uint8_t{'T'}, CBlockLocator({InsecureRand256(), Params().GenesisBlock().GetHash()})));
        StoredCoverage stored;
        stored.ranges = {{51, 52}};
        BOOST_REQUIRE(db.Write(uint8_t{'C'}, stored));
    }
    record = Make(hooks);
    record->load();
    BOOST_CHECK(covered(*record).empty());
    BOOST_CHECK_EQUAL(record->getVisibility()->live_tip, -1);
    record->stop();
    {
        LOCK(cs_main);
        ::ChainActive().SetTip(const_cast<CBlockIndex*>(tip));
    }

    // load() writes nothing itself: every batch is the worker's.
    BOOST_CHECK_EQUAL(writes_here, 0);
}

BOOST_AUTO_TEST_CASE(tip_move_rule_on_start)
{
    Problems problems;
    Record* raw = nullptr;
    RecordTestHooks hooks;
    hooks.after_write = [&](const BatchInfo& info) { CheckHolds(*raw, raw->getVisibility(), info.tip, problems); };
    std::shared_ptr<Record> record = Make(hooks);
    const StopAtEnd stop_at_end(record);
    raw = record.get();
    record->load();
    const CBlockIndex* b1 = Mine({Message({OpReturn("b1")})});
    const CBlockIndex* b2 = Mine({Message({OpReturn("b2")})});
    Catch(*record);
    record->stop();

    // While no record runs, the node moves to a branch C; its first block's callback is delivered to no one.
    Invalidate(b1);
    const CBlockIndex* c1 = Process(MakeBlock(Tip(), {Message({OpReturn("c1")})}));
    BOOST_REQUIRE(Tip() == c1);
    SyncWithValidationInterfaceQueue();
    {
        // The callbacks of the next changes wait: C's second block, then back to B, one block longer.
        QueueHold hold;
        const CBlockIndex* c2 = Process(MakeBlock(c1, {Message({OpReturn("c2")})}));
        BOOST_REQUIRE(Tip() == c2);
        {
            LOCK(cs_main);
            ResetBlockFailureFlags(const_cast<CBlockIndex*>(b1));
        }
        const CBlockIndex* b3 = Process(MakeBlock(b2, {Message({OpReturn("b3")})}));
        BOOST_REQUIRE(Tip() == b3);
        // The record starts on B's tip: its coverage of B's blocks stands. The first callback it then gets names
        // C's second block, whose parent is not the record's tip.
        record = Make(hooks);
        raw = record.get();
        record->load();
        record->start();
        BOOST_CHECK(*record->getVisibility()->coverage == std::vector<HeightRange>({{b1->nHeight, b2->nHeight}}));
        CheckHolds(*record, record->getVisibility(), b3, problems);
        // The record's tip is b3 already; what the case waits for is the worker's answer to the callbacks held
        // back: the tip move rule cuts (the counter rises), and the tip is b3 again with B's blocks covered.
        const uint64_t removals = record->getRemovals();
        hold.Release();
        BOOST_REQUIRE(WaitUntil([&] {
            const VisibilityRef v = record->getVisibility();
            return record->getRemovals() > removals && v->live_tip_hash == b3->GetBlockHash() && v->IsVisible(b1->nHeight) &&
                   v->IsVisible(b3->nHeight);
        }));
    }
    BOOST_CHECK_EQUAL(RowsAt(*record, b1->nHeight).size(), 1U);
    BOOST_CHECK(RowsAt(*record, b1->nHeight).at(0).tx.txid == WITH_LOCK(m_blocks_mutex, return m_blocks.at(b1->GetBlockHash()))->vtx[1]->GetHash());
    record->stop();
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
}

BOOST_AUTO_TEST_CASE(tip_locator_every_batch)
{
    // Every batch of connected or disconnected blocks, with rows or without, writes the tip locator; a crash before
    // or after any batch, or a stop, leaves no covered height above it, and the next start holds the active chain's
    // rows wherever it covers.
    // A main branch M, whose last two blocks have no rows, and a side branch S from M's first block, whose last
    // block has none; the record is given their callbacks itself.
    std::vector<const CBlockIndex*> m;
    for (int i = 0; i < 4; ++i) m.push_back(Mine({Message({OpReturn(strprintf("m%d", i)), Script(MakeScript(4500 + i, 0x30 + i))})}));
    for (int i = 0; i < 2; ++i) m.push_back(Mine());
    std::vector<const CBlockIndex*> side;
    const CBlockIndex* prev = m[0];
    for (int i = 0; i < 3; ++i) {
        std::vector<CMutableTransaction> txs;
        if (i < 2) txs.push_back(Message({OpReturn(strprintf("s%d", i))}));
        side.push_back(Process(MakeBlock(prev, txs)));
        prev = side.back();
    }
    BOOST_REQUIRE(Tip() == m.back());
    const auto block_of = [&](const CBlockIndex* index) { return WITH_LOCK(m_blocks_mutex, return m_blocks.at(index->GetBlockHash())); };
    struct Step {
        bool connect;
        const CBlockIndex* index;
    };
    const std::vector<Step> steps{{true, m[0]}, {true, m[1]}, {true, m[2]}, {false, m[2]}, {false, m[1]}, {true, side[0]},
                                  {true, side[1]}, {true, side[2]}, {false, side[2]}, {false, side[1]}, {false, side[0]},
                                  {true, m[1]}, {true, m[2]}, {true, m[3]}, {true, m[4]}, {true, m[5]}};
    // Runs the steps on a new record until batch `at`, where it ends: crashed before or after the write, or stopped.
    enum class End { CRASH_BEFORE, CRASH_AFTER, STOP };
    int runs = 0;
    for (int at = 1; at < 24; ++at) {
        for (const End end : {End::CRASH_BEFORE, End::CRASH_AFTER, End::STOP}) {
            const fs::path path = GetDataDir() / strprintf("crash-%d-%d", at, int(end));
            std::atomic<int> batches{0};
            std::atomic<bool> ended{false};
            // The tip of the last batch written that writes the tip locator: every batch of connected or
            // disconnected blocks, with or without rows, and the last batch of a stop.
            std::atomic<const CBlockIndex*> locator_tip{nullptr};
            std::atomic<bool> locator_written{false};
            RecordTestHooks hooks;
            // Only the batches of the steps count: one of older blocks writes the locator too.
            hooks.backfill_gate = [](int32_t) { return false; };
            hooks.before_write = [&](const BatchInfo&) {
                if (ended) return;
                if (++batches == at && end == End::CRASH_BEFORE) {
                    ended = true;
                    throw TestCrash();
                }
            };
            hooks.after_write = [&](const BatchInfo& info) {
                if (info.kind == BatchInfo::Kind::ITEMS || info.kind == BatchInfo::Kind::LAST) {
                    locator_tip = info.tip;
                    locator_written = true;
                }
                if (!ended && batches == at && end != End::STOP) {
                    ended = true;
                    throw TestCrash();
                }
                if (batches == at) ended = true;
            };
            auto record = Own(std::make_shared<Record>(path, RecordOptions(), hooks));
            record->load();
            for (const Step& step : steps) {
                const std::shared_ptr<const CBlock> block = block_of(step.index);
                if (step.connect) {
                    record->BlockConnected(block, step.index);
                } else {
                    record->BlockDisconnected(block, step.index);
                }
            }
            if (!WaitUntil([&] { return ended.load() || record->getVisibility()->live_tip_hash == m.back()->GetBlockHash(); })) {
                BOOST_ERROR("the record neither ended nor finished");
            }
            record->stop();
            if (!ended) continue; // fewer batches than `at`
            ++runs;
            // What a crash or a stop leaves: the tip locator that batch wrote, and no covered height above its first
            // block.
            {
                CDBWrapper db(path, 1 << 20, false, false, true);
                StoredCoverage stored;
                CBlockLocator locator;
                const bool have_locator = db.Read(uint8_t{'T'}, locator);
                BOOST_CHECK_EQUAL(have_locator, locator_written.load());
                if (have_locator && locator_written) {
                    const CBlockIndex* tip = locator_tip.load();
                    BOOST_CHECK(!locator.vHave.empty() && tip && locator.vHave[0] == tip->GetBlockHash());
                }
                if (db.Read(uint8_t{'C'}, stored) && !stored.ranges.empty()) {
                    BOOST_REQUIRE(have_locator);
                    const CBlockIndex* t = WITH_LOCK(cs_main, return LookupBlockIndex(locator.vHave.at(0)));
                    BOOST_REQUIRE(t);
                    BOOST_CHECK(stored.ranges.back().hi <= t->nHeight);
                }
            }
            // The next start holds exactly the active chain's rows wherever it covers.
            Problems problems;
            auto again = Own(std::make_shared<Record>(path, RecordOptions()));
            again->load();
            CheckHolds(*again, again->getVisibility(), Tip(), problems);
            again->stop();
            for (const std::string& problem : problems.List()) BOOST_ERROR(strprintf("batch %d, end %d: %s", at, int(end), problem));
        }
    }
    BOOST_CHECK(runs >= 30);
}

BOOST_AUTO_TEST_CASE(shared_registration)
{
    std::atomic<bool> armed{false};
    std::promise<void> inside;
    std::promise<void> go;
    std::shared_future<void> released = go.get_future().share();
    RecordTestHooks hooks;
    hooks.in_block_connected = [&] {
        if (!armed.exchange(false)) return;
        inside.set_value();
        released.wait();
    };
    std::shared_ptr<Record> record = Start(hooks);
    std::weak_ptr<Record> weak = record;
    armed = true;
    Mine({Message({OpReturn("queued")})});
    inside.get_future().wait();
    // Switched off while one of its callbacks runs on the scheduler thread.
    record->setRecordEnabled(false);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::OFF; }));
    record.reset();
    // The callback still runs, so the record is still there.
    BOOST_CHECK(!weak.expired());
    {
        // The record goes when the callback returns, and its destructor takes no node lock: it ends while this
        // thread holds cs_main.
        LOCK(cs_main);
        go.set_value();
        BOOST_CHECK(WaitUntil([&] { return weak.expired(); }, Ms{10000}));
    }
    SyncWithValidationInterfaceQueue();
    BOOST_CHECK(weak.expired());
}

BOOST_AUTO_TEST_CASE(released_without_stop)
{
    // Owners that let go of a record without stopping it: its worker, which holds the record while it runs, finds
    // itself alone and ends, writing nothing more, and the record goes with it. Its registration for the callbacks
    // does not keep it, also when its worker fails meanwhile.
    std::atomic<bool> fail{false};
    RecordTestHooks hooks;
    hooks.before_write = [&](const BatchInfo&) {
        if (fail) throw dbwrapper_error("a write that fails");
    };
    std::shared_ptr<Record> record = Start(hooks);
    Mine({Message({OpReturn("kept")})});
    Catch(*record);
    SyncWithValidationInterfaceQueue();
    std::weak_ptr<Record> weak = record;
    record.reset();
    fail = true;
    const CBlockIndex* after = Mine({Message({OpReturn("after")})});
    SyncWithValidationInterfaceQueue();
    BOOST_CHECK(WaitUntil([&] { return weak.expired(); }, Ms{10000}));
    BOOST_REQUIRE(WaitUntilClosed(m_path));
    // What it wrote stays, and the block after it is a hole.
    record = Start();
    BOOST_CHECK_EQUAL(AllRows(*record, false).size(), 1U);
    BOOST_CHECK(!record->getVisibility()->IsVisible(after->nHeight));
    record->stop();
}

BOOST_AUTO_TEST_CASE(node_state_snapshot)
{
    std::shared_ptr<Record> record = Make();
    record->load();
    BOOST_CHECK(!record->getStatus().node_known);
    record->start();
    RecordStatus status = record->getStatus();
    BOOST_CHECK(status.node_known);
    BOOST_CHECK_EQUAL(status.node_tip, 50);
    BOOST_CHECK(status.node_tip_hash == Tip()->GetBlockHash());
    BOOST_CHECK_EQUAL(status.node_tip_time, Tip()->GetBlockTime());
    BOOST_CHECK_EQUAL(status.header_tip, 50);
    BOOST_CHECK(!status.initial_download);
    BOOST_CHECK(status.state == State::BACKFILLING);
    BOOST_CHECK(status.explicit_options == EXPLICIT_RECORD);
    BOOST_CHECK(!status.pruned);

    // From the notifications: a block, and a header whose block the node does not have yet.
    const CBlockIndex* mined = Mine();
    BOOST_CHECK_EQUAL(record->getStatus().node_tip, mined->nHeight);
    const std::shared_ptr<CBlock> next = MakeBlock(mined, {});
    BlockValidationState state;
    BOOST_REQUIRE(m_node.chainman->ProcessNewBlockHeaders({next->GetBlockHeader()}, /* min_pow_checked= */ true, state, Params()));
    status = record->getStatus();
    BOOST_CHECK_EQUAL(status.header_tip, mined->nHeight + 1);
    BOOST_CHECK_EQUAL(status.node_tip, mined->nHeight);

    // It does not wait for cs_main: it returns while another thread holds it, before that thread lets go.
    std::promise<void> held;
    std::promise<void> done;
    std::atomic<bool> released{false};
    std::thread holder([&] {
        LOCK(cs_main);
        held.set_value();
        done.get_future().wait_for(std::chrono::seconds{20});
        released = true;
    });
    held.get_future().wait();
    status = record->getStatus();
    BOOST_CHECK(!released);
    done.set_value();
    holder.join();
    BOOST_CHECK_EQUAL(status.node_tip, mined->nHeight);
    record->stop();
}

BOOST_AUTO_TEST_CASE(download_not_asked_before_import)
{
    // The node's answer to "does your initial block download go on?" is more than a look. Its first "no" is final,
    // and the node says "no" as soon as its best block is recent, unless it is importing blocks at that moment. Every
    // start of the node imports blocks: those of its block files that its chain state does not hold yet, which after
    // a crash can be a day of blocks. It does so after the record is loaded, and often after the record is started.
    // A record that asked before the import would end the download, and the node would then announce every block of
    // the import as a new block (to -blocknotify, to its ZMQ clients and to its peers). So the record does not ask
    // before start(), and with the node's mempool given to start(), not before the node has loaded it: that is the
    // last step of the import.
    //
    // The node of the tests left its download long ago. The case puts it back where a start is before the import:
    // it has not said "no" yet, and would say it if it were asked.
    TestChainState& node = static_cast<TestChainState&>(::ChainstateActive());
    fImporting = true; // while it imports the node's answer is "yes", and ends nothing
    node.ResetIbd();
    fImporting = false;
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    hooks.backfill_gate = [](int32_t) { return false; };
    // Whether the node has still not said "no", looked at while the record's worker is held, so that it asks nothing
    // meanwhile.
    const auto node_in_download = [&] {
        hooks.hold->Close();
        BOOST_REQUIRE(hooks.hold->WaitUntilHeld(Ms{20000}));
        fImporting = true;
        const bool download = node.IsInitialBlockDownload();
        fImporting = false;
        hooks.hold->Open();
        return download;
    };
    // A record that asks the node itself: not made by Make(), which gives records an answer of the fixture's.
    std::shared_ptr<Record> record = Own(std::make_shared<Record>(m_path, RecordOptions(), hooks));
    const StopAtEnd stop_at_end(record);

    // Loaded and not started, as during the node's start: the worker runs and does not ask.
    record->load();
    Rounds(*hooks.hold);
    BOOST_CHECK(node_in_download());

    // Started with the node's mempool, which is not loaded: start() does not ask either, and takes the download to
    // go on, and so does the worker in its rounds.
    BOOST_REQUIRE(!m_node.mempool->IsLoaded());
    record->start(m_node.mempool.get());
    BOOST_CHECK(record->getStatus().node_known);
    BOOST_CHECK(record->getStatus().initial_download);
    Rounds(*hooks.hold);
    BOOST_CHECK(node_in_download());
    BOOST_CHECK(record->getStatus().initial_download);

    // The import has ended: the worker asks, the node says "no", and the record knows it.
    m_node.mempool->SetIsLoaded(true);
    BOOST_CHECK(WaitUntil([&] { return !record->getStatus().initial_download; }));
    BOOST_CHECK(!node_in_download());
    record->stop();
}

BOOST_AUTO_TEST_CASE(paid_by_sources)
{
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    std::shared_ptr<Record> record = Start(hooks);
    const auto settled = [&](const CBlockIndex* index, uint32_t n = 0) {
        return WaitUntil([&] {
            RowView row;
            return record->readRow({index->nHeight, n}, row, nullptr) == ReadResult::FOUND && row.tx.paid_by_kind != PaidByKind::PENDING;
        });
    };
    const auto first_tx = [&](const CBlockIndex* index) {
        TxView view;
        BOOST_REQUIRE(record->readTransaction({index->nHeight, 1}, SCRIPT_HEAD_SIZE, ALL_SPENT, view, nullptr) == ReadResult::FOUND);
        return view;
    };

    // From the block's undo data: the coin, what paid, the fee and the outputs to scripts the transaction does not
    // spend.
    const TestCoin coin = Take();
    const CScript other = CScript() << OP_TRUE;
    const CMutableTransaction paid = Spend({coin}, {CTxOut(0, OpReturn("paid")), CTxOut(7000, other), CTxOut(coin.value - 12000, m_script)});
    const CBlockIndex* a = Mine({paid}, {CTxOut(0, OpReturn("from the coinbase"))});
    Catch(*record);
    BOOST_REQUIRE(settled(a, 1));
    RowView row;
    BOOST_REQUIRE(record->readRow({a->nHeight, 0}, row, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(row.tx.paid_by_kind == PaidByKind::COINBASE);
    BOOST_REQUIRE(record->readRow({a->nHeight, 1}, row, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(row.tx.paid_by_kind == PaidByKind::SCRIPT);
    BOOST_CHECK(row.tx.paid_by == m_script);
    BOOST_CHECK_EQUAL(row.tx.fee, 5000);
    BOOST_CHECK_EQUAL(row.tx.n_other, 1);
    BOOST_CHECK_EQUAL(row.tx.other_value, 7000);
    BOOST_CHECK(!(row.tx.tx_flags & TX_SPENT_PENDING));
    TxView view = first_tx(a);
    BOOST_CHECK(view.vin[0].spent_state == SpentState::KNOWN);
    BOOST_CHECK_EQUAL(view.vin[0].spent.out.nValue, coin.value);
    BOOST_CHECK(view.vin[0].spent.out.scriptPubKey == m_script);
    BOOST_CHECK(view.vin[0].spent.fCoinBase);
    BOOST_CHECK_EQUAL(view.fee, 5000);

    // Undo data that cannot be read: the coins stay to be looked up, once more after UNDO_RETRY_DELAY in this run
    // (undo_tried_twice_in_a_run) or at a start before that (below).
    LogLines lines;
    hooks.hold->Close();
    BOOST_REQUIRE(WaitUntil([&] { return hooks.hold->WaitUntilHeld(Ms{10}); }));
    const CBlockIndex* b = Mine({Message({OpReturn("unreadable")})});
    std::string rev_path;
    std::string kept_undo(16, '\0');
    {
        LOCK(cs_main);
        BOOST_REQUIRE(b->nStatus & BLOCK_HAVE_UNDO);
        rev_path = GetBlockPosFilename(FlatFilePos(b->nFile, 0)).string();
        rev_path.replace(rev_path.rfind("blk"), 3, "rev");
        std::fstream file(rev_path, std::ios::in | std::ios::out | std::ios::binary);
        BOOST_REQUIRE(file.good());
        file.seekg(b->nUndoPos);
        file.read(&kept_undo[0], kept_undo.size());
        file.seekp(b->nUndoPos);
        const std::string junk(16, '\xee');
        file.write(junk.data(), junk.size());
    }
    SyncWithValidationInterfaceQueue();
    hooks.hold->Open();
    Catch(*record, b);
    const std::string undo_line = strprintf("%s the undo data of block %d could not be read", LOG_PREFIX, b->nHeight);
    BOOST_REQUIRE(WaitUntil([&] { return !lines.Containing(undo_line).empty(); }));
    BOOST_REQUIRE(record->readRow({b->nHeight, 0}, row, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(row.tx.paid_by_kind == PaidByKind::PENDING);
    BOOST_CHECK(row.tx.tx_flags & TX_SPENT_PENDING);
    view = first_tx(b);
    BOOST_CHECK(view.vin[0].spent_state == SpentState::PENDING);

    // The unreadable undo data was read once, not again for every round of the worker.
    Rounds(*hooks.hold);
    BOOST_CHECK_EQUAL(lines.Containing(undo_line).size(), 1U);
    record->stop();

    // At the next start the coins of that block are looked up again; the undo data reads now.
    {
        std::fstream file(rev_path, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(b->nUndoPos);
        file.write(kept_undo.data(), kept_undo.size());
    }
    record = Start(hooks);
    BOOST_REQUIRE(settled(b));
    BOOST_REQUIRE(record->readRow({b->nHeight, 0}, row, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(row.tx.paid_by_kind == PaidByKind::SCRIPT);
    BOOST_CHECK(row.tx.paid_by == m_script);
    BOOST_CHECK_EQUAL(lines.Containing(undo_line).size(), 1U);

    // Undo data deleted by pruning before the coins were looked up: not available either.
    hooks.hold->Close();
    BOOST_REQUIRE(WaitUntil([&] { return hooks.hold->WaitUntilHeld(Ms{10}); }));
    const CBlockIndex* c = Mine({Message({OpReturn("pruned")})});
    {
        LOCK(cs_main);
        ::g_chainman.m_blockman.PruneOneBlockFile(c->nFile);
        BOOST_REQUIRE(!(c->nStatus & BLOCK_HAVE_UNDO));
    }
    SyncWithValidationInterfaceQueue();
    hooks.hold->Open();
    Catch(*record, c);
    BOOST_REQUIRE(settled(c));
    BOOST_REQUIRE(record->readRow({c->nHeight, 0}, row, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(row.tx.paid_by_kind == PaidByKind::UNAVAILABLE);
    record->stop();
}


BOOST_AUTO_TEST_CASE(damaged_and_foreign)
{
    std::shared_ptr<Record> record = Start();
    Mine({Message({OpReturn("kept")})});
    Catch(*record);
    record->stop();
    const auto fails_with = [&](FailReason reason) {
        LogLines lines;
        std::shared_ptr<Record> failed = Start();
        const RecordStatus status = failed->getStatus();
        BOOST_CHECK(status.state == State::FAILED);
        BOOST_CHECK(status.reason == reason);
        BOOST_CHECK_EQUAL(lines.Containing(strprintf("%s state FAILED", LOG_PREFIX)).size(), 1U);
        BOOST_CHECK(AllRows(*failed, false).empty());
        BOOST_CHECK(!failed->waitForTip(100));
        // The remedy, a rebuild: a new record at the node's tip.
        failed->requestRebuild();
        BOOST_CHECK(WaitUntil([&] { return failed->getStatus().state == State::BACKFILLING; }));
        const CBlockIndex* index = Mine({Message({OpReturn("new")})});
        Catch(*failed, index);
        BOOST_CHECK_EQUAL(AllRows(*failed, false).size(), 1U);
        failed->stop();
    };
    // Made by a newer version.
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Write(uint8_t{'V'}, RawValue{{2, 0, 0, 0, 7, 7, 7}}));
    }
    fails_with(FailReason::NEWER_FORMAT);
    // Of another chain.
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        RecordMeta meta;
        meta.genesis_hash = uint256::ONE;
        BOOST_REQUIRE(db.Write(uint8_t{'V'}, meta));
    }
    fails_with(FailReason::OTHER_CHAIN);
    // Damaged: the end key gone, a value that cannot be read, the record's own facts gone, the database's files.
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Erase(uint8_t{'z'}));
    }
    fails_with(FailReason::OPEN_FAILED);
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Write(uint8_t{'C'}, RawValue{{0xff, 0xff}}));
    }
    fails_with(FailReason::OPEN_FAILED);
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Erase(uint8_t{'V'}));
    }
    fails_with(FailReason::OPEN_FAILED);
    {
        std::ofstream current((m_path / "CURRENT").string(), std::ios::trunc);
        current << "MANIFEST-999999\n";
    }
    fails_with(FailReason::OPEN_FAILED);
}

BOOST_AUTO_TEST_CASE(rebuild_and_reindex)
{
    std::shared_ptr<Record> record = Start();
    Mine({Message({OpReturn("one")})});
    Mine({Message({OpReturn("two")})});
    Catch(*record);
    BOOST_CHECK_EQUAL(record->getStatus().rows, 2U);
    // A rebuild while running: a new record, live at the node's tip, holding nothing below it.
    record->requestRebuild();
    BOOST_REQUIRE(WaitUntil([&] {
        const RecordStatus status = record->getStatus();
        return status.state == State::BACKFILLING && status.rows == 0 && status.coverage && status.coverage->empty() && status.live_tip == 52;
    }));
    const CBlockIndex* three = Mine({Message({OpReturn("three")})});
    Catch(*record);
    BOOST_CHECK(*record->getVisibility()->coverage == std::vector<HeightRange>({{three->nHeight, three->nHeight}}));
    BOOST_CHECK_EQUAL(AllRows(*record, false).size(), 1U);
    record->stop();
    // Rebuilt at start (the reindex option): nothing of the old record is left.
    record = Start({}, /*reindex=*/true);
    BOOST_CHECK(record->getVisibility()->coverage->empty());
    BOOST_CHECK_EQUAL(record->getStatus().rows, 0U);
    record->stop();
    BOOST_CHECK_EQUAL(CountPrefix(Keys(m_path), 'r'), 0U);
}

BOOST_AUTO_TEST_CASE(live_switch)
{
    std::shared_ptr<Record> record = Start();
    const CBlockIndex* a = Mine({Message({OpReturn("a")})});
    Catch(*record);
    record->setRecordEnabled(false);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::OFF; }));
    BOOST_CHECK(AllRows(*record, false).empty());
    BOOST_CHECK(!record->waitForTip(100));
    const CBlockIndex* b = Mine({Message({OpReturn("b")})});
    // The node tells of a block some time after it connected; the record must be off until it has told of this one.
    SyncWithValidationInterfaceQueue();
    // Switched on again: the files were kept, and what connected while off is a hole.
    record->setRecordEnabled(true);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::BACKFILLING && record->getVisibility()->live_tip == b->nHeight; }));
    BOOST_CHECK(*record->getVisibility()->coverage == std::vector<HeightRange>({{a->nHeight, a->nHeight}}));
    BOOST_CHECK_EQUAL(RowsAt(*record, a->nHeight).size(), 1U);
    const CBlockIndex* c = Mine({Message({OpReturn("c")})});
    Catch(*record, c);
    BOOST_CHECK(!record->getVisibility()->IsVisible(b->nHeight));
    BOOST_CHECK(record->getVisibility()->IsVisible(c->nHeight));
    record->stop();
}

BOOST_AUTO_TEST_CASE(flood_queue_bound)
{
    // With a bound no block with rows fits in, every such block becomes a hole; blocks without rows still go in.
    RecordTestHooks hooks;
    hooks.queue_bound = 1;
    std::shared_ptr<Record> record = Start(hooks);
    const CBlockIndex* a = Mine({Message({OpReturn("a")})});
    const CBlockIndex* b = Mine();
    const CBlockIndex* c = Mine({Message({OpReturn("c")})});
    Catch(*record, c);
    const VisibilityRef v = record->getVisibility();
    BOOST_CHECK(!v->IsVisible(a->nHeight));
    BOOST_CHECK(v->IsVisible(b->nHeight));
    BOOST_CHECK(!v->IsVisible(c->nHeight));
    BOOST_CHECK(*v->gaps == std::vector<GapRange>({{0, a->nHeight, GapReason::PENDING}, {c->nHeight, c->nHeight, GapReason::PENDING}}));
    BOOST_CHECK_EQUAL(record->getStatus().rows, 0U);
    record->stop();

    // A block left out at a height the record still covered from before, with another block's rows: the height
    // leaves coverage, so that those rows are not shown for the new block.
    std::shared_ptr<Record> full = Start();
    const CBlockIndex* x1 = Mine({Message({OpReturn("x1")})});
    const CBlockIndex* x2 = Mine({Message({OpReturn("x2")})});
    Catch(*full);
    full->stop();
    Invalidate(x2);
    record = Start(hooks);
    BOOST_CHECK(record->getVisibility()->coverage->back() == HeightRange({x1->nHeight, x2->nHeight}));
    const CBlockIndex* y2 = Mine({Message({OpReturn("y2")})});
    Catch(*record, y2);
    BOOST_CHECK(!record->getVisibility()->IsVisible(y2->nHeight));
    BOOST_CHECK(RowsAt(*record, y2->nHeight).empty());
    record->stop();
}

BOOST_AUTO_TEST_CASE(shutdown_order)
{
    std::atomic<bool> slow{false};
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    hooks.before_write = [&](const BatchInfo&) {
        if (slow) std::this_thread::sleep_for(Ms{300});
    };
    std::shared_ptr<Record> record = Start(hooks);
    hooks.hold->Close();
    BOOST_REQUIRE(hooks.hold->WaitUntilHeld(Ms{5000}));
    for (int i = 0; i < 30; ++i) Mine({Message({OpReturn(strprintf("queued %d", i))})});
    SyncWithValidationInterfaceQueue();
    slow = true;
    // flush() returns within its second although the worker does not get to a step's end.
    auto begun = Clock::now();
    record->flush();
    BOOST_CHECK(Clock::now() - begun < Ms{5000}); // FLUSH_WAIT, and what a loaded machine adds
    // stop() writes what is queued until its deadline, then a last batch, and returns.
    begun = Clock::now();
    record->stop();
    const auto took = Clock::now() - begun;
    BOOST_CHECK(took >= Ms{4500});
    BOOST_CHECK(took < Ms{10000}); // STOP_DEADLINE, the batch in progress and the last one, and what load adds
    BOOST_CHECK(record->getStatus().state == State::STOPPED);
    BOOST_CHECK(AllRows(*record, false).empty());
    // The blocks it did not write are holes at the next start.
    record = Start();
    const VisibilityRef v = record->getVisibility();
    BOOST_CHECK_EQUAL(v->live_tip, 80);
    uint64_t covered = 0;
    for (const HeightRange& range : *v->coverage) covered += uint64_t(range.hi - range.lo + 1);
    BOOST_CHECK(covered > 0);
    BOOST_CHECK(covered < 30);
    record->stop();
}

BOOST_AUTO_TEST_CASE(shutdown_during_measurement)
{
    // Shutdown() lets go of the coins cache after flush() and before stop(). A measurement of the disk that a slow
    // disk holds up until then goes on without the cache.
    std::atomic<bool> slow{false};
    std::atomic<bool> held{false};
    RecordTestHooks hooks;
    hooks.measure_after_bytes = 0; // the worker measures in every round
    hooks.file_size = [&]() -> uint64_t {
        while (slow) {
            held = true;
            std::this_thread::sleep_for(Ms{1});
        }
        return 1 << 20;
    };
    std::shared_ptr<Record> record = Start(hooks);
    Mine({Message({OpReturn("last")})});
    Catch(*record);
    slow = true;
    BOOST_REQUIRE(WaitUntil([&] { return held.load(); }));
    record->flush();
    {
        LOCK(cs_main);
        ::ChainstateActive().ForceFlushStateToDisk();
        ::ChainstateActive().ResetCoinsViews();
    }
    slow = false;
    record->stop();
    BOOST_CHECK(record->getStatus().state == State::STOPPED);
    BOOST_CHECK(record->getStatus().reason == FailReason::NONE);
}

BOOST_AUTO_TEST_CASE(values_obfuscated)
{
    const std::string marker = "zq-the-marker-of-values-obfuscated-zq";
    std::shared_ptr<Record> record = Start();
    std::vector<unsigned char> long_script = MakeScript(6000, 0x20);
    std::copy(marker.begin(), marker.end(), long_script.begin() + 5000);
    const CBlockIndex* index = Mine({Message({OpReturn(marker), Script(long_script)})});
    Catch(*record);
    record->stop();
    BOOST_CHECK(FilesUnder(m_path).find(marker) == std::string::npos);
    // The search finds the marker where it is not hidden: in the node's block file.
    BOOST_CHECK(FilesUnder(GetBlockPosFilename(FlatFilePos(index->nFile, 0)).parent_path()).find(marker) != std::string::npos);
}

BOOST_AUTO_TEST_CASE(coverage_limit)
{
    // Blocks given to the record itself: one without rows, then one with rows that the queue leaves out, and so
    // on, so that each block without rows is a covered range of its own.
    RecordTestHooks hooks;
    hooks.queue_bound = 0;
    LogLines lines;
    std::shared_ptr<Record> record = Start(hooks);
    const std::shared_ptr<const CBlock> without = LooseBlock({CTxOut(1, CScript() << OP_TRUE)});
    const std::shared_ptr<const CBlock> with = LooseBlock({CTxOut(0, OpReturn("left out"))});
    const CBlockIndex* prev = Tip();
    const size_t blocks = 2 * MAX_COVERAGE_RANGES + 6;
    for (size_t i = 0; i < blocks; ++i) {
        const CBlockIndex* index = Fake(prev, ArithToUint256(arith_uint256(i + 1) << 128));
        record->BlockConnected(i % 2 == 0 ? without : with, index);
        prev = index;
    }
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->live_tip == prev->nHeight; }, Ms{120000}));
    const VisibilityRef v = record->getVisibility();
    BOOST_CHECK(record->getStatus().state == State::BACKFILLING);
    BOOST_CHECK_EQUAL(v->coverage->size(), MAX_COVERAGE_RANGES);
    // The ranges that left were the oldest of the smallest; the newest blocks are covered.
    BOOST_CHECK(v->IsVisible(prev->nHeight - 1));
    BOOST_CHECK(!v->IsVisible(51));
    BOOST_CHECK_EQUAL(v->coverage->front().lo, 51 + 2 * 3);
    BOOST_CHECK(!lines.Containing(strprintf("%s the list of covered ranges is full at 10000 ranges", LOG_PREFIX)).empty());
    // The run each of them joined is left unread until the next start: one SKIPPED gap from height 0 up to the first
    // covered range, which the backfill does not read.
    BOOST_REQUIRE(!v->gaps->empty());
    BOOST_CHECK(v->gaps->front() == GapRange({0, 51 + 2 * 3 - 1, GapReason::SKIPPED}));
    BOOST_CHECK(v->gaps->size() <= MAX_GAP_RANGES);
    BOOST_CHECK_EQUAL(record->getStatus().backfill_height, prev->nHeight);
    m_backfill = true;
    const uint64_t generation = v->generation;
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->generation > generation + 100; }, Ms{60000}));
    BOOST_CHECK(record->getVisibility()->gaps->front() == GapRange({0, 51 + 2 * 3 - 1, GapReason::SKIPPED}));
    record->stop();
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        StoredCoverage stored;
        BOOST_REQUIRE(db.Read(uint8_t{'C'}, stored));
        BOOST_CHECK_EQUAL(stored.ranges.size(), MAX_COVERAGE_RANGES);
    }
}

BOOST_AUTO_TEST_CASE(readers_never_ahead)
{
    // Just before each batch is written, what readers see still describes the database: the snapshot of the batch
    // before, whose rows are all there.
    Problems problems;
    Record* raw = nullptr;
    const CBlockIndex* published_tip = nullptr;
    std::atomic<int> checked{0};
    RecordTestHooks hooks;
    hooks.before_write = [&](const BatchInfo&) {
        CheckHolds(*raw, raw->getVisibility(), published_tip, problems);
        ++checked;
    };
    hooks.after_write = [&](const BatchInfo& info) { published_tip = info.tip; };
    std::shared_ptr<Record> record = Make(hooks);
    raw = record.get();
    published_tip = Tip();
    record->load();
    record->start();
    const CBlockIndex* a = Mine({Message({OpReturn("a")})});
    for (int i = 0; i < 3; ++i) Mine({Message({OpReturn(strprintf("b%d", i))})});
    Catch(*record);
    Invalidate(a);
    for (int i = 0; i < 2; ++i) Mine({Message({OpReturn(strprintf("c%d", i))})});
    Catch(*record);
    record->stop();
    BOOST_CHECK(checked > 8);
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
}

BOOST_AUTO_TEST_CASE(log_lines_bounded)
{
    LogLines lines;
    std::shared_ptr<Record> record = Start();
    size_t mined = 0;
    for (const opreturn::test::HostileSample& sample : opreturn::test::HostileCorpus()) {
        Mine({Message({Script(OneDataPush(sample.bytes))})});
        ++mined;
        if (mined == 8) break;
    }
    Catch(*record);
    record->stop();
    const std::string prefix = std::string(LOG_PREFIX) + " block ";
    const std::vector<std::string> blocks = lines.Containing(prefix);
    BOOST_CHECK(blocks.size() >= mined);
    for (const std::string& line : blocks) {
        // Only the height, the number of rows and the microseconds.
        std::string rest = line.substr(line.find(prefix) + prefix.size());
        size_t at = 0;
        const auto number = [&]() {
            const size_t from = at;
            while (at < rest.size() && rest[at] >= '0' && rest[at] <= '9') ++at;
            return at > from;
        };
        const auto literal = [&](const std::string& text) {
            if (rest.compare(at, text.size(), text) != 0) return false;
            at += text.size();
            return true;
        };
        BOOST_CHECK_MESSAGE(number() && literal(", ") && number() && literal(" rows, ") && number() && literal(" us\n") && at == rest.size(), line);
    }
    for (const std::string& line : lines.Lines()) BOOST_CHECK(line.find(opreturn::test::HOSTILE_MARKER) == std::string::npos);
}

BOOST_AUTO_TEST_CASE(failures_stop_only_record)
{
    // A write that fails: the record fails alone, keeps what it had written readable, and the node goes on.
    {
        std::atomic<bool> fail{false};
        RecordTestHooks hooks;
        hooks.before_write = [&](const BatchInfo&) {
            if (fail) throw dbwrapper_error("injected");
        };
        std::shared_ptr<Record> record = Start(hooks);
        const CBlockIndex* a = Mine({Message({OpReturn("a")})});
        Catch(*record);
        fail = true;
        const CBlockIndex* b = Mine({Message({OpReturn("b")})});
        BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
        BOOST_CHECK(record->getStatus().reason == FailReason::WRITE_FAILED);
        const CBlockIndex* c = Mine({Message({OpReturn("c")})});
        BOOST_CHECK(Tip() == c);
        SyncWithValidationInterfaceQueue();
        BOOST_CHECK_EQUAL(RowsAt(*record, a->nHeight).size(), 1U);
        BOOST_CHECK(!record->getVisibility()->IsVisible(b->nHeight));
        BOOST_CHECK(!record->waitForTip(100));
        record->stop();
        BOOST_CHECK(record->getStatus().state == State::STOPPED);
    }
    // A read of the worker's that fails.
    {
        std::atomic<bool> fail{false};
        RecordTestHooks hooks;
        hooks.on_read = [&](uint8_t, bool worker) {
            if (fail && worker) throw dbwrapper_error("injected");
        };
        auto record = Own(std::make_shared<Record>(GetDataDir() / "read", RecordOptions(), hooks));
        record->load();
        record->start();
        fail = true;
        Mine({Message({OpReturn("d")})});
        BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
        BOOST_CHECK(record->getStatus().reason == FailReason::READ_FAILED);
        Mine();
        record->stop();
    }
}

BOOST_AUTO_TEST_CASE(format_bounds)
{
    std::shared_ptr<Record> record = Start();
    // At each bound, in a block of the chain: a scriptSig of 10,000 bytes, outputs that are not rows of 10,000
    // and 10,001 bytes, and rows of 4,096 and 4,097 bytes.
    const TestCoin coin = Take();
    CMutableTransaction tx;
    tx.vin.emplace_back(coin.outpoint);
    tx.vout = {CTxOut(0, Script(MakeScript(4096, 0x61))), CTxOut(0, Script(MakeScript(4097, 0x62))),
               CTxOut(1, Script(std::vector<unsigned char>(10000, 0x51))), CTxOut(1, Script(std::vector<unsigned char>(10001, 0x52))),
               CTxOut(coin.value - 10000, m_script)};
    const uint256 hash = SignatureHash(m_script, tx, 0, SIGHASH_ALL, coin.value, SigVersion::BASE);
    std::vector<unsigned char> signature;
    BOOST_REQUIRE(coinbaseKey.Sign(hash, signature));
    signature.push_back(uint8_t(SIGHASH_ALL));
    tx.vin[0].scriptSig = ScriptSigOfSize(MAX_SCRIPT_SIZE, signature);
    const CBlockIndex* index = Mine({tx});
    Catch(*record);
    TxView view;
    BOOST_REQUIRE(record->readTransaction({index->nHeight, 1}, MAX_OUTPUT_SCRIPT_SIZE, ALL_SPENT, view, nullptr) == ReadResult::FOUND);
    BOOST_CHECK_EQUAL(view.vin[0].script_sig.size(), MAX_SCRIPT_SIZE);
    CMutableTransaction rebuilt;
    BOOST_REQUIRE(view.ToMutableTransaction(rebuilt));
    BOOST_CHECK(rebuilt.GetHash() == tx.GetHash());
    BOOST_CHECK_EQUAL(view.vout[3].script_size, 10001U);
    record->stop();

    // One past a bound, in a block given to the record: the format refuses the value, the record fails, and the
    // callback does not throw.
    const auto refused = [&](const std::shared_ptr<const CBlock>& block, bool expect_failure, const std::string& name) {
        auto r = Own(std::make_shared<Record>(GetDataDir() / name, RecordOptions()));
        r->load();
        const CBlockIndex* fake = Fake(Tip(), InsecureRand256());
        BOOST_CHECK_NO_THROW(r->BlockConnected(block, fake));
        if (expect_failure) {
            BOOST_CHECK(WaitUntil([&] { return r->getStatus().state == State::FAILED; }));
            BOOST_CHECK(r->getStatus().reason == FailReason::WRITE_FAILED);
        } else {
            BOOST_CHECK(WaitUntil([&] { return r->getVisibility()->live_tip_hash == fake->GetBlockHash(); }));
            BOOST_CHECK(r->getStatus().state != State::FAILED);
        }
        r->stop();
        return r;
    };
    refused(LooseBlock({CTxOut(0, OpReturn("x"))}, Script(std::vector<unsigned char>(MAX_SCRIPT_SIZE + 1, 0x51))), true, "sig");
    refused(LooseBlock({CTxOut(0, Script(MakeScript(MAX_OUTPUT_SCRIPT_SIZE + 1, 0x63)))}), true, "big");
    // The largest output a block can hold is stored and read back whole.
    const std::shared_ptr<const CBlock> largest = LooseBlock({CTxOut(0, Script(MakeScript(MAX_OUTPUT_SCRIPT_SIZE, 0x64)))});
    auto r = Own(std::make_shared<Record>(GetDataDir() / "largest", RecordOptions()));
    r->load();
    const CBlockIndex* fake = Fake(Tip(), InsecureRand256());
    r->BlockConnected(largest, fake);
    BOOST_REQUIRE(WaitUntil([&] { return r->getVisibility()->live_tip_hash == fake->GetBlockHash(); }));
    std::vector<unsigned char> bytes;
    BOOST_CHECK(r->readScript({fake->nHeight, 0}, 0, MAX_OUTPUT_SCRIPT_SIZE, bytes, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(CScript(bytes.begin(), bytes.end()) == largest->vtx[1]->vout[0].scriptPubKey);
    r->stop();
}

BOOST_AUTO_TEST_CASE(wait_bounded)
{
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    std::shared_ptr<Record> record = Start(hooks);
    BOOST_CHECK(record->waitForTip(2000));
    hooks.hold->Close();
    BOOST_REQUIRE(hooks.hold->WaitUntilHeld(Ms{5000}));
    {
        // The worker is held and the callbacks wait in the queue: the record cannot catch up.
        QueueHold queue;
        Mine({Message({OpReturn("late")})});
        BOOST_CHECK_EQUAL(record->getStatus().node_tip, 51);
        const auto begun = Clock::now();
        BOOST_CHECK(!record->waitForTip(2000));
        const auto took = Clock::now() - begun;
        BOOST_CHECK(took >= Ms{1990});
        BOOST_CHECK(took < Ms{4000}); // the timeout is the bound; a loaded machine may add to it
        // Any timeout is the bound, also none.
        BOOST_CHECK(!record->waitForTip(0));
        BOOST_CHECK(!record->waitForTip(-5));
    }
    hooks.hold->Open();
    Catch(*record);
    BOOST_CHECK(record->waitForTip(2000));
    record->stop();
    BOOST_CHECK(!record->waitForTip(2000));
}

BOOST_AUTO_TEST_CASE(wait_once_per_stall)
{
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    std::shared_ptr<Record> record = Start(hooks);
    hooks.hold->Close();
    BOOST_REQUIRE(hooks.hold->WaitUntilHeld(Ms{5000}));
    Mine({Message({OpReturn("late")})});
    auto begun = Clock::now();
    BOOST_CHECK(!record->waitForTip(300));
    BOOST_CHECK(Clock::now() - begun >= Ms{290});
    // The stall is noted: the next calls do not wait.
    begun = Clock::now();
    BOOST_CHECK(!record->waitForTip(2000));
    BOOST_CHECK(!record->waitForTip(2000));
    BOOST_CHECK(Clock::now() - begun < Ms{2000}); // each would otherwise have waited 2 s
    // Caught up when a call begins: the stall is over, and a later call waits again.
    hooks.hold->Open();
    Catch(*record);
    BOOST_CHECK(record->waitForTip(2000));
    hooks.hold->Close();
    BOOST_REQUIRE(hooks.hold->WaitUntilHeld(Ms{5000}));
    Mine({Message({OpReturn("later")})});
    begun = Clock::now();
    BOOST_CHECK(!record->waitForTip(300));
    BOOST_CHECK(Clock::now() - begun >= Ms{290});
    hooks.hold->Open();
    Catch(*record);
    record->stop();
}

BOOST_AUTO_TEST_CASE(wait_after_reorg_and_back)
{
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    std::shared_ptr<Record> record = Start(hooks);
    const CBlockIndex* a1 = Mine({Message({OpReturn("a1")})});
    Catch(*record);
    // The record follows the node from branch A to branch B.
    Invalidate(a1);
    Mine({Message({OpReturn("b1")})});
    const CBlockIndex* b2 = Mine({Message({OpReturn("b2")})});
    Catch(*record, b2);
    // The node goes back to A, now longer, while the worker is held.
    hooks.hold->Close();
    BOOST_REQUIRE(hooks.hold->WaitUntilHeld(Ms{5000}));
    {
        LOCK(cs_main);
        ResetBlockFailureFlags(const_cast<CBlockIndex*>(a1));
    }
    const CBlockIndex* a2 = Process(MakeBlock(a1, {}));
    const CBlockIndex* a3 = Process(MakeBlock(a2, {}));
    BOOST_REQUIRE(Tip() == a3);
    std::future<bool> waiting = std::async(std::launch::async, [&] { return record->waitForTip(20000); });
    BOOST_CHECK(waiting.wait_for(Ms{300}) == std::future_status::timeout);
    hooks.hold->Open();
    BOOST_CHECK(waiting.get());
    const VisibilityRef v = record->getVisibility();
    BOOST_CHECK(v->live_tip_hash == a3->GetBlockHash());
    record->stop();
}

BOOST_AUTO_TEST_CASE(wait_when_node_went_back)
{
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    std::shared_ptr<Record> record = Start(hooks);
    const CBlockIndex* x = Mine({Message({OpReturn("x")})});
    Catch(*record);
    hooks.hold->Close();
    BOOST_REQUIRE(hooks.hold->WaitUntilHeld(Ms{5000}));
    // The node leaves the record's tip; the record has not followed yet.
    Invalidate(x);
    std::future<bool> waiting = std::async(std::launch::async, [&] { return record->waitForTip(20000); });
    BOOST_CHECK(waiting.wait_for(Ms{300}) == std::future_status::timeout);
    hooks.hold->Open();
    BOOST_CHECK(waiting.get());
    // The record's tip is then on the active chain.
    const VisibilityRef v = record->getVisibility();
    BOOST_CHECK(WITH_LOCK(cs_main, return ::ChainActive()[v->live_tip]->GetBlockHash()) == v->live_tip_hash);
    BOOST_CHECK_EQUAL(v->live_tip, x->nHeight - 1);
    record->stop();
}

BOOST_AUTO_TEST_CASE(concurrent_readers)
{
    std::shared_ptr<Record> record = Start();
    Problems problems;
    std::atomic<bool> done{false};
    std::atomic<uint64_t> consistent{0};
    std::vector<std::thread> readers;
    for (int i = 0; i < 8; ++i) {
        readers.emplace_back([&, i] {
            while (!done) {
                const VisibilityRef v = record->getVisibility();
                Problems found;
                RowRequest request;
                request.older = i % 2 == 1;
                request.from = request.older ? ROW_KEY_AFTER_ALL : ROW_KEY_BEFORE_ALL;
                request.max_rows = 2000;
                request.visibility = v;
                const RowBatch batch = record->readRows(request);
                if (batch.failed) found.Add("a read failed");
                for (const RowView& row : batch.rows) {
                    std::vector<unsigned char> bytes;
                    if (record->readScript(row.key, 0, row.script_size, bytes, v) == ReadResult::FAILED) found.Add("a script read failed");
                    TxView view;
                    if (record->readTransaction({row.key.height, row.txpos}, 1 << 20, ALL_SPENT, view, v) == ReadResult::FAILED) found.Add("a transaction read failed");
                }
                const CBlockIndex* tip = WITH_LOCK(cs_main, return v->live_tip < 0 ? nullptr : LookupBlockIndex(v->live_tip_hash));
                if (tip) CheckHolds(*record, v, tip, found);
                // What was read describes the snapshot only while nothing was removed meanwhile.
                if (record->getRemovals() == v->removals) {
                    ++consistent;
                    for (const std::string& problem : found.List()) problems.Add(problem);
                } else if (batch.failed) {
                    problems.Add("a read failed");
                }
            }
        });
    }
    for (int round = 0; round < 6; ++round) {
        const CBlockIndex* first = Mine({Message({OpReturn(strprintf("r%d", round)), Script(MakeScript(5000 + round, 0x40 + round))})});
        Mine({Message({OpReturn(strprintf("s%d", round))})});
        Invalidate(first);
        Mine({Message({OpReturn(strprintf("t%d", round))})});
        Mine({Message({OpReturn(strprintf("u%d", round))})});
    }
    Catch(*record);
    BOOST_CHECK(WaitUntil([&] { return consistent > 20; }));
    done = true;
    for (std::thread& reader : readers) reader.join();
    BOOST_CHECK_EQUAL(record->getStatus().read_errors, 0U);
    record->stop();
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
}

BOOST_AUTO_TEST_CASE(long_script_pieces)
{
    std::shared_ptr<Record> record = Start();
    const std::vector<size_t> sizes{SCRIPT_HEAD_SIZE, SCRIPT_HEAD_SIZE + 1, SCRIPT_PIECE_SIZE, SCRIPT_PIECE_SIZE + 1};
    std::vector<CScript> scripts;
    for (size_t i = 0; i < sizes.size(); ++i) scripts.push_back(Script(MakeScript(sizes[i], -1, uint32_t(i))));
    const CMutableTransaction several = Message(scripts);
    const CBlockIndex* a = Mine({several});
    const CScript largest = Script(MakeScript(998000, -1, 99));
    const TestCoin coin = Take();
    const CMutableTransaction big = Spend({coin}, {CTxOut(0, largest), CTxOut(coin.value - 100000, m_script)});
    const CBlockIndex* b = Mine({big});
    Catch(*record);
    std::vector<std::pair<RowKey, CScript>> rows;
    for (size_t i = 0; i < scripts.size(); ++i) rows.emplace_back(RowKey{a->nHeight, uint32_t(i)}, scripts[i]);
    rows.emplace_back(RowKey{b->nHeight, 0}, largest);
    for (const auto& entry : rows) {
        const CScript& script = entry.second;
        RowView row;
        BOOST_REQUIRE(record->readRow(entry.first, row, nullptr) == ReadResult::FOUND);
        BOOST_CHECK_EQUAL(row.script_size, script.size());
        BOOST_CHECK_EQUAL(row.script_prefix.size(), std::min<size_t>(script.size(), SCRIPT_HEAD_SIZE));
        BOOST_CHECK(std::equal(row.script_prefix.begin(), row.script_prefix.end(), script.begin()));
        std::vector<unsigned char> bytes;
        BOOST_REQUIRE(record->readScript(entry.first, 0, script.size(), bytes, nullptr) == ReadResult::FOUND);
        BOOST_CHECK(CScript(bytes.begin(), bytes.end()) == script);
        // By pieces, across every boundary of the head and of the pieces.
        const size_t size = script.size();
        for (const size_t offset : {size_t{0}, size_t{1}, size_t{4095}, size_t{4096}, size_t{4097}, size_t{65535}, size_t{65536}, size_t{65537}, size - 1, size}) {
            for (const size_t length : {size_t{1}, size_t{2}, size_t{4096}, size_t{70000}}) {
                BOOST_REQUIRE(record->readScript(entry.first, offset, length, bytes, nullptr) == ReadResult::FOUND);
                const size_t from = std::min(offset, size);
                const size_t to = std::min(size, offset + length);
                BOOST_CHECK(bytes == std::vector<unsigned char>(script.begin() + from, script.begin() + to));
            }
        }
    }
    // The transactions read whole hash to their txids.
    for (const auto& tx : {std::make_pair(a, several.GetHash()), std::make_pair(b, big.GetHash())}) {
        TxView view;
        BOOST_REQUIRE(record->readTransaction({tx.first->nHeight, 1}, MAX_OUTPUT_SCRIPT_SIZE, ALL_SPENT, view, nullptr) == ReadResult::FOUND);
        CMutableTransaction rebuilt;
        BOOST_REQUIRE(view.ToMutableTransaction(rebuilt));
        BOOST_CHECK(rebuilt.GetHash() == tx.second);
        BOOST_CHECK(view.txid == tx.second);
        // Read with the heads only, it cannot be rebuilt.
        BOOST_REQUIRE(record->readTransaction({tx.first->nHeight, 1}, SCRIPT_HEAD_SIZE, ALL_SPENT, view, nullptr) == ReadResult::FOUND);
        BOOST_CHECK(!view.ToMutableTransaction(rebuilt));
    }
    record->stop();
    // A script longer than its head lies in pieces of 65,536 bytes; the others in no piece.
    const size_t pieces = 1 + 1 + 2 + (998000 + SCRIPT_PIECE_SIZE - 1) / SCRIPT_PIECE_SIZE;
    BOOST_CHECK_EQUAL(CountPrefix(Keys(m_path), 's'), pieces);
}

BOOST_AUTO_TEST_CASE(newest_first_exact)
{
    std::atomic<uint64_t> row_reads{0};
    RecordTestHooks hooks;
    hooks.on_read = [&](uint8_t p, bool worker) {
        if (!worker && p == 'r') ++row_reads;
    };
    std::shared_ptr<Record> record = Start(hooks);
    // Around the rows a page returns: a transaction of 150 rows, blocks of one row, transactions of 40 rows, and
    // rows of 3,000 bytes; and covered heights without rows.
    std::vector<CScript> many;
    for (int i = 0; i < 150; ++i) many.push_back(OpReturn(strprintf("many %d", i)));
    Mine({Message(many)});
    for (int i = 0; i < 3; ++i) Mine({Message({OpReturn(strprintf("one %d", i))})});
    Mine();
    std::vector<CMutableTransaction> forty;
    for (int t = 0; t < 3; ++t) {
        std::vector<CScript> scripts;
        for (int i = 0; i < 40; ++i) scripts.push_back(OpReturn(strprintf("forty %d %d", t, i)));
        forty.push_back(Message(scripts));
    }
    Mine(forty);
    std::vector<CScript> wide;
    for (int i = 0; i < 70; ++i) wide.push_back(Script(MakeScript(3000, -1, uint32_t(i))));
    Mine({Message(wide)});
    Mine();
    Catch(*record);
    // Who paid for a row counts in the size of a page, and is looked up after the row's block was written.
    std::vector<RowView> all;
    BOOST_REQUIRE(WaitUntil([&] {
        all = AllRows(*record, false);
        return std::none_of(all.begin(), all.end(), [](const RowView& row) { return row.tx.paid_by_kind == PaidByKind::PENDING; });
    }));
    BOOST_REQUIRE_EQUAL(all.size(), 150U + 3 + 120 + 70);
    for (size_t i = 1; i < all.size(); ++i) BOOST_CHECK(all[i - 1].key < all[i].key);
    const std::vector<RowView> reversed = AllRows(*record, true);
    BOOST_REQUIRE_EQUAL(reversed.size(), all.size());
    for (size_t i = 0; i < all.size(); ++i) {
        BOOST_CHECK(reversed[all.size() - 1 - i].key == all[i].key);
        BOOST_CHECK(reversed[all.size() - 1 - i].tx.txid == all[i].tx.txid);
    }

    // Every page, in either order, from every kind of position: what it returns, and what it reads besides.
    std::vector<RowKey> starts{ROW_KEY_BEFORE_ALL, ROW_KEY_AFTER_ALL};
    for (const size_t i : {size_t{0}, size_t{1}, size_t{70}, size_t{149}, size_t{150}, size_t{152}, size_t{170}, size_t{200}, size_t{272}, size_t{300}, all.size() - 1}) {
        starts.push_back(all[i].key);
    }
    for (const bool older : {false, true}) {
        for (const RowKey& from : starts) {
            for (const size_t k : {size_t{1}, size_t{2}, size_t{63}, size_t{64}, size_t{65}, size_t{100}, size_t{200}, size_t{1000}}) {
                for (const size_t max_bytes : {std::numeric_limits<size_t>::max(), size_t{10000}}) {
                    RowRequest request;
                    request.from = from;
                    request.older = older;
                    request.max_rows = k;
                    request.max_bytes = max_bytes;
                    row_reads = 0;
                    const RowBatch batch = record->readRows(request);
                    BOOST_REQUIRE(!batch.failed);
                    // Exactly the rows after (or before) the position, in order.
                    std::vector<RowView> expected;
                    for (const RowView& row : all) {
                        if (older ? row.key < from : from < row.key) expected.push_back(row);
                    }
                    if (older) std::reverse(expected.begin(), expected.end());
                    size_t bytes = 0;
                    size_t want = 0;
                    const auto cost = [&](size_t i) { return expected[i].script_prefix.size() + expected[i].tx.paid_by.size(); };
                    while (want < expected.size() && want < k && (want == 0 || bytes + cost(want) <= max_bytes)) {
                        bytes += cost(want);
                        ++want;
                    }
                    BOOST_REQUIRE_EQUAL(batch.rows.size(), want);
                    for (size_t i = 0; i < want; ++i) BOOST_CHECK(batch.rows[i].key == expected[i].key && batch.rows[i].tx.txid == expected[i].tx.txid);
                    // The end is told when the page found it; a page that stops at its count does not look further.
                    if (want < expected.size()) BOOST_CHECK(!batch.end);
                    if (want == expected.size() && want < k) BOOST_CHECK(batch.end);
                    // The reads beyond the rows returned: the rest of a range a page stops in, and one first row
                    // for each range that begins inside a transaction (each block begins a range).
                    std::set<int32_t> heights;
                    for (const RowView& row : batch.rows) heights.insert(row.key.height);
                    const uint64_t ranges = (want + READ_RANGE_ROWS - 1) / READ_RANGE_ROWS + heights.size();
                    BOOST_CHECK_MESSAGE(row_reads <= want + 63 + ranges,
                                        "order " << older << " k " << k << ": " << row_reads << " reads for " << want << " rows");
                }
            }
        }
    }
    // Paging with the position returned gives every row once.
    for (const bool older : {false, true}) {
        RowRequest request;
        request.from = older ? ROW_KEY_AFTER_ALL : ROW_KEY_BEFORE_ALL;
        request.older = older;
        request.max_rows = 7;
        std::vector<RowView> paged;
        while (true) {
            const RowBatch batch = record->readRows(request);
            paged.insert(paged.end(), batch.rows.begin(), batch.rows.end());
            request.from = batch.next;
            if (batch.end) break;
        }
        BOOST_REQUIRE_EQUAL(paged.size(), all.size());
        for (size_t i = 0; i < all.size(); ++i) BOOST_CHECK(paged[older ? all.size() - 1 - i : i].key == all[i].key);
    }
    // Heights asked for bound a read in both directions.
    RowRequest request;
    request.heights = {all[200].key.height, all[200].key.height};
    request.max_rows = 1000;
    row_reads = 0;
    BOOST_CHECK_EQUAL(record->readRows(request).rows.size(), 120U);
    BOOST_CHECK(row_reads <= 120U);
    request.older = true;
    request.from = ROW_KEY_AFTER_ALL;
    row_reads = 0;
    BOOST_CHECK_EQUAL(record->readRows(request).rows.size(), 120U);
    BOOST_CHECK(row_reads <= 120U + 3);
    record->stop();
}

BOOST_AUTO_TEST_CASE(reader_error_is_counted)
{
    std::atomic<int> reader_failures{0};
    std::atomic<bool> worker_fails{false};
    std::atomic<int> worker_row_reads{0};
    RecordTestHooks hooks;
    hooks.on_read = [&](uint8_t p, bool worker) {
        if (p != 'r') return;
        if (worker) {
            ++worker_row_reads;
            if (worker_fails) throw dbwrapper_error("injected");
        } else if (reader_failures > 0) {
            --reader_failures;
            throw dbwrapper_error("injected");
        }
    };
    std::shared_ptr<Record> record = Start(hooks);
    const CBlockIndex* index = Mine({Message({OpReturn("read")})});
    Catch(*record);
    BOOST_REQUIRE(WaitUntil([&] {
        RowView row;
        return record->readRow({index->nHeight, 0}, row, nullptr) == ReadResult::FOUND && row.tx.paid_by_kind != PaidByKind::PENDING;
    }));
    // A read that fails once: the call gets the failure and the count grows; the worker's own read of the key
    // works, so the record goes on.
    const int worker_reads = worker_row_reads;
    reader_failures = 1;
    RowView row;
    BOOST_CHECK(record->readRow({index->nHeight, 0}, row, nullptr) == ReadResult::FAILED);
    BOOST_CHECK_EQUAL(record->getStatus().read_errors, 1U);
    BOOST_CHECK(WaitUntil([&] { return worker_row_reads > worker_reads; }));
    BOOST_CHECK(record->readRow({index->nHeight, 0}, row, nullptr) == ReadResult::FOUND);
    const int before_two = worker_row_reads;
    reader_failures = 1;
    const RowBatch batch = record->readRows(RowRequest());
    BOOST_CHECK(batch.failed);
    BOOST_CHECK_EQUAL(record->getStatus().read_errors, 2U);
    std::vector<unsigned char> bytes;
    reader_failures = 1;
    BOOST_CHECK(record->readScript({index->nHeight, 0}, 0, 10, bytes, nullptr) == ReadResult::FAILED);
    BOOST_CHECK_EQUAL(record->getStatus().read_errors, 3U);
    // The worker has made both reads again, each reading the row, and they worked.
    BOOST_CHECK(WaitUntil([&] { return worker_row_reads >= before_two + 2; }));
    BOOST_CHECK(record->getStatus().state == State::BACKFILLING);
    // A read that fails again when the worker reads the key: the record fails, with READ_FAILED.
    worker_fails = true;
    reader_failures = 1;
    BOOST_CHECK(record->readRow({index->nHeight, 0}, row, nullptr) == ReadResult::FAILED);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
    BOOST_CHECK(record->getStatus().reason == FailReason::READ_FAILED);
    BOOST_CHECK_EQUAL(record->getStatus().read_errors, 4U);
    // What it holds stays readable.
    worker_fails = false;
    BOOST_CHECK(record->readRow({index->nHeight, 0}, row, nullptr) == ReadResult::FOUND);
    record->stop();
}

BOOST_AUTO_TEST_CASE(rows_from_mweb_vectors)
{
    const UniValue vectors = Vectors();
    const int first_mweb = vectors["first_mweb_height"].get_int();
    size_t rows_seen = 0;
    for (const UniValue& entry : vectors["blocks"].getValues()) {
        const std::shared_ptr<CBlock> block = VectorBlock(entry);
        const bool mweb = entry["height"].get_int() >= first_mweb;
        BOOST_CHECK_EQUAL(entry["mweb"].get_bool(), mweb);
        // A block of MWEB ends with its integrating transaction and carries the extension block.
        BOOST_CHECK_EQUAL(block->vtx.back()->IsHogEx(), mweb);
        BOOST_CHECK_EQUAL(!block->mweb_block.IsNull(), mweb);
        const std::shared_ptr<BlockRows> rows = ReadBlockRows(*block, block->GetHash());
        const std::vector<UniValue>& expected = entry["rows"].getValues();
        BOOST_REQUIRE_EQUAL(rows ? rows->rows.size() : 0, expected.size());
        if (!rows) continue;
        rows_seen += rows->rows.size();
        for (size_t i = 0; i < expected.size(); ++i) {
            const Row& row = rows->rows[i];
            BOOST_CHECK_EQUAL(row.txpos, uint32_t(expected[i]["txpos"].get_int()));
            BOOST_CHECK_EQUAL(row.vout, uint32_t(expected[i]["vout"].get_int()));
            BOOST_CHECK_EQUAL(row.value, expected[i]["value"].get_int64());
            BOOST_CHECK_EQUAL(HexStr(WholeScript(*rows, i)), expected[i]["script"].get_str());
        }
        // The transactions with rows, their kinds, and the coins they spend from the block's undo data.
        const CBlockUndo undo = VectorUndo(entry);
        BOOST_CHECK_EQUAL(undo.vtxundo.size(), block->vtx.size() - 1);
        const std::vector<UniValue>& txs = entry["txs"].getValues();
        BOOST_REQUIRE_EQUAL(rows->txs.size(), txs.size());
        for (size_t t = 0; t < txs.size(); ++t) {
            const uint32_t txpos = rows->txs[t].first;
            TxRecord record = rows->txs[t].second;
            BOOST_CHECK_EQUAL(txpos, uint32_t(txs[t]["txpos"].get_int()));
            BOOST_CHECK_EQUAL(record.txid.GetHex(), txs[t]["txid"].get_str());
            BOOST_CHECK_EQUAL(bool(record.tx_flags & TX_COINBASE), txs[t]["coinbase"].get_bool());
            BOOST_CHECK_EQUAL(bool(record.tx_flags & TX_HOGEX), txs[t]["hogex"].get_bool());
            BOOST_CHECK_EQUAL(bool(record.tx_flags & TX_HAS_PEGIN), txs[t]["pegin"].get_bool());
            // A confirmed transaction has no MWEB part: the miner left it in the extension block.
            BOOST_CHECK(!(record.tx_flags & TX_HAS_MWEB));
            Row first = *std::find_if(rows->rows.begin(), rows->rows.end(), [&](const Row& r) { return r.txpos == txpos && r.IsFirst(); });
            const std::vector<Coin>* coins = txpos == 0 ? nullptr : &undo.vtxundo.at(txpos - 1).vprevout;
            ResolveSpentCoins(record, first.brief, coins);
            const std::vector<UniValue>& inputs = txs[t]["inputs"].getValues();
            if (record.tx_flags & TX_COINBASE) {
                BOOST_CHECK(first.brief.paid_by_kind == PaidByKind::COINBASE);
                BOOST_CHECK(record.vin[0].spent_state == SpentState::NONE);
                continue;
            }
            BOOST_REQUIRE_EQUAL(record.vin.size(), inputs.size());
            CAmount in = 0;
            for (size_t i = 0; i < inputs.size(); ++i) {
                BOOST_REQUIRE(record.vin[i].spent_state == SpentState::KNOWN);
                BOOST_CHECK_EQUAL(record.vin[i].coin.out.nValue, inputs[i]["value"].get_int64());
                BOOST_CHECK_EQUAL(HexStr(record.vin[i].coin.out.scriptPubKey), inputs[i]["script"].get_str());
                BOOST_CHECK_EQUAL(int(record.vin[i].coin.nHeight), inputs[i]["height"].get_int());
                BOOST_CHECK_EQUAL(bool(record.vin[i].coin.fCoinBase), inputs[i]["coinbase"].get_bool());
                in += inputs[i]["value"].get_int64();
            }
            BOOST_CHECK(first.brief.paid_by_kind == PaidByKind::SCRIPT);
            BOOST_CHECK_EQUAL(HexStr(first.brief.paid_by), inputs[0]["script"].get_str());
            BOOST_CHECK_EQUAL(first.brief.fee, in - block->vtx[txpos]->GetValueOut());
        }
    }
    BOOST_CHECK_EQUAL(rows_seen, 7U);

    // The integrating transaction of a block with a peg-out, given an OP_RETURN script for it: a row paid by the
    // integrating transaction, whose coins are known and whose fee is not computed.
    const UniValue& pegout = vectors["blocks"][4];
    const std::shared_ptr<CBlock> block = VectorBlock(pegout);
    CMutableTransaction hogex(*block->vtx.back());
    BOOST_REQUIRE(hogex.m_hogEx);
    BOOST_REQUIRE(hogex.vout.size() >= 2);
    hogex.vout[1].scriptPubKey = OpReturn("pegged out");
    block->vtx.back() = MakeTransactionRef(hogex);
    std::shared_ptr<BlockRows> rows = ReadBlockRows(*block, block->GetHash());
    BOOST_REQUIRE(rows);
    BOOST_REQUIRE_EQUAL(rows->rows.size(), 1U);
    BOOST_CHECK_EQUAL(rows->rows[0].txpos, block->vtx.size() - 1);
    BOOST_CHECK(rows->rows[0].brief.paid_by_kind == PaidByKind::HOGEX);
    TxRecord record = rows->txs[0].second;
    BOOST_CHECK(record.tx_flags & TX_HOGEX);
    TxBrief brief = rows->rows[0].brief;
    const CBlockUndo undo = VectorUndo(pegout);
    ResolveSpentCoins(record, brief, &undo.vtxundo.back().vprevout);
    BOOST_CHECK(brief.paid_by_kind == PaidByKind::HOGEX);
    BOOST_CHECK(record.vin[0].spent_state == SpentState::KNOWN);
    BOOST_CHECK_EQUAL(brief.fee, -1);

    // A transaction with a peg-in output and a row: its fee is not computed either.
    const CScript pegin = CScript() << OP_9 << std::vector<unsigned char>(32, 0x77);
    BOOST_REQUIRE(pegin.IsMWEBPegin());
    const std::shared_ptr<const CBlock> with_pegin = LooseBlock({CTxOut(1000, pegin), CTxOut(0, OpReturn("in"))});
    rows = ReadBlockRows(*with_pegin, with_pegin->GetHash());
    BOOST_REQUIRE(rows);
    record = rows->txs[0].second;
    brief = rows->rows[0].brief;
    BOOST_CHECK(record.tx_flags & TX_HAS_PEGIN);
    const std::vector<Coin> coins{Coin(CTxOut(5000, CScript() << OP_TRUE), 1, false, false)};
    ResolveSpentCoins(record, brief, &coins);
    BOOST_CHECK(brief.paid_by_kind == PaidByKind::SCRIPT);
    BOOST_CHECK_EQUAL(brief.fee, -1);
}

BOOST_AUTO_TEST_CASE(txrecord_hashes_to_txid)
{
    // Every transaction record of the MWEB vectors (legacy, wrapped and native segwit inputs, a coinbase, an MWEB
    // block's transactions, an integrating transaction given a row), stored and read back, hashes to its txid.
    const UniValue vectors = Vectors();
    size_t records = 0;
    for (const UniValue& entry : vectors["blocks"].getValues()) {
        std::shared_ptr<CBlock> block = VectorBlock(entry);
        if (block->vtx.back()->IsHogEx()) {
            CMutableTransaction hogex(*block->vtx.back());
            hogex.vout.emplace_back(0, OpReturn("a row of the integrating transaction"));
            block->vtx.back() = MakeTransactionRef(hogex);
        }
        const std::shared_ptr<BlockRows> rows = ReadBlockRows(*block, block->GetHash());
        if (!rows) continue;
        for (const auto& tx : rows->txs) {
            BOOST_CHECK(Rebuild(tx.second, *rows).GetHash() == block->vtx[tx.first]->GetHash());
            ++records;
        }
    }
    BOOST_CHECK(records >= 9);

    // And through the running record, for transactions of the chain.
    std::shared_ptr<Record> record = Start();
    const TestCoin one = Take();
    const TestCoin two = Take();
    const CMutableTransaction both = Spend({one, two}, {CTxOut(0, OpReturn("x")), CTxOut(one.value + two.value - 5000, m_script), CTxOut(0, OpReturn("y"))});
    const CBlockIndex* index = Mine({both}, {CTxOut(0, OpReturn("coinbase"))});
    Catch(*record);
    const std::shared_ptr<const CBlock> block = WITH_LOCK(m_blocks_mutex, return m_blocks.at(index->GetBlockHash()));
    for (const uint32_t txpos : {0U, 1U}) {
        TxView view;
        BOOST_REQUIRE(record->readTransaction({index->nHeight, txpos}, MAX_OUTPUT_SCRIPT_SIZE, ALL_SPENT, view, nullptr) == ReadResult::FOUND);
        CMutableTransaction rebuilt;
        BOOST_REQUIRE(view.ToMutableTransaction(rebuilt));
        BOOST_CHECK(rebuilt.GetHash() == block->vtx[txpos]->GetHash());
        BOOST_CHECK(view.block_hash == index->GetBlockHash());
    }
    record->stop();
}

BOOST_AUTO_TEST_CASE(mweb_blocks_reorg)
{
    // The MWEB vectors given to the record as blocks after the chain's tip, then a reorganisation back to the
    // block before MWEB and the same blocks again.
    const UniValue vectors = Vectors();
    std::shared_ptr<Record> record = Start();
    std::vector<std::pair<const CBlockIndex*, std::shared_ptr<CBlock>>> chain;
    const CBlockIndex* prev = Tip();
    for (const UniValue& entry : vectors["blocks"].getValues()) {
        const std::shared_ptr<CBlock> block = VectorBlock(entry);
        chain.emplace_back(Fake(prev, block->GetHash()), block);
        prev = chain.back().first;
    }
    const auto expected_rows = [&](size_t i) { return vectors["blocks"][i]["rows"].size(); };
    const auto check_all = [&](size_t connected) {
        for (size_t i = 0; i < chain.size(); ++i) {
            BOOST_CHECK_EQUAL(RowsAt(*record, chain[i].first->nHeight).size(), i < connected ? expected_rows(i) : 0U);
        }
    };
    for (const auto& block : chain) record->BlockConnected(block.second, block.first);
    Catch(*record, chain.back().first);
    check_all(chain.size());
    const uint256 txid = chain[2].second->vtx[1]->GetHash();
    TxKey key;
    BOOST_CHECK(record->findTransaction(txid, key, nullptr) == ReadResult::FOUND);
    size_t first_mweb = 0;
    while (!chain[first_mweb].second->vtx.back()->IsHogEx()) ++first_mweb;
    for (size_t i = chain.size(); i-- > first_mweb;) record->BlockDisconnected(chain[i].second, chain[i].first);
    Catch(*record, chain[first_mweb - 1].first);
    check_all(first_mweb);
    BOOST_CHECK(record->findTransaction(txid, key, nullptr) == ReadResult::NOT_FOUND);
    for (size_t i = first_mweb; i < chain.size(); ++i) record->BlockConnected(chain[i].second, chain[i].first);
    Catch(*record, chain.back().first);
    check_all(chain.size());
    BOOST_CHECK(record->findTransaction(txid, key, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(key == TxKey({chain[2].first->nHeight, 1}));
    // The blocks have no undo data here: their coins are not available, and the record goes on.
    BOOST_CHECK(WaitUntil([&] {
        RowView row;
        return record->readRow({chain[2].first->nHeight, 0}, row, nullptr) == ReadResult::FOUND && row.tx.paid_by_kind == PaidByKind::UNAVAILABLE;
    }));
    BOOST_CHECK(record->getStatus().state == State::BACKFILLING);
    record->stop();
}

BOOST_AUTO_TEST_CASE(damaged_rows)
{
    // Rows in a table file of the database whose bytes are damaged: a reader's scan and the worker's read of the
    // same place both fail, so the record fails with READ_FAILED; the node goes on.
    std::shared_ptr<Record> record = Start();
    const CBlockIndex* first = nullptr;
    for (int b = 0; b < 3; ++b) {
        std::vector<CScript> scripts;
        for (int i = 0; i < 200; ++i) scripts.push_back(Script(MakeScript(4000, -1, uint32_t(b * 1000 + i))));
        const CBlockIndex* index = Mine({Message(scripts)});
        if (!first) first = index;
    }
    Catch(*record);
    // Until the database has moved the rows from its log into a table file, which its manifest then lists.
    BOOST_REQUIRE(WaitUntil([&] {
        for (fs::directory_iterator it(m_path), end; it != end; ++it) {
            if (it->path().filename().string().compare(0, 9, "MANIFEST-") == 0 && fs::file_size(it->path()) > 100) return true;
        }
        return false;
    }));
    record->stop();
    // The largest table file holds the rows; damage the middle of it.
    fs::path table;
    uintmax_t size = 0;
    for (fs::directory_iterator it(m_path), end; it != end; ++it) {
        if (it->path().extension() == ".ldb" && fs::file_size(it->path()) > size) {
            table = it->path();
            size = fs::file_size(table);
        }
    }
    BOOST_REQUIRE_MESSAGE(size > 1000000, "no table file of the rows");
    {
        std::fstream file(table.string(), std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(size / 2);
        const std::string junk(4096, '\x5a');
        file.write(junk.data(), junk.size());
    }
    record = Start();
    BOOST_REQUIRE(record->getStatus().state == State::BACKFILLING);
    const RowBatch batch = record->readRows(RowRequest{ROW_KEY_BEFORE_ALL, false, {0, std::numeric_limits<int32_t>::max()}, 1000, SCRIPT_HEAD_SIZE, std::numeric_limits<size_t>::max(), nullptr});
    BOOST_CHECK(batch.failed);
    BOOST_CHECK(batch.rows.size() < 600);
    BOOST_CHECK(record->getStatus().read_errors >= 1);
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
    BOOST_CHECK(record->getStatus().reason == FailReason::READ_FAILED);
    Mine();
    record->stop();
    // The worker meets the damage itself when the blocks are disconnected and it erases their rows.
    record = Start();
    BOOST_REQUIRE(record->getStatus().state == State::BACKFILLING);
    Invalidate(first);
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
    BOOST_CHECK(record->getStatus().reason == FailReason::READ_FAILED);
    BOOST_CHECK_EQUAL(record->getStatus().read_errors, 0U);
    record->stop();
}

BOOST_AUTO_TEST_CASE(lost_keys)
{
    // Keys missing from the database, as a scan meets them when a part of a table file cannot be read: a block
    // entry, a block's last row; and a row more than its block entry counts. Reads in either order fail, and so
    // does the worker's own read of the same heights, so the record fails with READ_FAILED.
    std::shared_ptr<Record> record = Start();
    std::vector<const CBlockIndex*> blocks;
    for (int i = 0; i < 4; ++i) blocks.push_back(Mine({Message({OpReturn(strprintf("lost %d a", i)), OpReturn(strprintf("lost %d b", i))})}));
    Catch(*record);
    BOOST_REQUIRE(WaitUntil([&] {
        RowView row;
        return record->readRow({blocks[0]->nHeight, 0}, row, nullptr) == ReadResult::FOUND && row.tx.paid_by_kind != PaidByKind::PENDING;
    }));
    record->stop();
    struct Raw {
        std::vector<unsigned char> bytes;
        void Unserialize(CDataStream& s)
        {
            bytes.resize(s.size());
            if (!bytes.empty()) s.read((char*)bytes.data(), bytes.size());
        }
        void Serialize(CDataStream& s) const { s.write((const char*)bytes.data(), bytes.size()); }
    };
    const auto both_orders_fail = [&](Record& r) {
        for (const bool older : {false, true}) {
            RowRequest request;
            request.older = older;
            request.from = older ? ROW_KEY_AFTER_ALL : ROW_KEY_BEFORE_ALL;
            request.max_rows = 1000;
            BOOST_CHECK_MESSAGE(r.readRows(request).failed, "order " << older);
        }
    };
    // A block entry missing: its rows are there without it.
    const HeightKey entry{'b', blocks[1]->nHeight};
    Raw saved;
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Read(entry, saved));
        BOOST_REQUIRE(db.Erase(entry));
    }
    record = Start();
    both_orders_fail(*record);
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
    BOOST_CHECK(record->getStatus().reason == FailReason::READ_FAILED);
    record->stop();
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Write(entry, saved));
    }
    // A row more than its block's entry counts.
    const RowDbKey extra(RowKey{blocks[3]->nHeight, 2});
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Read(RowDbKey(RowKey{blocks[3]->nHeight, 1}), saved));
        BOOST_REQUIRE(db.Write(extra, saved));
    }
    record = Start();
    both_orders_fail(*record);
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
    record->stop();
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Erase(extra));
    }
    // A block's last row missing: the reads fail, and the worker's erase of the height when its block is
    // disconnected fails too.
    const RowDbKey last(RowKey{blocks[2]->nHeight, 1});
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Erase(last));
    }
    record = Start();
    std::vector<RowView> before = RowsAt(*record, blocks[1]->nHeight);
    BOOST_CHECK_EQUAL(before.size(), 2U);
    RowRequest request;
    request.from = {blocks[2]->nHeight - 1, NO_N};
    request.heights = {blocks[2]->nHeight, blocks[2]->nHeight};
    BOOST_CHECK(record->readRows(request).failed);
    record->stop();
    record = Start();
    Invalidate(blocks[2]);
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
    BOOST_CHECK(record->getStatus().reason == FailReason::READ_FAILED);
    BOOST_CHECK_EQUAL(record->getStatus().read_errors, 0U);
    record->stop();
}

BOOST_AUTO_TEST_CASE(publish_after_write)
{
    // A reader that reads a height the moment it becomes visible finds all of its block's rows: the worker writes a
    // batch before it publishes what readers may see. Blocks of large rows, so that each write takes a while.
    std::shared_ptr<Record> record = Start();
    const int blocks = 3;
    const size_t per_block = 250;
    std::vector<std::shared_ptr<const CBlock>> made;
    std::vector<const CBlockIndex*> indexes;
    const CBlockIndex* prev = Tip();
    for (int b = 0; b < blocks; ++b) {
        std::vector<CTxOut> outputs;
        for (size_t i = 0; i < per_block; ++i) outputs.emplace_back(0, Script(MakeScript(60000, -1, uint32_t(b * 1000 + i))));
        made.push_back(LooseBlock(outputs));
        indexes.push_back(Fake(prev, made.back()->GetHash()));
        prev = indexes.back();
    }
    std::atomic<bool> done{false};
    std::atomic<int> seen{0}, wrong{0};
    std::thread reader([&] {
        int32_t last = record->getVisibility()->live_tip;
        while (!done) {
            const VisibilityRef v = record->getVisibility();
            if (v->live_tip == last) continue;
            last = v->live_tip;
            if (!v->IsVisible(last)) continue;
            RowRequest request;
            request.from = {last - 1, NO_N};
            request.heights = {last, last};
            request.max_rows = 100000;
            request.max_bytes = std::numeric_limits<size_t>::max();
            request.visibility = v;
            const RowBatch batch = record->readRows(request);
            ++seen;
            // Fewer rows, while nothing was removed: the snapshot was ahead of the database.
            if ((batch.failed || batch.rows.size() != per_block) && record->getRemovals() == v->removals) ++wrong;
        }
    });
    for (int b = 0; b < blocks; ++b) record->BlockConnected(made[b], indexes[b]);
    BOOST_CHECK(WaitUntil([&] { return record->getVisibility()->live_tip_hash == prev->GetBlockHash(); }, Ms{120000}));
    BOOST_CHECK(WaitUntil([&] { return seen > 0; }));
    done = true;
    reader.join();
    record->stop();
    BOOST_CHECK_EQUAL(wrong.load(), 0);
}

BOOST_AUTO_TEST_CASE(confirm_makes_the_same_read)
{
    // A transaction read that fails on a piece of a script the database lacks: the call fails and is counted, and
    // the worker's own read, the same read, fails too, so the record fails with READ_FAILED.
    std::shared_ptr<Record> record = Start();
    const CBlockIndex* a = Mine({Message({Script(MakeScript(5000, 0x41))})});
    Catch(*record);
    BOOST_REQUIRE(WaitUntil([&] {
        RowView row;
        return record->readRow({a->nHeight, 0}, row, nullptr) == ReadResult::FOUND && row.tx.paid_by_kind != PaidByKind::PENDING;
    }));
    record->stop();
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Exists(PieceDbKey(RowKey{a->nHeight, 0}, 0)));
        BOOST_REQUIRE(db.Erase(PieceDbKey(RowKey{a->nHeight, 0}, 0)));
    }
    record = Start();
    RowView row;
    BOOST_CHECK(record->readRow({a->nHeight, 0}, row, nullptr) == ReadResult::FOUND);
    TxView view;
    BOOST_CHECK(record->readTransaction({a->nHeight, 1}, MAX_OUTPUT_SCRIPT_SIZE, ALL_SPENT, view, nullptr) == ReadResult::FAILED);
    BOOST_CHECK_EQUAL(record->getStatus().read_errors, 1U);
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
    BOOST_CHECK(record->getStatus().reason == FailReason::READ_FAILED);
    record->stop();
}

BOOST_AUTO_TEST_CASE(listener_throws)
{
    // A listener that throws, on the worker's thread and on that of a validation callback in which the record fails:
    // its exception goes no further, the record goes on as before, and so does the node.
    std::atomic<bool> fail_callback{false};
    RecordTestHooks hooks;
    hooks.in_block_connected = [&] {
        if (fail_callback) throw std::runtime_error("a fault of the record's");
    };
    std::shared_ptr<Record> record = Start(hooks);
    std::atomic<int> calls{0};
    std::unique_ptr<interfaces::Handler> handler = record->handleChanged([&](const RecordChange&) {
        ++calls;
        throw std::runtime_error("a listener's");
    });
    const CBlockIndex* a = Mine({Message({OpReturn("a")})});
    Catch(*record);
    BOOST_CHECK(WaitUntil([&] { return calls > 0; }));
    BOOST_CHECK_EQUAL(RowsAt(*record, a->nHeight).size(), 1U);
    BOOST_CHECK(record->getStatus().state == State::BACKFILLING);
    // The record fails in a callback that the test makes itself: nothing leaves it.
    fail_callback = true;
    const std::shared_ptr<const CBlock> block = LooseBlock({CTxOut(0, OpReturn("b"))});
    const int before = calls;
    bool escaped = false;
    try {
        record->BlockConnected(block, Fake(Tip(), block->GetHash()));
    } catch (...) {
        escaped = true;
    }
    BOOST_CHECK(!escaped);
    BOOST_CHECK(record->getStatus().state == State::FAILED);
    BOOST_CHECK(calls > before);
    fail_callback = false;
    Mine();
    handler->disconnect();
    record->stop();
}

BOOST_AUTO_TEST_CASE(listener_lets_go)
{
    // A listener that calls the record's stop() and then lets go of the last reference to the record, on the worker's
    // thread: the stop does nothing, and the record is not destroyed under its worker, which ends by itself.
    std::shared_ptr<Record> record = Start();
    Mine({Message({OpReturn("a")})});
    Catch(*record);
    std::weak_ptr<Record> weak = record;
    Record* raw = record.get();
    auto holder = std::make_shared<std::shared_ptr<Record>>(std::move(record));
    std::atomic<bool> called{false}, gone_in_call{false};
    std::unique_ptr<interfaces::Handler> handler = raw->handleChanged([holder, &weak, &called, &gone_in_call, raw](const RecordChange&) {
        if (called.exchange(true) || !*holder) return;
        raw->stop();
        holder->reset();
        gone_in_call = weak.expired();
    });
    Mine({Message({OpReturn("b")})});
    BOOST_CHECK(WaitUntil([&] { return called.load(); }));
    BOOST_CHECK(WaitUntil([&] { return weak.expired(); }, Ms{10000}));
    BOOST_CHECK(!gone_in_call);
    handler.reset();
    BOOST_REQUIRE(WaitUntilClosed(m_path));
    // Ended without a stop: the next start finds the record as a crash leaves it.
    record = Start();
    BOOST_CHECK(record->getStatus().state != State::FAILED);
    record->stop();
}

BOOST_AUTO_TEST_CASE(queue_bound_counts_taken_items)
{
    // The bound of the queue counts the blocks the worker has taken until it has written them: while it holds a full
    // batch, a block with rows is refused.
    std::vector<std::shared_ptr<const CBlock>> made;
    for (int i = 0; i < 6; ++i) made.push_back(LooseBlock({CTxOut(0, Script(MakeScript(3000, -1, uint32_t(i))))}));
    const size_t each = ReadBlockRows(*made[0], made[0]->GetHash())->bytes;
    std::promise<void> in_write;
    std::promise<void> go;
    std::shared_future<void> released = go.get_future().share();
    std::atomic<bool> armed{false};
    RecordTestHooks hooks;
    hooks.queue_bound = 3 * each + 64;
    hooks.before_write = [&](const BatchInfo& info) {
        if (info.kind == BatchInfo::Kind::ITEMS && armed.exchange(false)) {
            in_write.set_value();
            released.wait_for(std::chrono::seconds{20});
        }
    };
    auto record = Own(std::make_shared<Record>(GetDataDir() / "taken", RecordOptions(), hooks));
    record->load();
    std::vector<const CBlockIndex*> indexes;
    const CBlockIndex* prev = Tip();
    for (const auto& b : made) {
        indexes.push_back(Fake(prev, b->GetHash()));
        prev = indexes.back();
    }
    armed = true;
    // Three blocks fill the queue; the worker is held while it writes the first.
    for (int i = 0; i < 3; ++i) record->BlockConnected(made[i], indexes[i]);
    BOOST_REQUIRE(in_write.get_future().wait_for(std::chrono::seconds{20}) == std::future_status::ready);
    for (int i = 3; i < 6; ++i) record->BlockConnected(made[i], indexes[i]);
    go.set_value();
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->live_tip_hash == indexes[5]->GetBlockHash(); }));
    const VisibilityRef v = record->getVisibility();
    for (int i = 0; i < 6; ++i) BOOST_CHECK_MESSAGE(v->IsVisible(indexes[i]->nHeight) == (i < 3), "block " << i);
    record->stop();
}

BOOST_AUTO_TEST_CASE(switch_while_ending)
{
    // A switch on asked while the worker ends its switch off, and a rebuild asked while it ends after a failure:
    // each is made once the run has ended. The listener holds the worker in its end until the test has asked.
    std::atomic<bool> fail{false};
    RecordTestHooks hooks;
    hooks.before_write = [&](const BatchInfo&) {
        if (fail) throw dbwrapper_error("injected");
    };
    std::shared_ptr<Record> record = Start(hooks);
    Mine({Message({OpReturn("a")})});
    Catch(*record);
    Record* raw = record.get();
    std::atomic<int> wait_for{-1}; // the state at which the listener holds the worker
    std::promise<void> held_promise;
    std::future<void> held = held_promise.get_future();
    std::promise<void> go_promise;
    std::shared_future<void> go = go_promise.get_future().share();
    std::unique_ptr<interfaces::Handler> handler = record->handleChanged([&, raw](const RecordChange&) {
        const int state = int(raw->getStatus().state);
        if (state != wait_for) return;
        wait_for = -1;
        held_promise.set_value();
        go.wait_for(std::chrono::seconds{20});
    });
    const auto running = [&] {
        const State state = record->getStatus().state;
        return state == State::RUNNING || state == State::BACKFILLING;
    };
    // Off, then on while the worker still ends.
    wait_for = int(State::OFF);
    record->setRecordEnabled(false);
    BOOST_REQUIRE(held.wait_for(std::chrono::seconds{20}) == std::future_status::ready);
    record->setRecordEnabled(true);
    go_promise.set_value();
    BOOST_CHECK(WaitUntil(running, Ms{10000}));
    // A failure, then a rebuild while the worker still ends.
    held_promise = std::promise<void>();
    held = held_promise.get_future();
    go_promise = std::promise<void>();
    go = go_promise.get_future().share();
    wait_for = int(State::FAILED);
    fail = true;
    Mine({Message({OpReturn("b")})});
    BOOST_REQUIRE(held.wait_for(std::chrono::seconds{20}) == std::future_status::ready);
    fail = false;
    record->requestRebuild();
    go_promise.set_value();
    BOOST_CHECK(WaitUntil([&] { return running() && record->getStatus().rows == 0; }, Ms{10000}));
    handler.reset();
    record->stop();
}

BOOST_AUTO_TEST_CASE(wait_zero_is_a_poll)
{
    // A wait with no time left only looks: it notes no stall, so the next caller with time still waits.
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    std::shared_ptr<Record> record = Start(hooks);
    Catch(*record);
    hooks.hold->Close();
    BOOST_REQUIRE(hooks.hold->WaitUntilHeld(Ms{5000}));
    Mine({Message({OpReturn("behind")})});
    BOOST_CHECK(!record->waitForTip(0));
    BOOST_CHECK(!record->waitForTip(-5));
    const auto begun = Clock::now();
    BOOST_CHECK(!record->waitForTip(300));
    BOOST_CHECK(Clock::now() - begun >= Ms{250});
    hooks.hold->Open();
    Catch(*record);
    BOOST_CHECK(record->waitForTip(0));
    record->stop();
}

BOOST_AUTO_TEST_CASE(wait_during_initial_download)
{
    // While the node is in its initial block download, a record that has not caught up does not wait.
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    std::shared_ptr<Record> record = Start(hooks);
    Catch(*record);
    hooks.hold->Close();
    BOOST_REQUIRE(hooks.hold->WaitUntilHeld(Ms{5000}));
    const CBlockIndex* behind = Mine({Message({OpReturn("behind")})});
    uiInterface.NotifyBlockTip(SynchronizationState::INIT_DOWNLOAD, behind);
    BOOST_CHECK(record->getStatus().initial_download);
    const auto begun = Clock::now();
    BOOST_CHECK(!record->waitForTip(10000));
    BOOST_CHECK(Clock::now() - begun < Ms{5000});
    hooks.hold->Open();
    Catch(*record);
    // Caught up, it says so also during initial download.
    BOOST_CHECK(record->waitForTip(3000));
    uiInterface.NotifyBlockTip(SynchronizationState::POST_INIT, behind);
    BOOST_CHECK(!record->getStatus().initial_download);
    record->stop();
}

BOOST_AUTO_TEST_CASE(tx_moves_down_keeps_location)
{
    // A transaction T is in the block at height 53 of a branch, and after a reorganisation while the record was
    // stopped, in the block at height 52 of another. The record starts with the node behind its tip on the first
    // branch, so the new block at 52 is written first, and then the new block at 53 replaces the old one, which held
    // T: T's location, which points to height 52, stays.
    const CMutableTransaction moving = Message({OpReturn("moving")});
    const CBlockIndex* a1 = Mine({Message({OpReturn("a1")})});
    const CBlockIndex* a2 = Mine({Message({OpReturn("a2")})});
    std::shared_ptr<Record> record = Start();
    const CBlockIndex* a3 = Mine({moving});
    Mine({Message({OpReturn("a4")})});
    Catch(*record);
    record->stop();
    Invalidate(a2);
    BOOST_REQUIRE(Tip() == a1);
    record = Start();
    const CBlockIndex* b2 = Process(MakeBlock(Tip(), {moving}));
    BOOST_REQUIRE(Tip() == b2);
    const CBlockIndex* b3 = Mine({Message({OpReturn("b3")})});
    BOOST_REQUIRE(b3->nHeight == a3->nHeight);
    Catch(*record);
    TxKey key;
    BOOST_REQUIRE(record->findTransaction(moving.GetHash(), key, nullptr) == ReadResult::FOUND);
    BOOST_CHECK_EQUAL(key.height, b2->nHeight);
    record->stop();
}

BOOST_AUTO_TEST_CASE(start_behind_on_another_branch)
{
    // The node is behind the record's tip, but on another branch: the heights above the fork leave coverage.
    std::shared_ptr<Record> record = Start();
    const CBlockIndex* a1 = Mine({Message({OpReturn("a1")})});
    const CBlockIndex* a2 = Mine({Message({OpReturn("a2")})});
    Mine({Message({OpReturn("a3")})});
    Mine({Message({OpReturn("a4")})});
    Catch(*record);
    record->stop();
    Invalidate(a2);
    const CBlockIndex* b2 = Mine({Message({OpReturn("b2")})});
    BOOST_REQUIRE(b2->nHeight == a2->nHeight && Tip() == b2);
    record = Start();
    const VisibilityRef v = record->getVisibility();
    BOOST_CHECK(*v->coverage == std::vector<HeightRange>({{a1->nHeight, a1->nHeight}}));
    Problems problems;
    CheckHolds(*record, v, Tip(), problems);
    const CBlockIndex* b3 = Mine({Message({OpReturn("b3")})});
    Catch(*record);
    BOOST_CHECK_EQUAL(RowsAt(*record, b3->nHeight).size(), 1U);
    CheckHolds(*record, record->getVisibility(), Tip(), problems);
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
    record->stop();
}

BOOST_AUTO_TEST_CASE(disconnect_of_another_block)
{
    // A disconnection names a block that is not the one stored at its height: the stored rows are not erased.
    std::shared_ptr<Record> record = Start();
    Catch(*record);
    const std::shared_ptr<const CBlock> stored = LooseBlock({CTxOut(0, OpReturn("stored")), CTxOut(0, OpReturn("too"))});
    const CBlockIndex* stored_index = Fake(Tip(), stored->GetHash());
    record->BlockConnected(stored, stored_index);
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->live_tip_hash == stored_index->GetBlockHash(); }));
    BOOST_REQUIRE_EQUAL(record->getStatus().rows, 2U);
    const std::shared_ptr<const CBlock> other = LooseBlock({CTxOut(0, OpReturn("other"))});
    const CBlockIndex* other_index = Fake(Tip(), other->GetHash());
    BOOST_REQUIRE(other_index->nHeight == stored_index->nHeight);
    record->BlockDisconnected(other, other_index);
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->live_tip_hash == Tip()->GetBlockHash(); }));
    BOOST_CHECK(!record->getVisibility()->IsVisible(stored_index->nHeight));
    BOOST_CHECK_EQUAL(record->getStatus().rows, 2U);
    record->stop();
    const std::vector<std::vector<unsigned char>> keys = Keys(m_path);
    BOOST_CHECK_EQUAL(CountPrefix(keys, 'r'), 2U);
}

BOOST_AUTO_TEST_CASE(no_undo_read_after_flush)
{
    // After flush() the worker reads no undo data: blocks connected afterwards are written, with their coins still
    // to be looked up, which the next start does.
    std::atomic<bool> flushed{false};
    std::atomic<int> looked_up_after{0};
    RecordTestHooks hooks;
    hooks.before_write = [&](const BatchInfo& info) {
        if (flushed && info.kind == BatchInfo::Kind::PENDING) ++looked_up_after;
    };
    std::shared_ptr<Record> record = Start(hooks);
    const CBlockIndex* a = Mine({Message({OpReturn("before")})});
    Catch(*record);
    // Nothing is left to look up, so flush() finds the worker idle.
    BOOST_REQUIRE(WaitUntil([&] {
        RowView row;
        return record->readRow({a->nHeight, 0}, row, nullptr) == ReadResult::FOUND && row.tx.paid_by_kind != PaidByKind::PENDING;
    }));
    record->flush();
    flushed = true;
    const CBlockIndex* b = Mine({Message({OpReturn("after")})});
    Catch(*record, b);
    std::this_thread::sleep_for(Ms{300});
    BOOST_CHECK_EQUAL(looked_up_after.load(), 0);
    RowView row;
    BOOST_REQUIRE(record->readRow({b->nHeight, 0}, row, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(row.tx.paid_by_kind == PaidByKind::PENDING);
    record->stop();
    record = Start();
    BOOST_CHECK(WaitUntil([&] {
        RowView again;
        return record->readRow({b->nHeight, 0}, again, nullptr) == ReadResult::FOUND && again.tx.paid_by_kind == PaidByKind::SCRIPT;
    }));
    record->stop();
}

BOOST_AUTO_TEST_CASE(heights_near_max)
{
    // A snapshot, made by a caller, whose tip is the largest height: reads in both orders find the rows below it.
    std::shared_ptr<Record> record = Start();
    const CBlockIndex* a = Mine({Message({OpReturn("a"), OpReturn("b")})});
    Catch(*record);
    auto v = std::make_shared<Visibility>(*record->getVisibility());
    v->coverage = std::make_shared<const std::vector<HeightRange>>(std::vector<HeightRange>{{a->nHeight, std::numeric_limits<int32_t>::max()}});
    v->live_tip = std::numeric_limits<int32_t>::max();
    for (const bool older : {false, true}) {
        RowRequest request;
        request.older = older;
        request.from = older ? ROW_KEY_AFTER_ALL : ROW_KEY_BEFORE_ALL;
        request.visibility = v;
        const RowBatch batch = record->readRows(request);
        BOOST_CHECK_EQUAL(batch.rows.size(), 2U);
        BOOST_CHECK(!batch.failed && batch.end);
        request.from = older ? RowKey{std::numeric_limits<int32_t>::max(), 0} : RowKey{a->nHeight, 1};
        BOOST_CHECK(!record->readRows(request).failed);
    }
    RowView row;
    BOOST_CHECK(record->readRow({std::numeric_limits<int32_t>::max(), 0}, row, v) == ReadResult::NOT_FOUND);
    record->stop();
}

BOOST_AUTO_TEST_CASE(spent_scripts_kept_apart)
{
    // A transaction spends coins whose scripts are 68, 10,000, 67, 10,000 and 10,000 bytes long, and pays change to a
    // script it spends. Its record holds the coin of 67 bytes whole and the others without their scripts, which have
    // keys of their own, so that the record stays within three times the size of the transaction. readTransaction
    // gives the scripts back in input order while they fit its budget, and the keys go with the height.
    const std::vector<size_t> sizes{SPENT_SCRIPT_INLINE_SIZE + 1, MAX_SCRIPT_SIZE, SPENT_SCRIPT_INLINE_SIZE, MAX_SCRIPT_SIZE, MAX_SCRIPT_SIZE};
    const TestCoin coin = Take();
    std::vector<CTxOut> funding;
    for (size_t i = 0; i < sizes.size(); ++i) funding.emplace_back(10000 + CAmount(i), SpendableScript(sizes[i], uint8_t(i)));
    funding.emplace_back(20000, CScript()); // an empty script, which a scriptSig of OP_1 spends
    funding.emplace_back(coin.value - 100000, m_script);
    const CMutableTransaction fund = Spend({coin}, funding);
    Mine({fund});
    std::shared_ptr<Record> record = Start();
    CMutableTransaction spend;
    CAmount in_value = 0;
    for (size_t i = 0; i < sizes.size(); ++i) {
        spend.vin.emplace_back(COutPoint(fund.GetHash(), uint32_t(i)));
        in_value += funding[i].nValue;
    }
    spend.vin.emplace_back(COutPoint(fund.GetHash(), uint32_t(sizes.size())), CScript() << OP_1);
    in_value += funding[sizes.size()].nValue;
    spend.vout.emplace_back(0, OpReturn("kept apart"));
    spend.vout.emplace_back(1000, funding[1].scriptPubKey); // to a script it spends: not another payee
    spend.vout.emplace_back(2000, m_script);
    const CBlockIndex* index = Mine({spend});
    const size_t tx_size = ::GetSerializeSize(spend, PROTOCOL_VERSION | SERIALIZE_TRANSACTION_NO_WITNESS);
    Catch(*record);
    RowView row;
    BOOST_REQUIRE(WaitUntil([&] {
        return record->readRow({index->nHeight, 0}, row, nullptr) == ReadResult::FOUND && row.tx.paid_by_kind != PaidByKind::PENDING;
    }));
    BOOST_CHECK(row.tx.paid_by_kind == PaidByKind::SCRIPT);
    BOOST_CHECK(row.tx.paid_by == funding[0].scriptPubKey);
    BOOST_CHECK_EQUAL(row.tx.fee, in_value - 3000);
    BOOST_CHECK_EQUAL(int{row.tx.n_other}, 1);
    BOOST_CHECK_EQUAL(row.tx.other_value, 2000);

    const TxKey key{index->nHeight, 1};
    TxView view;
    BOOST_REQUIRE(record->readTransaction(key, SCRIPT_HEAD_SIZE, ALL_SPENT, view, nullptr) == ReadResult::FOUND);
    BOOST_REQUIRE_EQUAL(view.vin.size(), sizes.size() + 1);
    for (size_t i = 0; i < sizes.size(); ++i) {
        BOOST_CHECK(view.vin[i].spent_state == SpentState::KNOWN);
        BOOST_CHECK(view.vin[i].spent.out == funding[i]);
        BOOST_CHECK_EQUAL(view.vin[i].spent_script_size, sizes[i]);
    }
    // The coin of the empty script: known, whole, of size 0, and so not one whose script was left out.
    BOOST_CHECK(view.vin.back().spent_state == SpentState::KNOWN);
    BOOST_CHECK(view.vin.back().spent.out == funding[sizes.size()]);
    BOOST_CHECK_EQUAL(view.vin.back().spent_script_size, 0U);
    BOOST_CHECK_EQUAL(view.fee, in_value - 3000);
    // A budget for the first two scripts kept apart but one byte: the first is read, and nothing after the second.
    BOOST_REQUIRE(record->readTransaction(key, 0, sizes[0] + sizes[1] - 1, view, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(view.vin[0].spent.out == funding[0]);
    for (const size_t i : {size_t{1}, size_t{3}, size_t{4}}) {
        BOOST_CHECK(view.vin[i].spent.out.scriptPubKey.empty());
        BOOST_CHECK_EQUAL(view.vin[i].spent.out.nValue, funding[i].nValue);
        BOOST_CHECK_EQUAL(view.vin[i].spent_script_size, sizes[i]);
    }
    BOOST_CHECK(view.vin[2].spent.out == funding[2]); // held by the record
    BOOST_REQUIRE(record->readTransaction(key, SCRIPT_HEAD_SIZE, 0, view, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(view.vin[0].spent.out.scriptPubKey.empty() && view.vin[2].spent.out == funding[2]);
    BOOST_CHECK(view.vin.back().spent.out == funding[sizes.size()]);
    CMutableTransaction rebuilt;
    BOOST_CHECK(view.ToMutableTransaction(rebuilt) && rebuilt.GetHash() == spend.GetHash());
    record->stop();

    const HeightBytes stored = BytesAt(m_path, index->nHeight);
    BOOST_CHECK_EQUAL(stored.keys.at(prefix::SPENT), 4U); // neither the 67-byte script nor the empty one
    BOOST_CHECK_EQUAL(stored.largest.at(prefix::SPENT), MAX_SCRIPT_SIZE + 3U);
    // The record of the transaction: its own bytes and, for each input, at most 83 more.
    BOOST_CHECK(stored.largest.at(prefix::TX) <= tx_size + 83 * spend.vin.size() + 2 * spend.vout.size() + 80);
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BlockMeta meta;
        BOOST_REQUIRE(db.Read(HeightKey(prefix::BLOCK, index->nHeight), meta));
        BOOST_CHECK_EQUAL(meta.logical_bytes, stored.total);
    }

    // A spent script of another size than its input says, and a lost one, are read errors for a read that needs them;
    // a read that does not need them finds the transaction.
    for (const bool lose : {false, true}) {
        {
            CDBWrapper db(m_path, 1 << 20, false, false, true);
            if (lose) {
                db.Erase(SpentDbKey(key, 1), true);
            } else {
                SpentScript shorter;
                shorter.script = SpendableScript(MAX_SCRIPT_SIZE - 1, 1);
                db.Write(SpentDbKey(key, 1), shorter, true);
            }
        }
        record = Start();
        BOOST_CHECK(record->readTransaction(key, 0, sizes[0], view, nullptr) == ReadResult::FOUND);
        BOOST_CHECK(record->readTransaction(key, 0, sizes[0] + sizes[1], view, nullptr) == ReadResult::FAILED);
        // The worker makes the same read, with the same budget, and fails too.
        BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
        BOOST_CHECK(record->getStatus().reason == FailReason::READ_FAILED);
        record->stop();
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        SpentScript whole;
        whole.script = funding[1].scriptPubKey;
        db.Write(SpentDbKey(key, 1), whole, true);
    }

    // Disconnected, the height loses every key, its spent scripts too; a reader that holds a snapshot from before
    // finds nothing, and no read error.
    record = Start();
    BOOST_REQUIRE(record->readTransaction(key, 0, ALL_SPENT, view, nullptr) == ReadResult::FOUND);
    const VisibilityRef before = record->getVisibility();
    Invalidate(index);
    Catch(*record, index->pprev);
    const uint64_t errors = record->getStatus().read_errors;
    BOOST_CHECK(record->readTransaction(key, 0, ALL_SPENT, view, before) == ReadResult::NOT_FOUND);
    BOOST_CHECK_EQUAL(record->getStatus().read_errors, errors);
    BOOST_CHECK(record->getRemovals() != before->removals);
    record->stop();
    BOOST_CHECK_EQUAL(BytesAt(m_path, index->nHeight).total, 0U);
    Reconsider(index);
}

BOOST_AUTO_TEST_CASE(spent_scripts_in_bounded_batches)
{
    // The spent scripts of one block, in three transactions, come to more than SPENT_BATCH_BYTES, so they are written
    // in more than one batch of about that size, which do not end at a transaction's end, before the batch that holds
    // the transaction records. A crash between two of them leaves the height pending; the next start writes them all
    // again, and the height's logical bytes count every key once.
    const size_t inputs = SPENT_BATCH_BYTES / MAX_SCRIPT_SIZE + 12;
    TestCoin coin = Take();
    std::vector<COutPoint> spent;
    std::vector<CTxOut> outputs_spent;
    while (spent.size() < inputs) {
        std::vector<CTxOut> outputs;
        const size_t n = std::min<size_t>(99, inputs - spent.size());
        for (size_t i = 0; i < n; ++i) outputs.emplace_back(1000, SpendableScript(MAX_SCRIPT_SIZE, uint8_t(spent.size() + i)));
        outputs.emplace_back(coin.value - CAmount(1000 * n), m_script);
        const CMutableTransaction tx = Spend({coin}, outputs);
        Mine({tx});
        for (size_t i = 0; i < n; ++i) {
            spent.emplace_back(tx.GetHash(), uint32_t(i));
            outputs_spent.push_back(outputs[i]);
        }
        coin = {COutPoint(tx.GetHash(), uint32_t(n)), outputs.back().nValue};
    }
    // Inputs 0 to 299, 300 to 599 and the rest, each transaction with a row and its change.
    const std::vector<size_t> firsts{0, 300, 600, inputs};
    std::vector<CMutableTransaction> spends(3);
    for (size_t t = 0; t < 3; ++t) {
        for (size_t i = firsts[t]; i < firsts[t + 1]; ++i) spends[t].vin.emplace_back(spent[i]);
        spends[t].vout.emplace_back(0, OpReturn(strprintf("many %u", t)));
        spends[t].vout.emplace_back(CAmount(1000 * (firsts[t + 1] - firsts[t])) - 10000, m_script);
    }

    std::atomic<int> pending_batches{0};
    std::atomic<size_t> largest{0};
    RecordTestHooks crashing;
    crashing.before_write = [&](const BatchInfo& info) {
        if (info.kind != BatchInfo::Kind::PENDING) return;
        if (++pending_batches == 2) throw TestCrash();
    };
    std::shared_ptr<Record> record = Start(crashing);
    const CBlockIndex* index = Mine(spends);
    Catch(*record);
    BOOST_REQUIRE(WaitUntil([&] { return pending_batches.load() >= 2; }));
    record->stop();
    HeightBytes stored = BytesAt(m_path, index->nHeight);
    BOOST_CHECK_EQUAL(stored.keys.count(prefix::PENDING), 1U);
    BOOST_CHECK(stored.keys.count(prefix::SPENT) && stored.keys.at(prefix::SPENT) < inputs);

    pending_batches = 0;
    RecordTestHooks counting;
    counting.before_write = [&](const BatchInfo& info) {
        if (info.kind != BatchInfo::Kind::PENDING) return;
        ++pending_batches;
        largest = std::max(largest.load(), info.bytes);
    };
    record = Start(counting);
    RowView row;
    BOOST_REQUIRE(WaitUntil([&] {
        return record->readRow({index->nHeight, 0}, row, nullptr) == ReadResult::FOUND && row.tx.paid_by_kind != PaidByKind::PENDING;
    }));
    BOOST_CHECK(pending_batches.load() >= 3);
    BOOST_CHECK(largest.load() <= SPENT_BATCH_BYTES + MAX_SCRIPT_SIZE + 100);
    for (size_t t = 0; t < 3; ++t) {
        TxView view;
        BOOST_REQUIRE(record->readTransaction({index->nHeight, uint32_t(t + 1)}, 0, ALL_SPENT, view, nullptr) == ReadResult::FOUND);
        BOOST_REQUIRE_EQUAL(view.vin.size(), firsts[t + 1] - firsts[t]);
        for (size_t i = 0; i < view.vin.size(); ++i) BOOST_CHECK(view.vin[i].spent.out == outputs_spent[firsts[t] + i]);
        BOOST_CHECK(view.txid == spends[t].GetHash());
    }
    record->stop();
    stored = BytesAt(m_path, index->nHeight);
    BOOST_CHECK_EQUAL(stored.keys.count(prefix::PENDING), 0U);
    BOOST_CHECK_EQUAL(stored.keys.at(prefix::SPENT), inputs);
    CDBWrapper db(m_path, 1 << 20, false, false, true);
    BlockMeta meta;
    BOOST_REQUIRE(db.Read(HeightKey(prefix::BLOCK, index->nHeight), meta));
    BOOST_CHECK_EQUAL(meta.logical_bytes, stored.total);
}

BOOST_AUTO_TEST_CASE(empty_height_replaced)
{
    // The record holds b1, b2 (no rows) and b3. Then the callback of a block c2 of another branch at b2's height, with
    // rows, reaches it, as a callback queued before the record read the node's tip does at a start
    // (tip_move_rule_on_start). A snapshot taken before shows b2's height visible and empty, so the batch that writes
    // c2's rows there raises the removal counter; and the heights that stop being visible, b2's and b3's, are reported
    // removed.
    std::shared_ptr<Record> record = Start();
    const CBlockIndex* b1 = Mine({Message({OpReturn("b1")})});
    const CBlockIndex* b2 = Mine();
    const CBlockIndex* b3 = Mine({Message({OpReturn("b3")})});
    const CBlockIndex* c2 = Process(MakeBlock(b1, {Message({OpReturn("c2")})}));
    BOOST_REQUIRE(Tip() == b3);
    Catch(*record);
    const VisibilityRef v = record->getVisibility();
    BOOST_REQUIRE(v->IsVisible(b2->nHeight) && v->IsVisible(b3->nHeight));
    BOOST_REQUIRE(RowsAt(*record, b2->nHeight).empty());
    const auto block_of = [&](const CBlockIndex* index) { return WITH_LOCK(m_blocks_mutex, return m_blocks.at(index->GetBlockHash())); };
    Changes changes(*record);
    record->BlockConnected(block_of(c2), c2);
    Catch(*record, c2);
    RowRequest request;
    request.from = {b2->nHeight - 1, NO_N};
    request.heights = {b2->nHeight, b2->nHeight};
    request.visibility = v;
    const RowBatch batch = record->readRows(request);
    BOOST_CHECK_EQUAL(batch.rows.size(), 1U); // c2's row, under the snapshot of b3's branch
    BOOST_CHECK(record->getRemovals() != v->removals);
    BOOST_CHECK(WaitUntil([&] { return changes.Reported(RecordChange::ROWS_REMOVED, b2->nHeight, b3->nHeight); }));
    BOOST_CHECK(!record->getVisibility()->IsVisible(b3->nHeight));

    // The callbacks that follow bring the record back to the active chain.
    record->BlockDisconnected(block_of(c2), c2);
    record->BlockConnected(block_of(b2), b2);
    record->BlockConnected(block_of(b3), b3);
    Catch(*record, b3);
    Problems problems;
    CheckHolds(*record, record->getVisibility(), b3, problems);
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
    BOOST_CHECK(record->getVisibility()->IsVisible(b2->nHeight) && RowsAt(*record, b2->nHeight).empty());
    record->stop();
}

BOOST_AUTO_TEST_CASE(cs_main_back_off)
{
    // The worker times its own holds of cs_main, not its wait for the lock: after another thread held cs_main for a
    // long time, the worker's next hold follows at once. After a hold of its own longer than the slice, its next
    // hold waits twice as long; meanwhile it writes the blocks that connect, and stop() does not wait for it.
    // The slice is 500 ms here, not CS_MAIN_SLICE: far above any delay in scheduling the worker on a busy machine,
    // so that only the hold the case makes long (1 s) counts as long.
    LogInstance().EnableCategory(BCLog::BENCH);
    LogLines log;
    auto hold = std::make_shared<WorkerHold>();
    std::atomic<int> holds{0};
    std::atomic<int> slow{0}; // holds to make long
    Mutex times_mutex;
    std::vector<std::pair<Clock::time_point, Clock::time_point>> times; // of each hold: its start and its end
    RecordTestHooks hooks;
    hooks.hold = hold;
    hooks.cs_main_slice = Ms{500};
    hooks.in_cs_main = [&] {
        const Clock::time_point begun = Clock::now();
        if (slow > 0) {
            --slow;
            std::this_thread::sleep_for(Ms{1000});
        }
        LOCK(times_mutex);
        times.emplace_back(begun, Clock::now());
        ++holds;
    };
    const auto hold_times = [&](size_t i) { return WITH_LOCK(times_mutex, return times.at(i)); };
    std::shared_ptr<Record> record = Start(hooks);
    Catch(*record);
    hold->Close();
    BOOST_REQUIRE(hold->WaitUntilHeld(Ms{20000}));
    Mine({Message({OpReturn("a")})});
    const CBlockIndex* b = Mine({Message({OpReturn("b")})});
    SyncWithValidationInterfaceQueue();

    // Another thread holds cs_main for 1.5 s while the worker waits for it to look up the coins of the newest block.
    // (Nothing here may take cs_main meanwhile: the record's tip is watched through its snapshot.)
    std::promise<void> locked;
    std::promise<void> release;
    std::thread holder([&] {
        LOCK(cs_main);
        locked.set_value();
        release.get_future().wait();
    });
    locked.get_future().wait();
    hold->Open();
    BOOST_CHECK(WaitUntil([&] { return record->getVisibility()->live_tip_hash == b->GetBlockHash(); }));
    std::this_thread::sleep_for(Ms{1500});
    release.set_value();
    holder.join();
    BOOST_REQUIRE(WaitUntil([&] { return holds.load() >= 2; }));
    BOOST_CHECK(hold_times(1).first - hold_times(0).second < Ms{1500}); // the wait does not count as a hold
    BOOST_CHECK(log.Containing("cs_main held").empty());

    // Now a hold of the worker's own lasts 1 s: its next hold waits 2 s, and a block connected meanwhile is written.
    slow = 1;
    Mine({Message({OpReturn("c")})});
    Mine({Message({OpReturn("d")})});
    BOOST_REQUIRE(WaitUntil([&] { return holds.load() >= 3; }));
    const CBlockIndex* e = Mine({Message({OpReturn("e")})});
    BOOST_CHECK(WaitUntil([&] { return record->getVisibility()->live_tip_hash == e->GetBlockHash(); }, Ms{1500}));
    BOOST_CHECK_EQUAL(holds.load(), 3);
    BOOST_REQUIRE(WaitUntil([&] { return holds.load() >= 5; }));
    BOOST_CHECK(hold_times(3).first - hold_times(2).second >= Ms{1990});
    BOOST_CHECK_EQUAL(log.Containing("cs_main held").size(), 1U);

    // And while the worker waits out another back-off with coins still to look up, stop() does not wait for it.
    slow = 1;
    const int before = holds.load();
    Mine({Message({OpReturn("f")})});
    Mine({Message({OpReturn("g")})});
    BOOST_REQUIRE(WaitUntil([&] { return holds.load() > before; }));
    std::this_thread::sleep_for(Ms{300}); // the worker is in the 2 s back-off now
    const Clock::time_point stop_begun = Clock::now();
    record->stop();
    BOOST_CHECK(Clock::now() - stop_begun < Ms{1000});
    LogInstance().DisableCategory(BCLog::BENCH);
}

BOOST_AUTO_TEST_CASE(rebuild_survives_failing_old_database)
{
    // A rebuild is asked while the record runs, and in the step that takes the request the worker's confirmation of a
    // reader's failed read fails on the old database too. The record is built again all the same.
    auto hold = std::make_shared<WorkerHold>();
    std::atomic<bool> fail_rows{false};
    std::atomic<bool> fail_first{false};
    std::atomic<int> first_failures{0};
    RecordTestHooks hooks;
    hooks.hold = hold;
    hooks.on_read = [&](uint8_t prefix_byte, bool) {
        if (fail_rows && prefix_byte == prefix::ROW) throw dbwrapper_error("a read that fails");
    };
    hooks.before_write = [&](const BatchInfo& info) {
        if (fail_first && info.kind == BatchInfo::Kind::FIRST) {
            ++first_failures;
            throw dbwrapper_error("a write that fails");
        }
    };
    std::shared_ptr<Record> record = Start(hooks);
    const CBlockIndex* a = Mine({Message({OpReturn("a")})});
    Catch(*record);
    BOOST_REQUIRE_EQUAL(record->getStatus().rows, 1U);
    hold->Close();
    BOOST_REQUIRE(hold->WaitUntilHeld(Ms{20000}));
    fail_rows = true;
    RowView row;
    BOOST_CHECK(record->readRow({a->nHeight, 0}, row, nullptr) == ReadResult::FAILED);
    record->requestRebuild();
    hold->Open();
    BOOST_CHECK(WaitUntil([&] {
        const RecordStatus status = record->getStatus();
        return (status.state == State::BACKFILLING || status.state == State::RUNNING) && status.rows == 0;
    }));
    fail_rows = false;
    const CBlockIndex* b = Mine({Message({OpReturn("b")})});
    Catch(*record);
    BOOST_CHECK_EQUAL(RowsAt(*record, b->nHeight).size(), 1U);
    BOOST_CHECK(RowsAt(*record, a->nHeight).empty());

    // A rebuild whose own first write fails leaves the record failed, once: it does not build itself again.
    fail_first = true;
    record->requestRebuild();
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
    std::this_thread::sleep_for(Ms{500});
    BOOST_CHECK_EQUAL(first_failures.load(), 1);
    BOOST_CHECK(record->getStatus().reason == FailReason::WRITE_FAILED);

    // From there, with writes working again, a rebuild works; and from the same state a stop closes the database.
    fail_first = false;
    record->requestRebuild();
    BOOST_CHECK(WaitUntil([&] {
        const State state = record->getStatus().state;
        return state == State::BACKFILLING || state == State::RUNNING;
    }));
    const CBlockIndex* d = Mine({Message({OpReturn("d")})});
    Catch(*record);
    BOOST_CHECK_EQUAL(RowsAt(*record, d->nHeight).size(), 1U);
    fail_first = true;
    record->requestRebuild();
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
    record->stop();
    BOOST_CHECK(WaitUntilClosed(m_path));
}

BOOST_AUTO_TEST_CASE(rebuild_after_damaged_table_file)
{
    // A record whose database opens but cannot be read, here because its table file is damaged, fails at its start.
    // A rebuild then deletes that database and makes a new one. For that the failed start must have closed the
    // database: one left open would keep the lock of its directory for as long as the program runs, and nothing
    // could be deleted.
    std::shared_ptr<Record> record = Start();
    Mine({Message({OpReturn("a")})});
    Catch(*record);
    record->stop();
    // A second run: when it opens, the database moves what the first run wrote from its log into a table file.
    record = Start();
    record->stop();
    size_t damaged = 0;
    for (fs::directory_iterator it(m_path); it != fs::directory_iterator(); ++it) {
        if (it->path().extension() != ".ldb") continue;
        // As long as it was, with nothing of a table in it.
        const std::string zeros(fs::file_size(it->path()), '\0');
        std::ofstream file(it->path().string(), std::ios::binary | std::ios::trunc);
        file.write(zeros.data(), zeros.size());
        ++damaged;
    }
    BOOST_REQUIRE(damaged > 0);
    record = Start();
    BOOST_REQUIRE(record->getStatus().state == State::FAILED);
    BOOST_CHECK(record->getStatus().reason == FailReason::OPEN_FAILED);
    record->requestRebuild();
    BOOST_REQUIRE(WaitUntil([&] {
        const State state = record->getStatus().state;
        return state == State::BACKFILLING || state == State::RUNNING;
    }));
    BOOST_CHECK_EQUAL(record->getStatus().rows, 0U);
    const CBlockIndex* b = Mine({Message({OpReturn("b")})});
    Catch(*record);
    BOOST_CHECK_EQUAL(RowsAt(*record, b->nHeight).size(), 1U);
    record->stop();
}

BOOST_AUTO_TEST_CASE(wait_follows_state_and_chain)
{
    // A wait for the tip ends as soon as the record leaves RUNNING and BACKFILLING: when it is switched off, and when
    // it stops while its last write is slow. And when the node leaves the block a wait began with, the wait is for
    // the node's best block from then on: it ends when the record has that one, and notes no stall.
    std::atomic<bool> slow_last{false};
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    hooks.before_write = [&](const BatchInfo& info) {
        if (slow_last && info.kind == BatchInfo::Kind::LAST) std::this_thread::sleep_for(Ms{2000});
    };
    std::shared_ptr<Record> record = Start(hooks);
    Catch(*record);
    const auto wait_for_a_block_never_written = [&](const uint256& hash) {
        // The node reports a best block that the record is never given.
        uiInterface.NotifyBlockTip(SynchronizationState::POST_INIT, Fake(Tip(), hash));
        return std::async(std::launch::async, [&] { return record->waitForTip(10000); });
    };

    std::future<bool> waiting = wait_for_a_block_never_written(uint256S("f1"));
    BOOST_CHECK(waiting.wait_for(Ms{300}) == std::future_status::timeout);
    Clock::time_point begun = Clock::now();
    record->setRecordEnabled(false);
    BOOST_CHECK(!waiting.get());
    BOOST_CHECK(Clock::now() - begun < Ms{3000});
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::OFF; }));

    record->setRecordEnabled(true);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::BACKFILLING; }));
    // The real best block again, then the record's tip is caught up with it.
    uiInterface.NotifyBlockTip(SynchronizationState::POST_INIT, Tip());
    BOOST_REQUIRE(record->waitForTip(10000));
    const CBlockIndex* p = Tip();
    hooks.hold->Close();
    BOOST_REQUIRE(hooks.hold->WaitUntilHeld(Ms{5000}));
    // The node moves on to x, which the held record has not written; a wait begins with x as its target, and then
    // the node leaves x again. The record's tip is the node's best block once more, without the record doing
    // anything.
    const CBlockIndex* x = Mine({Message({OpReturn("x")})});
    waiting = std::async(std::launch::async, [&] { return record->waitForTip(5000); });
    BOOST_CHECK(waiting.wait_for(Ms{300}) == std::future_status::timeout);
    begun = Clock::now();
    Invalidate(x);
    BOOST_CHECK(Tip() == p);
    BOOST_CHECK(waiting.get());
    BOOST_CHECK(Clock::now() - begun < Ms{3000});
    hooks.hold->Open();
    Reconsider(x);
    Catch(*record);

    // Stopping while the last write is slow.
    slow_last = true;
    waiting = wait_for_a_block_never_written(uint256S("f2"));
    BOOST_CHECK(waiting.wait_for(Ms{300}) == std::future_status::timeout);
    std::thread stopping([&] { record->stop(); });
    begun = Clock::now();
    BOOST_CHECK(!waiting.get());
    BOOST_CHECK(Clock::now() - begun < Ms{1500});
    stopping.join();
}

BOOST_AUTO_TEST_CASE(rebuild_hides_new_database)
{
    // While a rebuild has opened its new database and not yet written its first batch, the database holds no end key.
    // A reader with a snapshot from before the rebuild does not find it then: it gets nothing, and no read error.
    std::atomic<bool> armed{false};
    std::promise<void> in_first;
    std::promise<void> go;
    std::shared_future<void> released = go.get_future().share();
    RecordTestHooks hooks;
    hooks.before_write = [&](const BatchInfo& info) {
        if (info.kind == BatchInfo::Kind::FIRST && armed.exchange(false)) {
            in_first.set_value();
            released.wait();
        }
    };
    std::shared_ptr<Record> record = Start(hooks);
    const CBlockIndex* a = Mine({Message({OpReturn("a")})});
    Catch(*record);
    const VisibilityRef v = record->getVisibility();
    BOOST_REQUIRE(v->IsVisible(a->nHeight));
    armed = true;
    record->requestRebuild();
    in_first.get_future().wait();
    const uint64_t errors = record->getStatus().read_errors;
    RowRequest request;
    request.visibility = v;
    const RowBatch batch = record->readRows(request);
    BOOST_CHECK(!batch.failed);
    BOOST_CHECK(batch.rows.empty());
    request.older = true;
    request.from = ROW_KEY_AFTER_ALL;
    BOOST_CHECK(!record->readRows(request).failed);
    RowView row;
    BOOST_CHECK(record->readRow({a->nHeight, 0}, row, v) == ReadResult::NOT_FOUND);
    BOOST_CHECK_EQUAL(record->getStatus().read_errors, errors);
    BOOST_CHECK(record->getRemovals() != v->removals);
    go.set_value();
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::BACKFILLING; }));
    BOOST_CHECK(!record->readRows(RowRequest()).failed);
    BOOST_CHECK_EQUAL(record->getStatus().read_errors, errors);
    record->stop();
}

BOOST_AUTO_TEST_CASE(case_b_stop_before_a_block)
{
    // Start-up case B (the node is behind the record's tip, on its branch), then a stop before any block connects:
    // the last batch keeps the stored tip locator. So the next start, after the node has connected those blocks again
    // while the record was stopped, still covers the heights above the node's tip of then.
    //
    // The rows of those heights must still be there then. So the records of this case read the older blocks too: a
    // worker with nothing left to read looks once for rows at heights its record does not cover and erases them, and
    // the run on the shorter chain is given the rounds in which its worker does that. The heights above the node's
    // tip are covered, although no reader sees them, and so their rows are not such rows.
    m_backfill = true;
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    std::shared_ptr<Record> record = Start(hooks);
    const CBlockIndex* a = Mine({Message({OpReturn("a")})});
    const CBlockIndex* b = Mine({Message({OpReturn("b")})});
    const CBlockIndex* c = Mine({Message({OpReturn("c")})});
    Catch(*record);
    record->stop();
    Invalidate(b);
    BOOST_REQUIRE(Tip() == a);
    record = Start(hooks);
    BOOST_CHECK(!record->getVisibility()->IsVisible(c->nHeight));
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    Rounds(*hooks.hold, 5);
    record->stop();
    Reconsider(b);
    BOOST_REQUIRE(Tip() == c);
    record = Start(hooks);
    BOOST_CHECK(record->getVisibility()->IsVisible(b->nHeight));
    BOOST_CHECK(record->getVisibility()->IsVisible(c->nHeight));
    BOOST_CHECK_EQUAL(RowsAt(*record, b->nHeight).size(), 1U);
    BOOST_CHECK_EQUAL(RowsAt(*record, c->nHeight).size(), 1U);
    record->stop();
}

BOOST_AUTO_TEST_CASE(queue_bytes_count_the_copy)
{
    // What the queue's bound counts of a block is at least what the record's copy of it holds: its rows, the inputs
    // and outputs of its transaction records and the rows' script bytes. A block of many tiny rows, or of many inputs
    // or outputs, takes several times its own size so.
    const CScript p2pkh = CScript() << OP_DUP << OP_HASH160 << std::vector<unsigned char>(20, 7) << OP_EQUALVERIFY << OP_CHECKSIG;
    const auto check = [&](std::vector<CTxOut> outputs, size_t inputs) {
        CMutableTransaction coinbase;
        coinbase.vin.resize(1);
        coinbase.vin[0].scriptSig = CScript() << OP_0 << OP_0;
        coinbase.vout.emplace_back(0, CScript() << OP_TRUE);
        CMutableTransaction tx;
        for (size_t i = 0; i < inputs; ++i) tx.vin.emplace_back(COutPoint(InsecureRand256(), 0));
        tx.vout = std::move(outputs);
        CBlock block;
        block.vtx.push_back(MakeTransactionRef(coinbase));
        block.vtx.push_back(MakeTransactionRef(tx));
        const std::shared_ptr<BlockRows> rows = ReadBlockRows(block, block.GetHash());
        BOOST_REQUIRE(rows);
        size_t held = rows->rows.size() * (sizeof(Row) + sizeof(std::vector<unsigned char>));
        for (const Row& row : rows->rows) held += row.head.size();
        for (const auto& record : rows->txs) {
            held += record.second.vin.size() * sizeof(TxInRecord) + record.second.vout.size() * sizeof(TxOutRecord);
        }
        BOOST_CHECK_MESSAGE(rows->bytes >= held, "counted " << rows->bytes << ", held " << held);
        return rows->bytes;
    };
    check(std::vector<CTxOut>(99980, CTxOut(0, CScript() << OP_RETURN)), 1);
    check({CTxOut(0, CScript() << OP_RETURN)}, 24390);
    std::vector<CTxOut> payees(34000, CTxOut(1000, p2pkh));
    payees.emplace_back(0, CScript() << OP_RETURN);
    check(payees, 1);
    // An ordinary message is counted at a few hundred bytes, not more.
    BOOST_CHECK(check({CTxOut(0, OpReturn("hello")), CTxOut(100000, p2pkh)}, 1) < 4096);
}

BOOST_AUTO_TEST_CASE(paying_scripts_count_in_budget)
{
    // Every row read carries its transaction's paying script, which can be 10,000 bytes long: a batch's byte budget
    // counts it, in both orders, so that a batch holds at most that many bytes of scripts (or one row).
    const TestCoin coin = Take();
    const CScript paying = SpendableScript(MAX_SCRIPT_SIZE, 7);
    const CMutableTransaction fund = Spend({coin}, {CTxOut(100000, paying), CTxOut(coin.value - 200000, m_script)});
    Mine({fund});
    std::shared_ptr<Record> record = Start();
    CMutableTransaction spend;
    spend.vin.emplace_back(COutPoint(fund.GetHash(), 0));
    for (int i = 0; i < 200; ++i) spend.vout.emplace_back(0, OpReturn(strprintf("r%d", i)));
    spend.vout.emplace_back(90000, m_script);
    const CBlockIndex* index = Mine({spend});
    Catch(*record);
    RowView row;
    BOOST_REQUIRE(WaitUntil([&] {
        return record->readRow({index->nHeight, 0}, row, nullptr) == ReadResult::FOUND && row.tx.paid_by_kind == PaidByKind::SCRIPT;
    }));
    BOOST_REQUIRE(row.tx.paid_by == paying);
    for (const bool older : {false, true}) {
        RowRequest request;
        request.older = older;
        request.from = older ? ROW_KEY_AFTER_ALL : RowKey{index->nHeight - 1, NO_N};
        request.heights = {index->nHeight, index->nHeight};
        request.max_rows = 1000;
        request.max_bytes = 100000;
        const RowBatch batch = record->readRows(request);
        BOOST_REQUIRE(!batch.failed && !batch.rows.empty());
        size_t carried = 0;
        for (const RowView& view : batch.rows) carried += view.script_prefix.size() + view.tx.paid_by.size();
        BOOST_CHECK_MESSAGE(carried <= request.max_bytes, "carried " << carried << " in " << batch.rows.size() << " rows");
        BOOST_CHECK(!batch.end);
        request.max_bytes = 1;
        BOOST_CHECK_EQUAL(record->readRows(request).rows.size(), 1U); // a batch holds at least one row
    }
    record->stop();
}

BOOST_AUTO_TEST_CASE(stored_flags_and_unreadable_kept)
{
    // Bits of the record's flags that this program does not know are not read further, and stay as they were: the
    // record opens and runs. The heights it could not read stay listed, as ranges, until they are covered, up to
    // MAX_UNREADABLE_RANGES of them; the live path adds none.
    std::shared_ptr<Record> record = Start();
    Mine({Message({OpReturn("a")})});
    Catch(*record);
    record->stop();
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        RecordMeta meta;
        BOOST_REQUIRE(db.Read(uint8_t{prefix::META}, meta));
        meta.flags = 0xffffffff;
        BOOST_REQUIRE(db.Write(uint8_t{prefix::META}, meta));
        StoredCoverage stored;
        BOOST_REQUIRE(db.Read(uint8_t{prefix::COVERAGE}, stored));
        // The next block's height and the one after it, single heights far above, and one long stretch.
        stored.unreadable.push_back({Tip()->nHeight + 1, Tip()->nHeight + 2});
        for (int32_t i = 0; i < int32_t(MAX_UNREADABLE_RANGES) - 2; ++i) stored.unreadable.push_back({10000 + 3 * i, 10000 + 3 * i});
        stored.unreadable.push_back({20000, 69999});
        BOOST_REQUIRE(db.Write(uint8_t{prefix::COVERAGE}, stored));
    }
    record = Start();
    BOOST_CHECK(record->getStatus().state == State::BACKFILLING);
    const CBlockIndex* b = Mine({Message({OpReturn("b")})});
    Catch(*record);
    BOOST_CHECK_EQUAL(RowsAt(*record, b->nHeight).size(), 1U);
    record->stop();
    CDBWrapper db(m_path, 1 << 20, false, false, true);
    RecordMeta meta;
    BOOST_REQUIRE(db.Read(uint8_t{prefix::META}, meta));
    BOOST_CHECK_EQUAL(meta.flags, 0xffffffffU);
    StoredCoverage stored;
    BOOST_REQUIRE(db.Read(uint8_t{prefix::COVERAGE}, stored));
    // The height b covers has left the list; the rest stays as it was.
    BOOST_CHECK_EQUAL(stored.unreadable.size(), MAX_UNREADABLE_RANGES);
    BOOST_CHECK(stored.unreadable.front() == HeightRange({b->nHeight + 1, b->nHeight + 1}));
    BOOST_CHECK(stored.unreadable.back() == HeightRange({20000, 69999}));
}

BOOST_AUTO_TEST_CASE(read_block_and_proof)
{
    // readBlock gives a block with rows: its facts and a proof of its transactions with rows against its merkle root.
    // A covered block without rows, a height not covered and a stopped record give nothing; a lost proof is a read
    // error, which the worker's own read confirms.
    std::shared_ptr<Record> record = Start();
    const CBlockIndex* a = Mine({Message({OpReturn("a1")}), Message({OpReturn("a2"), OpReturn("a3")})});
    const CBlockIndex* empty = Mine();
    Catch(*record);
    const std::shared_ptr<const CBlock> block = WITH_LOCK(m_blocks_mutex, return m_blocks.at(a->GetBlockHash()));
    BlockView view;
    BOOST_REQUIRE(record->readBlock(a->nHeight, view, nullptr) == ReadResult::FOUND);
    BOOST_CHECK_EQUAL(view.height, a->nHeight);
    BOOST_CHECK(view.hash == a->GetBlockHash());
    BOOST_CHECK_EQUAL(view.time, block->nTime);
    BOOST_CHECK_EQUAL(view.ntx, block->vtx.size());
    BOOST_CHECK_EQUAL(view.nrows, 3U);
    std::vector<uint256> matches;
    std::vector<unsigned int> positions;
    BOOST_CHECK(view.proof.ExtractMatches(matches, positions) == block->hashMerkleRoot);
    BOOST_CHECK(positions == std::vector<unsigned int>({1, 2}));
    BOOST_CHECK(matches == std::vector<uint256>({block->vtx[1]->GetHash(), block->vtx[2]->GetHash()}));
    BOOST_CHECK(record->readBlock(empty->nHeight, view, nullptr) == ReadResult::NOT_FOUND);
    BOOST_CHECK(record->readBlock(a->nHeight - 5, view, nullptr) == ReadResult::NOT_FOUND); // a hole
    record->stop();
    BOOST_CHECK(record->readBlock(a->nHeight, view, nullptr) == ReadResult::NOT_FOUND);
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Erase(HeightKey(prefix::PROOF, a->nHeight)));
    }
    record = Start();
    BOOST_CHECK(record->readBlock(a->nHeight, view, nullptr) == ReadResult::FAILED);
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
    BOOST_CHECK(record->getStatus().reason == FailReason::READ_FAILED);
    record->stop();
}

BOOST_AUTO_TEST_CASE(find_transaction_respects_visibility)
{
    // findTransaction finds a transaction only at a height the snapshot shows: after the node went back below it while
    // the record was stopped (start-up case B), its location is still stored and it is not found. A location that
    // cannot be read is a read error, which the worker's own read confirms.
    std::shared_ptr<Record> record = Start();
    const CMutableTransaction tx = Message({OpReturn("found")});
    const CBlockIndex* a = Mine({tx});
    Mine({Message({OpReturn("after")})});
    Catch(*record);
    TxKey key;
    BOOST_REQUIRE(record->findTransaction(tx.GetHash(), key, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(key == TxKey({a->nHeight, 1}));
    BOOST_CHECK(record->findTransaction(InsecureRand256(), key, nullptr) == ReadResult::NOT_FOUND);
    record->stop();
    Invalidate(a);
    record = Start();
    BOOST_CHECK(record->findTransaction(tx.GetHash(), key, nullptr) == ReadResult::NOT_FOUND);
    record->stop();
    Reconsider(a);
    {
        struct Short {
            void Serialize(CDataStream& s) const { s << uint8_t{1}; }
        };
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Write(TxidDbKey(tx.GetHash()), Short()));
    }
    record = Start();
    BOOST_CHECK(record->findTransaction(tx.GetHash(), key, nullptr) == ReadResult::FAILED);
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
    record->stop();
}

BOOST_AUTO_TEST_CASE(read_row_non_first_brief)
{
    // A row that is not its transaction's first takes the brief from that first row; without the first row it cannot
    // be read, a read error that the worker's own read confirms.
    std::shared_ptr<Record> record = Start();
    const CMutableTransaction tx = Message({OpReturn("zero"), OpReturn("one"), OpReturn("two")});
    const CBlockIndex* a = Mine({tx});
    Catch(*record);
    RowView first;
    BOOST_REQUIRE(WaitUntil([&] {
        return record->readRow({a->nHeight, 0}, first, nullptr) == ReadResult::FOUND && first.tx.paid_by_kind == PaidByKind::SCRIPT;
    }));
    RowView third;
    BOOST_REQUIRE(record->readRow({a->nHeight, 2}, third, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(third.tx.txid == tx.GetHash());
    BOOST_CHECK_EQUAL(third.tx.n_rows, 3U);
    BOOST_CHECK(third.tx.paid_by_kind == PaidByKind::SCRIPT && third.tx.paid_by == first.tx.paid_by);
    BOOST_CHECK_EQUAL(third.tx.fee, first.tx.fee);
    BOOST_CHECK_EQUAL(third.vout, 2U);
    record->stop();
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Erase(RowDbKey(RowKey{a->nHeight, 0})));
    }
    record = Start();
    BOOST_CHECK(record->readRow({a->nHeight, 2}, third, nullptr) == ReadResult::FAILED);
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
    record->stop();
}

BOOST_AUTO_TEST_CASE(failed_while_running_then_rebuilt)
{
    // A record that fails while it runs lets go of its registration: the next block reaches none of its callbacks.
    // Built again, it registers again and records blocks.
    std::atomic<bool> fail_writes{false};
    std::atomic<int> callbacks{0};
    RecordTestHooks hooks;
    hooks.before_write = [&](const BatchInfo& info) {
        if (fail_writes && info.kind == BatchInfo::Kind::ITEMS) throw dbwrapper_error("a write that fails");
    };
    hooks.in_block_connected = [&] { ++callbacks; };
    std::shared_ptr<Record> record = Start(hooks);
    Mine({Message({OpReturn("a")})});
    Catch(*record);
    fail_writes = true;
    Mine({Message({OpReturn("b")})});
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
    BOOST_CHECK(record->getStatus().reason == FailReason::WRITE_FAILED);
    const int before = callbacks.load();
    Mine();
    SyncWithValidationInterfaceQueue();
    BOOST_CHECK_EQUAL(callbacks.load(), before);
    fail_writes = false;
    record->requestRebuild();
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::BACKFILLING; }));
    const CBlockIndex* c = Mine({Message({OpReturn("c")})});
    Catch(*record);
    BOOST_CHECK_EQUAL(RowsAt(*record, c->nHeight).size(), 1U);
    record->stop();
}

BOOST_AUTO_TEST_CASE(stop_is_final)
{
    // After stop(), a second stop(), a switch on, a rebuild and a block change nothing: the record stays STOPPED, holds
    // its database closed, and finds nothing.
    std::shared_ptr<Record> record = Start();
    const CBlockIndex* a = Mine({Message({OpReturn("a")})});
    Catch(*record);
    record->stop();
    record->stop();
    record->setRecordEnabled(true);
    record->requestRebuild();
    record->BlockConnected(WITH_LOCK(m_blocks_mutex, return m_blocks.at(a->GetBlockHash())), a);
    BOOST_CHECK(WaitUntilClosed(m_path));
    BOOST_CHECK(record->getStatus().state == State::STOPPED);
    RowView row;
    BOOST_CHECK(record->readRow({a->nHeight, 0}, row, nullptr) == ReadResult::NOT_FOUND);
    BOOST_CHECK(!record->waitForTip(100));
    BOOST_CHECK(record->getStatus().state == State::STOPPED);
}

BOOST_AUTO_TEST_CASE(confirmations_bounded)
{
    // At most 64 failed reads wait for the worker's confirmation: a hundred failed reads are all counted, and the
    // worker makes 64 of them again.
    std::atomic<bool> fail_readers{false};
    std::atomic<int> worker_row_reads{0};
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    hooks.on_read = [&](uint8_t prefix_byte, bool worker) {
        if (prefix_byte != prefix::ROW) return;
        if (worker) {
            ++worker_row_reads;
        } else if (fail_readers) {
            throw dbwrapper_error("a read that fails");
        }
    };
    std::shared_ptr<Record> record = Start(hooks);
    const CBlockIndex* a = Mine({Message({OpReturn("a")})});
    Catch(*record);
    RowView row;
    BOOST_REQUIRE(WaitUntil([&] {
        return record->readRow({a->nHeight, 0}, row, nullptr) == ReadResult::FOUND && row.tx.paid_by_kind != PaidByKind::PENDING;
    }));
    hooks.hold->Close();
    BOOST_REQUIRE(hooks.hold->WaitUntilHeld(Ms{20000}));
    worker_row_reads = 0;
    fail_readers = true;
    const uint64_t errors = record->getStatus().read_errors;
    for (int i = 0; i < 100; ++i) BOOST_CHECK(record->readRow({a->nHeight, 0}, row, nullptr) == ReadResult::FAILED);
    BOOST_CHECK_EQUAL(record->getStatus().read_errors, errors + 100);
    hooks.hold->Open();
    BOOST_REQUIRE(WaitUntil([&] { return worker_row_reads.load() >= 64; }));
    // Once the worker is back at its hold it has made every confirmation it was given.
    hooks.hold->Close();
    BOOST_REQUIRE(hooks.hold->WaitUntilHeld(Ms{20000}));
    BOOST_CHECK_EQUAL(worker_row_reads.load(), 64);
    BOOST_CHECK(record->getStatus().state == State::BACKFILLING);
    hooks.hold->Open();
    record->stop();
}

BOOST_AUTO_TEST_CASE(rowless_blocks_joined)
{
    // Blocks without rows are written together, at most MAX_JOINED_ITEMS in a batch.
    std::atomic<int> item_batches{0};
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    hooks.before_write = [&](const BatchInfo& info) {
        if (info.kind == BatchInfo::Kind::ITEMS) ++item_batches;
    };
    std::shared_ptr<Record> record = Start(hooks);
    Catch(*record);
    hooks.hold->Close();
    BOOST_REQUIRE(hooks.hold->WaitUntilHeld(Ms{20000}));
    const std::shared_ptr<const CBlock> block = LooseBlock({CTxOut(1, CScript() << OP_TRUE)});
    const CBlockIndex* prev = Tip();
    for (size_t i = 0; i < MAX_JOINED_ITEMS + 5; ++i) {
        prev = Fake(prev, InsecureRand256());
        record->BlockConnected(block, prev);
    }
    item_batches = 0;
    hooks.hold->Open();
    Catch(*record, prev);
    BOOST_CHECK_EQUAL(item_batches.load(), 2);
    record->stop();
}

BOOST_AUTO_TEST_CASE(last_batch_synced)
{
    // Only the last batch, and at most one batch in SYNC_INTERVAL, is written with sync: within a test's few seconds,
    // the batches of blocks are not, and the last batch of a stop and of a switch off are.
    Mutex mutex;
    std::vector<std::pair<BatchInfo::Kind, bool>> batches;
    RecordTestHooks hooks;
    hooks.before_write = [&](const BatchInfo& info) {
        LOCK(mutex);
        batches.emplace_back(info.kind, info.sync);
    };
    std::shared_ptr<Record> record = Start(hooks);
    for (int i = 0; i < 3; ++i) Mine({Message({OpReturn(strprintf("s%d", i))})});
    Catch(*record);
    record->setRecordEnabled(false);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::OFF; }));
    record->setRecordEnabled(true);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::BACKFILLING; }));
    Mine({Message({OpReturn("t")})});
    Catch(*record);
    record->stop();
    LOCK(mutex);
    int last = 0;
    int items = 0;
    for (const auto& batch : batches) {
        if (batch.first == BatchInfo::Kind::LAST) {
            BOOST_CHECK(batch.second);
            ++last;
        } else if (batch.first == BatchInfo::Kind::ITEMS) {
            BOOST_CHECK(!batch.second);
            ++items;
        }
    }
    BOOST_CHECK_EQUAL(last, 2);
    BOOST_CHECK(items >= 4);
}

BOOST_AUTO_TEST_CASE(coins_newest_first)
{
    // The coins of the transactions of the newest pending block are looked up first.
    Mutex mutex;
    std::vector<int32_t> heights;
    std::vector<int32_t> order;
    Record* raw = nullptr;
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    hooks.after_write = [&](const BatchInfo& info) {
        if (info.kind != BatchInfo::Kind::PENDING) return;
        LOCK(mutex);
        for (const int32_t height : heights) {
            if (std::count(order.begin(), order.end(), height)) continue;
            RowView row;
            if (raw->readRow({height, 0}, row, nullptr) == ReadResult::FOUND && row.tx.paid_by_kind != PaidByKind::PENDING) {
                order.push_back(height);
            }
        }
    };
    std::shared_ptr<Record> record = Make(hooks);
    raw = record.get();
    record->load();
    record->start();
    Catch(*record);
    hooks.hold->Close();
    BOOST_REQUIRE(hooks.hold->WaitUntilHeld(Ms{20000}));
    {
        std::vector<int32_t> mined;
        for (int i = 0; i < 3; ++i) mined.push_back(Mine({Message({OpReturn(strprintf("n%d", i))})})->nHeight);
        LOCK(mutex);
        heights = mined;
    }
    SyncWithValidationInterfaceQueue();
    hooks.hold->Open();
    BOOST_REQUIRE(WaitUntil([&] { return WITH_LOCK(mutex, return order.size()) == 3; }));
    LOCK(mutex);
    BOOST_CHECK(order == std::vector<int32_t>({heights[2], heights[1], heights[0]}));
    record->stop();
}

BOOST_AUTO_TEST_CASE(status_after_stop_needs_no_index)
{
    // After stop(), getStatus() reports the node's best block as the node told it, without reading the block index
    // entry again: the node may free its entries then (the tree's test setups and the GUI's tests do).
    std::shared_ptr<Record> record = Start();
    Catch(*record);
    const uint256 hash = InsecureRand256();
    auto index = std::make_unique<CBlockIndex>();
    index->pprev = const_cast<CBlockIndex*>(Tip());
    index->nHeight = Tip()->nHeight + 1;
    index->nTime = 1234567;
    index->phashBlock = &hash;
    index->BuildSkip();
    uiInterface.NotifyBlockTip(SynchronizationState::POST_INIT, index.get());
    BOOST_REQUIRE_EQUAL(record->getStatus().node_tip, index->nHeight);
    const int32_t height = index->nHeight;
    record->stop();
    // The entry changes, as freed memory may.
    const uint256 other = InsecureRand256();
    index->nHeight = 999999;
    index->nTime = 1;
    index->phashBlock = &other;
    const RecordStatus status = record->getStatus();
    BOOST_CHECK_EQUAL(status.node_tip, height);
    BOOST_CHECK_EQUAL(status.node_tip_time, 1234567);
    BOOST_CHECK(status.node_tip_hash == hash);
    BOOST_CHECK(status.state == State::STOPPED);
    BOOST_CHECK(!record->waitForTip(100));
}

BOOST_AUTO_TEST_CASE(resolve_without_coins_keeps_scripts)
{
    // A transaction record whose first input's coin is known, with its script kept apart, and whose second is still
    // pending, filled in without undo data: the second becomes unavailable, and the brief keeps the paying script it
    // had, which the record itself does not hold.
    const CScript paying = SpendableScript(SPENT_SCRIPT_INLINE_SIZE + 33, 3);
    TxRecord tx;
    tx.txid = InsecureRand256();
    tx.tx_flags = TX_SPENT_PENDING;
    TxInRecord known;
    known.prevout = COutPoint(InsecureRand256(), 0);
    known.spent_state = SpentState::KNOWN;
    known.coin = Coin(CTxOut(5000, CScript()), 70, false, false);
    known.script_apart = uint32_t(paying.size());
    TxInRecord pending;
    pending.prevout = COutPoint(InsecureRand256(), 1);
    tx.vin = {known, pending};
    tx.vout.push_back(TxOutRecord::FromOutput(CTxOut(0, OpReturn("x")), true, 0));
    TxBrief brief;
    brief.txid = tx.txid;
    brief.paid_by_kind = PaidByKind::SCRIPT;
    brief.paid_by = paying;
    brief.n_in = 2;
    brief.n_out = 1;
    brief.n_rows = 1;
    ResolveSpentCoins(tx, brief, nullptr);
    BOOST_CHECK(tx.vin[0].spent_state == SpentState::KNOWN && tx.vin[0].script_apart == paying.size());
    BOOST_CHECK(tx.vin[1].spent_state == SpentState::UNAVAILABLE);
    BOOST_CHECK(brief.paid_by_kind == PaidByKind::SCRIPT);
    BOOST_CHECK(brief.paid_by == paying);
    BOOST_CHECK_EQUAL(brief.fee, -1);
    BOOST_CHECK(brief.n_other == N_OTHER_UNKNOWN);
    // Every coin known, but no undo data to give the scripts kept apart: the payees other than the spent scripts
    // are not counted from empty scripts.
    tx.vin[1].spent_state = SpentState::KNOWN;
    tx.vin[1].coin = Coin(CTxOut(3000, CScript() << OP_TRUE), 71, false, false);
    tx.vout.push_back(TxOutRecord::FromOutput(CTxOut(1000, paying), false, 0));
    ResolveSpentCoins(tx, brief, nullptr);
    BOOST_CHECK(brief.paid_by == paying);
    BOOST_CHECK(brief.n_other == N_OTHER_UNKNOWN);
    BOOST_CHECK_EQUAL(brief.fee, 7000);
}

BOOST_AUTO_TEST_CASE(spent_scripts_after_a_crash)
{
    // A crash after the spent scripts of a block are written and before the batch that refers to them leaves keys
    // that nothing refers to yet. Disconnected, the block's height loses them; filled in again without undo data (it
    // was pruned meanwhile), the height loses them too. Either way every key of every height is counted once.
    const TestCoin coin = Take();
    std::vector<CTxOut> funding;
    for (int i = 0; i < 6; ++i) funding.emplace_back(10000, SpendableScript(MAX_SCRIPT_SIZE, uint8_t(i)));
    funding.emplace_back(coin.value - 100000, m_script);
    const CMutableTransaction fund = Spend({coin}, funding);
    Mine({fund});
    const auto spend = [&](uint32_t first) {
        CMutableTransaction tx;
        for (uint32_t i = first; i < first + 3; ++i) tx.vin.emplace_back(COutPoint(fund.GetHash(), i));
        tx.vout.emplace_back(0, OpReturn(strprintf("after a crash %u", first)));
        tx.vout.emplace_back(20000, m_script);
        return tx;
    };
    const auto all_counted = [&]() {
        uint64_t total = 0;
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        std::unique_ptr<CDBIterator> it(db.NewIterator());
        for (it->SeekToFirst(); it->Valid(); it->Next()) {
            RawKey key;
            BOOST_REQUIRE(it->GetKey(key));
            if (key.bytes.size() > 1 && std::string("bpPrstix").find(char(key.bytes[0])) != std::string::npos) {
                total += key.bytes.size() + it->GetValueSize();
            }
        }
        Stats stats;
        BOOST_REQUIRE(db.Read(uint8_t{prefix::STATS}, stats));
        return stats.logical_bytes == total;
    };
    std::atomic<int> pending_batches{0};
    RecordTestHooks crashing;
    crashing.before_write = [&](const BatchInfo& info) {
        if (info.kind == BatchInfo::Kind::PENDING && ++pending_batches == 2) throw TestCrash();
    };
    const auto crash_in = [&](const CMutableTransaction& tx) {
        pending_batches = 0;
        std::shared_ptr<Record> record = Start(crashing);
        const CBlockIndex* index = Mine({tx});
        Catch(*record);
        BOOST_REQUIRE(WaitUntil([&] { return pending_batches.load() >= 2; }));
        record->stop();
        const HeightBytes stored = BytesAt(m_path, index->nHeight);
        BOOST_REQUIRE_EQUAL(stored.keys.count(prefix::PENDING), 1U);
        BOOST_REQUIRE_EQUAL(stored.keys.at(prefix::SPENT), 3U);
        return index;
    };

    // Disconnected before its coins are filled in again.
    const CBlockIndex* b = crash_in(spend(0));
    RecordTestHooks held;
    held.hold = std::make_shared<WorkerHold>();
    held.hold->Close();
    std::shared_ptr<Record> record = Start(held);
    BOOST_REQUIRE(held.hold->WaitUntilHeld(Ms{20000}));
    Invalidate(b);
    SyncWithValidationInterfaceQueue();
    held.hold->Open();
    Catch(*record, b->pprev);
    record->stop();
    BOOST_CHECK_EQUAL(BytesAt(m_path, b->nHeight).total, 0U);
    BOOST_CHECK(all_counted());

    // Filled in again after its undo data went.
    const CBlockIndex* c = crash_in(spend(3));
    {
        LOCK(cs_main);
        ::g_chainman.m_blockman.PruneOneBlockFile(c->nFile);
        BOOST_REQUIRE(!(c->nStatus & BLOCK_HAVE_UNDO));
    }
    record = Start();
    RowView row;
    BOOST_REQUIRE(WaitUntil([&] {
        return record->readRow({c->nHeight, 0}, row, nullptr) == ReadResult::FOUND && row.tx.paid_by_kind != PaidByKind::PENDING;
    }));
    BOOST_CHECK(row.tx.paid_by_kind == PaidByKind::UNAVAILABLE);
    record->stop();
    const HeightBytes stored = BytesAt(m_path, c->nHeight);
    BOOST_CHECK_EQUAL(stored.keys.count(prefix::SPENT), 0U);
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BlockMeta meta;
        BOOST_REQUIRE(db.Read(HeightKey(prefix::BLOCK, c->nHeight), meta));
        BOOST_CHECK_EQUAL(meta.logical_bytes, stored.total);
    }
    BOOST_CHECK(all_counted());
}

BOOST_AUTO_TEST_CASE(height_for_time)
{
    // A date becomes a height through the record's own block entries. The answer is a visible height with rows whose
    // block time is at least the time asked, whose next lower visible height with rows has an older block; while the
    // block times rise, the lowest such height. Heights that are not visible (outside the coverage, below the floor,
    // above the record's tip) never count, and NOT_FOUND comes only when the newest visible block with rows is older.
    std::shared_ptr<Record> record = Start();
    int32_t out = -1;
    // An empty record: nothing to find, at any time.
    Catch(*record);
    for (const int64_t time : {int64_t{0}, int64_t{Tip()->nTime}, std::numeric_limits<int64_t>::max(), std::numeric_limits<int64_t>::min()}) {
        BOOST_CHECK(record->findHeightForTime(time, out, nullptr) == ReadResult::NOT_FOUND);
    }
    // Blocks with and without rows. The times rise, but twice fall back by less than the median of the blocks before
    // them allows (a block's time must only pass that median).
    const uint32_t base = Tip()->nTime + 100;
    const std::vector<std::pair<int, bool>> plan{{0, true},   {10, false}, {20, true},  {40, true},  {30, true},  {50, false},
                                                 {60, true},  {25, true},  {70, false}, {80, true},  {90, true},  {100, false},
                                                 {110, true}, {105, true}, {120, true}};
    // The height, time and whether it has rows, of each block mined.
    struct Mined {
        int32_t height;
        int64_t time;
        bool rows;
    };
    std::vector<Mined> mined;
    for (const auto& step : plan) {
        std::vector<CTxOut> outputs;
        if (step.second) outputs.emplace_back(0, OpReturn(strprintf("at %d", step.first)));
        const CBlockIndex* index = Process(MakeBlock(Tip(), {}, outputs, base + step.first));
        BOOST_REQUIRE(index == Tip());
        mined.push_back({index->nHeight, int64_t{index->nTime}, step.second});
    }
    Catch(*record);
    const VisibilityRef now = record->getVisibility();

    // Checks every time from before the first block to after the last against what the snapshot shows.
    const auto check = [&](const VisibilityRef& v, const std::string& what) {
        std::vector<Mined> entries;
        for (const Mined& m : mined) {
            if (m.rows && v->IsVisible(m.height)) entries.push_back(m);
        }
        bool sorted = true;
        for (size_t i = 1; i < entries.size(); ++i) sorted = sorted && entries[i - 1].time <= entries[i].time;
        for (int64_t time = int64_t{base} - 3; time <= int64_t{base} + 123; ++time) {
            const ReadResult result = record->findHeightForTime(time, out, v);
            const std::string at = strprintf("%s at %d", what, time - base);
            BOOST_REQUIRE_MESSAGE(result != ReadResult::FAILED, at);
            if (result == ReadResult::NOT_FOUND) {
                BOOST_CHECK_MESSAGE(entries.empty() || entries.back().time < time, at);
                continue;
            }
            const auto it = std::find_if(entries.begin(), entries.end(), [&](const Mined& m) { return m.height == out; });
            BOOST_REQUIRE_MESSAGE(it != entries.end(), strprintf("%s: %d is no visible height with rows", at, out));
            BOOST_CHECK_MESSAGE(it->time >= time, at);
            BOOST_CHECK_MESSAGE(it == entries.begin() || std::prev(it)->time < time, at);
            if (sorted) {
                const auto lowest = std::find_if(entries.begin(), entries.end(), [&](const Mined& m) { return m.time >= time; });
                BOOST_CHECK_MESSAGE(it == lowest, at);
            }
        }
        // Before every block: the lowest visible height with rows. After every block: nothing.
        if (!entries.empty()) {
            BOOST_CHECK(record->findHeightForTime(std::numeric_limits<int64_t>::min(), out, v) == ReadResult::FOUND && out == entries.front().height);
            BOOST_CHECK(record->findHeightForTime(entries.back().time + 1, out, v) == ReadResult::NOT_FOUND);
        }
        BOOST_CHECK(record->findHeightForTime(std::numeric_limits<int64_t>::max(), out, v) == ReadResult::NOT_FOUND);
    };
    check(now, "all");
    // With the times not in order, the search still lands where they pass the time asked: for base + 26 the times
    // pass it from base + 20 to base + 40 and from base + 25 to base + 80; for base + 105 only from base + 90 to
    // base + 110, as base + 105 itself follows a newer block.
    const auto height_of = [&](int offset) {
        for (size_t i = 0; i < plan.size(); ++i) {
            if (plan[i].first == offset) return mined[i].height;
        }
        return -1;
    };
    BOOST_CHECK(record->findHeightForTime(base + 26, out, now) == ReadResult::FOUND);
    BOOST_CHECK(out == height_of(40) || out == height_of(80));
    BOOST_CHECK(record->findHeightForTime(base + 105, out, now) == ReadResult::FOUND);
    BOOST_CHECK_EQUAL(out, height_of(110));

    // Gaps, a floor and a lower tip, as snapshots: each must only see what it shows.
    const auto snapshot = [&](std::vector<HeightRange> coverage, int32_t floor, int32_t live_tip) {
        auto v = std::make_shared<Visibility>(*now);
        v->coverage = std::make_shared<const std::vector<HeightRange>>(std::move(coverage));
        v->floor = floor;
        v->live_tip = live_tip;
        return VisibilityRef{v};
    };
    const int32_t first = mined.front().height;
    const int32_t last = mined.back().height;
    check(snapshot({{first, first + 2}, {first + 5, first + 5}, {first + 9, last}}, -1, last), "gaps");
    check(snapshot({{first, last}}, first + 4, last), "floor");
    check(snapshot({{first, last}}, first + 4, last - 3), "floor and tip");
    check(snapshot({{first + 1, first + 1}, {first + 6, first + 6}, {first + 12, first + 12}}, -1, last), "single heights");
    check(snapshot({{first + 1, first + 1}, {first + 5, first + 5}, {first + 8, first + 8}, {first + 11, last}}, -1, last), "ranges without rows first");
    check(snapshot({{first + 1, first + 1}, {first + 5, first + 5}, {first + 8, first + 8}, {first + 11, first + 11}}, -1, last), "only ranges without rows");
    check(snapshot({}, -1, last), "nothing covered");
    check(snapshot({{first, last}}, last + 1, last), "everything below the floor");
    check(snapshot({{first, last}}, -1, -1), "no tip");

    // A block entry lost while its rows are there, that of base + 80, where the search for base + 55 passes: in a
    // snapshot whose range ends at that height the search finds no entry in the range but rows, and in the record's
    // own it finds the next entry with rows before it. Each read fails and is counted; the worker makes the same
    // read with the record's snapshot, finds the same, and the record fails.
    record->stop();
    const int32_t lost = height_of(80);
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        BOOST_REQUIRE(db.Erase(HeightKey(prefix::BLOCK, lost)));
    }
    record = Start();
    const uint64_t errors = record->getStatus().read_errors;
    BOOST_CHECK(record->findHeightForTime(base + 55, out, snapshot({{first, lost}, {lost + 2, last}}, -1, last)) == ReadResult::FAILED);
    BOOST_CHECK_EQUAL(record->getStatus().read_errors, errors + 1);
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
    BOOST_CHECK(record->getStatus().reason == FailReason::READ_FAILED);
    BOOST_CHECK(record->findHeightForTime(base + 55, out, nullptr) == ReadResult::FAILED);
    BOOST_CHECK_EQUAL(record->getStatus().read_errors, errors + 2);
    record->stop();
    BOOST_CHECK(record->findHeightForTime(base, out, nullptr) == ReadResult::NOT_FOUND);
}

BOOST_AUTO_TEST_CASE(off_heard_at_once)
{
    // The change to OFF is sent at once, however soon it follows the notification before it: the run ends with it,
    // and no later round would send it.
    Options off = RecordOptions();
    off.record = false;
    RecordTestHooks hooks;
    hooks.backfill_gate = [](int32_t) { return true; };
    std::shared_ptr<Record> record = Own(std::make_shared<Record>(m_path, off, hooks));
    Record* const raw = record.get();
    std::atomic<int> offs{0}, added{0};
    std::unique_ptr<interfaces::Handler> handler = record->handleChanged([&](const RecordChange& change) {
        if (change.kinds & RecordChange::ROWS_ADDED) ++added;
        if ((change.kinds & RecordChange::STATUS) && raw->getStatus().state == State::OFF) ++offs;
    });
    record->load();
    record->start();
    for (int i = 0; i < 3; ++i) {
        record->setRecordEnabled(true);
        BOOST_REQUIRE(WaitUntil([&] {
            const State state = record->getStatus().state;
            return state == State::RUNNING || state == State::BACKFILLING;
        }));
        const int before = added;
        Mine({}, {CTxOut(0, OpReturn(strprintf("row %d", i)))});
        BOOST_REQUIRE(WaitUntil([&] { return added > before; }));
        record->setRecordEnabled(false);
        BOOST_CHECK_MESSAGE(WaitUntil([&] { return offs == i + 1; }, Ms{5000}), "switch off " << i << " was not heard");
    }
    handler->disconnect();
    record->stop();
}

BOOST_AUTO_TEST_CASE(any_key_is_a_record)
{
    // A database without the record's facts ('V') is new only when it holds no key of the record at all: with a key of
    // any one prefix, the spent scripts' among them, it fails to open.
    for (const uint8_t key_prefix : {prefix::TIP, prefix::COVERAGE, prefix::STATS, prefix::BLOCK, prefix::PROOF, prefix::ROW, prefix::PIECE,
                                     prefix::TX, prefix::SPENT, prefix::TXID, prefix::PENDING, prefix::END}) {
        const fs::path path = GetDataDir() / strprintf("lone-%c", char(key_prefix));
        {
            CDBWrapper db(path, 1 << 20, false, false, true);
            struct Key {
                uint8_t first;
                void Serialize(CDataStream& s) const { s << first << uint32_t{0}; }
            };
            BOOST_REQUIRE(db.Write(Key{key_prefix}, NoValue()));
        }
        auto record = Own(std::make_shared<Record>(path, RecordOptions()));
        record->load();
        BOOST_CHECK_MESSAGE(record->getStatus().state == State::FAILED && record->getStatus().reason == FailReason::OPEN_FAILED,
                            "prefix " << char(key_prefix));
        record->stop();
    }
}

// ---- Older blocks, pruning, the size limit and the disk guard ----

namespace {

//! Says that the node has pruned, so that its checks of the block index allow blocks without their data, and sets it
//! back at the end.
class HavePruned
{
    const bool m_have_pruned{fHavePruned};

public:
    HavePruned() { fHavePruned = true; }
    ~HavePruned() { fHavePruned = m_have_pruned; }
};

//! Sets the node's prune mode for the records a case makes (a record reads it when it is made), and the mode it had
//! again at the end. Made after the case has mined its blocks: the node itself would prune while it connects them.
class PruneMode
{
    const bool m_mode{fPruneMode};
    HavePruned m_have_pruned;

public:
    PruneMode() { fPruneMode = true; }
    ~PruneMode() { fPruneMode = m_mode; }
};

//! The lines of the record's log events of one kind, as numbers: the integer arguments of each line.
std::vector<std::vector<int64_t>> Numbers(const LogLines& lines, LogEvent event)
{
    std::string text{GetLogEventFormat(event).text};
    const std::string head = std::string(LOG_PREFIX) + " " + text.substr(0, text.find("%s"));
    std::vector<std::vector<int64_t>> out;
    for (const std::string& line : lines.Containing(head)) {
        std::vector<int64_t> numbers;
        const std::string tail = line.substr(line.find(head) + head.size());
        int64_t value = 0;
        bool in_number = false;
        for (const char c : tail) {
            if (c >= '0' && c <= '9') {
                value = value * 10 + (c - '0');
                in_number = true;
            } else if (in_number) {
                numbers.push_back(value);
                value = 0;
                in_number = false;
            }
        }
        if (in_number) numbers.push_back(value);
        out.push_back(numbers);
    }
    return out;
}

//! A block whose coinbase has `rows` OP_RETURN outputs of `size` bytes made from `seed`, for the record's callbacks
//! only: its rows need no coins.
std::shared_ptr<const CBlock> RowsBlock(uint32_t seed, size_t rows, size_t size)
{
    CMutableTransaction coinbase;
    coinbase.vin.resize(1);
    coinbase.vin[0].scriptSig = CScript() << OP_0 << ToByteVector(ArithToUint256(arith_uint256(seed)));
    for (size_t i = 0; i < rows; ++i) coinbase.vout.emplace_back(0, Script(MakeScript(size, -1, seed * 1000 + uint32_t(i))));
    auto block = std::make_shared<CBlock>();
    block->vtx.push_back(MakeTransactionRef(coinbase));
    block->hashMerkleRoot = BlockMerkleRoot(*block);
    return block;
}

//! The record's totals and the logical bytes of its block entries, read from a database the record has closed.
std::pair<Stats, uint64_t> StoredTotals(const fs::path& path)
{
    CDBWrapper db(path, 1 << 20, false, false, true);
    Stats stats;
    BOOST_REQUIRE(db.Read(uint8_t{prefix::STATS}, stats));
    uint64_t entries = 0;
    std::unique_ptr<CDBIterator> it(db.NewIterator());
    for (it->Seek(uint8_t{prefix::BLOCK}); it->Valid(); it->Next()) {
        RawKey key;
        BOOST_REQUIRE(it->GetKey(key));
        if (key.bytes.empty() || key.bytes[0] != prefix::BLOCK) break;
        BlockMeta meta;
        BOOST_REQUIRE(it->GetValue(meta));
        entries += meta.logical_bytes;
    }
    return {stats, entries};
}

//! Replaces one byte of a block's data in its file and gives back the byte it held.
uint8_t ChangeBlockByte(const CBlockIndex* index, uint32_t offset, uint8_t value)
{
    LOCK(cs_main);
    std::fstream file(GetBlockPosFilename(index->GetBlockPos()).string(), std::ios::in | std::ios::out | std::ios::binary);
    BOOST_REQUIRE(file.good());
    char old = 0;
    file.seekg(index->nDataPos + offset);
    file.read(&old, 1);
    file.seekp(index->nDataPos + offset);
    const char c = char(value);
    file.write(&c, 1);
    return uint8_t(old);
}

} // namespace

BOOST_AUTO_TEST_CASE(backfill_newest_first)
{
    // Blocks the node connected before the record existed are read newest first, and on a node that does not prune
    // only once the node's initial download has ended. Their rows are added, but not counted as new.
    LogInstance().EnableCategory(BCLog::BENCH);
    LogLines lines;
    for (int i = 0; i < 6; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("old %d", i)))});
    const CBlockIndex* tip = Tip();
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    std::shared_ptr<Record> record = Start(hooks);
    Changes changes(*record);
    Catch(*record);
    uiInterface.NotifyBlockTip(SynchronizationState::INIT_DOWNLOAD, tip);
    m_backfill = true;
    Rounds(*hooks.hold);
    BOOST_CHECK(Numbers(lines, LogEvent::OLDER_BLOCK).empty());
    RecordStatus status = record->getStatus();
    BOOST_CHECK(status.state == State::BACKFILLING);
    // A new record covers nothing yet: every height up to its tip is to be read.
    BOOST_CHECK_EQUAL(status.backfill_height, tip->nHeight);
    BOOST_CHECK_EQUAL(record->getVisibility()->GapHeights(GapReason::PENDING), uint64_t(tip->nHeight) + 1);

    uiInterface.NotifyBlockTip(SynchronizationState::POST_INIT, tip);
    // The record writes a batch's lines after it publishes the batch, and the line that every height was read after
    // the lines of the last batch.
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING && !Numbers(lines, LogEvent::BACKFILL_DONE).empty(); }));
    std::vector<int64_t> heights;
    int64_t rows = 0;
    for (const std::vector<int64_t>& line : Numbers(lines, LogEvent::OLDER_BLOCK)) {
        heights.push_back(line.at(0));
        rows += line.at(1);
    }
    BOOST_REQUIRE_EQUAL(heights.size(), size_t(tip->nHeight) + 1);
    for (size_t i = 0; i < heights.size(); ++i) BOOST_CHECK_EQUAL(heights[i], tip->nHeight - int64_t(i));
    BOOST_CHECK_EQUAL(rows, 6);
    status = record->getStatus();
    BOOST_CHECK_EQUAL(status.backfill_height, -1);
    BOOST_CHECK_EQUAL(status.rows, 6U);
    BOOST_CHECK_EQUAL(status.blocks, 6U);
    BOOST_CHECK_EQUAL(status.oldest_visible, 0);
    BOOST_CHECK(record->getVisibility()->gaps->empty());
    BOOST_CHECK_EQUAL(AllRows(*record, false).size(), 6U);
    BOOST_CHECK(WaitUntil([&] { return changes.ReportedAll(RecordChange::ROWS_ADDED, 0, tip->nHeight); }));
    BOOST_CHECK_EQUAL(changes.NewRows(), 0U);
    BOOST_CHECK_EQUAL(Numbers(lines, LogEvent::BACKFILL_DONE).size(), 1U);

    // A block the node connects now counts as new.
    Mine({}, {CTxOut(0, OpReturn("new"))});
    Catch(*record);
    BOOST_CHECK(WaitUntil([&] { return changes.NewRows() == 1; }));
    record->stop();
    LogInstance().DisableCategory(BCLog::BENCH);
}

BOOST_AUTO_TEST_CASE(pruned_gaps)
{
    // On a node that prunes, heights whose blocks are gone are gaps with the reason PRUNED: the record reads what
    // is on disk and is RUNNING, with the oldest visible height and its block's time.
    HavePruned have_pruned;
    LogLines lines;
    std::vector<const CBlockIndex*> gone;
    for (int i = 0; i < 3; ++i) gone.push_back(Mine({}, {CTxOut(0, OpReturn(strprintf("gone %d", i)))}));
    {
        LOCK(cs_main);
        ::g_chainman.m_blockman.PruneOneBlockFile(gone.back()->nFile);
    }
    const CBlockIndex* last_gone = gone.back();
    std::vector<const CBlockIndex*> kept;
    for (int i = 0; i < 4; ++i) kept.push_back(Mine({}, {CTxOut(0, OpReturn(strprintf("kept %d", i)))}));
    PruneMode pruned;
    m_backfill = true;
    std::shared_ptr<Record> record = Start();
    // The line that counts the gaps comes after the state RUNNING.
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING && !Numbers(lines, LogEvent::BACKFILL_DONE).empty(); }));
    const VisibilityRef v = record->getVisibility();
    BOOST_CHECK(*v->gaps == std::vector<GapRange>({{0, last_gone->nHeight, GapReason::PRUNED}}));
    BOOST_CHECK_EQUAL(v->GapHeights(GapReason::PRUNED), uint64_t(last_gone->nHeight) + 1);
    const RecordStatus status = record->getStatus();
    BOOST_CHECK(status.pruned);
    BOOST_CHECK_EQUAL(status.oldest_visible, kept.front()->nHeight);
    BOOST_CHECK_EQUAL(status.oldest_visible_time, kept.front()->GetBlockTime());
    BOOST_CHECK_EQUAL(AllRows(*record, false).size(), 4U);
    const std::vector<std::vector<int64_t>> done = Numbers(lines, LogEvent::BACKFILL_DONE);
    BOOST_REQUIRE_EQUAL(done.size(), 1U);
    BOOST_CHECK(done[0] == std::vector<int64_t>({last_gone->nHeight + 1, 0, 0}));
    record->stop();

    // The next start: every height left to read is gone, and the worker's first step walks them all. The line that
    // sums the reading up is written all the same.
    LogLines again;
    record = Start();
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING && !Numbers(again, LogEvent::BACKFILL_DONE).empty(); }));
    BOOST_CHECK(Numbers(again, LogEvent::BACKFILL_DONE).at(0) == std::vector<int64_t>({last_gone->nHeight + 1, 0, 0}));
    record->stop();
}

BOOST_AUTO_TEST_CASE(prune_during_backfill)
{
    // The node deletes the block files while the record reads them. No read throws, the node is not stopped, the
    // blocks read before are written and the rest are PRUNED gaps. (On Linux a file can be deleted while it is open;
    // the read under cs_main that keeps this from failing on Windows is checked by hand.)
    for (int i = 0; i < 8; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("row %d", i)))});
    PruneMode pruned;
    const CBlockIndex* tip = Tip();
    std::atomic<int32_t> pruned_after{-1};
    RecordTestHooks hooks;
    hooks.backfill_read = [&](int32_t height) {
        if (height != tip->nHeight - 3 || pruned_after >= 0) return;
        LOCK(cs_main);
        const int file = tip->nFile;
        ::g_chainman.m_blockman.PruneOneBlockFile(file);
        UnlinkPrunedFiles({file});
        pruned_after = height;
    };
    m_backfill = true;
    std::shared_ptr<Record> record = Start(hooks);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    BOOST_CHECK(!ShutdownRequested());
    BOOST_REQUIRE_EQUAL(pruned_after.load(), tip->nHeight - 3);
    const VisibilityRef v = record->getVisibility();
    // The blocks read before the files went are covered; every height below them is a gap whose block is gone.
    BOOST_CHECK(*v->coverage == std::vector<HeightRange>({{tip->nHeight - 3, tip->nHeight}}));
    BOOST_CHECK(*v->gaps == std::vector<GapRange>({{0, tip->nHeight - 4, GapReason::PRUNED}}));
    BOOST_CHECK(record->getStatus().reason == FailReason::NONE);
    record->stop();
}

BOOST_AUTO_TEST_CASE(unreadable_block)
{
    // A block whose bytes no longer hash to its header, or whose transactions no longer give its merkle root, is
    // unreadable: a gap with that reason, stored, and read again at the next start.
    for (int i = 0; i < 5; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("row %d", i)))});
    const CBlockIndex* tip = Tip();
    const CBlockIndex* header_bad = tip->GetAncestor(tip->nHeight - 1);
    const CBlockIndex* body_bad = tip->GetAncestor(tip->nHeight - 3);
    const uint32_t body_size = uint32_t(::GetSerializeSize(*WITH_LOCK(m_blocks_mutex, return m_blocks.at(body_bad->GetBlockHash())), PROTOCOL_VERSION));
    // The block's version (its first byte), and the last byte of its last transaction (its lock time).
    const uint8_t header_byte = ChangeBlockByte(header_bad, 0, 0x7e);
    const uint8_t body_byte = ChangeBlockByte(body_bad, body_size - 1, 0x7e);
    LogLines lines;
    m_backfill = true;
    std::shared_ptr<Record> record = Start();
    // The line that counts the gaps comes after the state RUNNING.
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING && !Numbers(lines, LogEvent::BACKFILL_DONE).empty(); }));
    VisibilityRef v = record->getVisibility();
    BOOST_CHECK(*v->gaps == std::vector<GapRange>({{body_bad->nHeight, body_bad->nHeight, GapReason::UNREADABLE},
                                                   {header_bad->nHeight, header_bad->nHeight, GapReason::UNREADABLE}}));
    BOOST_CHECK(!v->IsVisible(body_bad->nHeight) && v->IsVisible(body_bad->nHeight + 1));
    const std::vector<std::vector<int64_t>> done = Numbers(lines, LogEvent::BACKFILL_DONE);
    BOOST_REQUIRE_EQUAL(done.size(), 1U);
    BOOST_CHECK(done[0] == std::vector<int64_t>({0, 2, 0}));
    record->stop();
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        StoredCoverage stored;
        BOOST_REQUIRE(db.Read(uint8_t{prefix::COVERAGE}, stored));
        BOOST_CHECK(stored.unreadable == std::vector<HeightRange>({{body_bad->nHeight, body_bad->nHeight}, {header_bad->nHeight, header_bad->nHeight}}));
    }

    // Repaired, the blocks are read at the next start, and the record holds their rows.
    ChangeBlockByte(header_bad, 0, header_byte);
    ChangeBlockByte(body_bad, body_size - 1, body_byte);
    record = Start();
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING && record->getVisibility()->gaps->empty(); }));
    BOOST_CHECK_EQUAL(RowsAt(*record, body_bad->nHeight).size(), 1U);
    BOOST_CHECK_EQUAL(RowsAt(*record, header_bad->nHeight).size(), 1U);
    Problems problems;
    CheckHolds(*record, record->getVisibility(), Tip(), problems);
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
    record->stop();
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        StoredCoverage stored;
        BOOST_REQUIRE(db.Read(uint8_t{prefix::COVERAGE}, stored));
        BOOST_CHECK(stored.unreadable.empty());
    }
}

namespace {

constexpr uint64_t MIB{uint64_t{1} << 20};

//! Whether a piece the record compacts holds the keys of one height, or of one two-byte txid prefix: the smallest
//! piece it makes (CompactionPieces).
bool OneKeyPiece(const std::vector<unsigned char>& begin, const std::vector<unsigned char>& end)
{
    const auto number = [](const std::vector<unsigned char>& key, size_t from) {
        uint64_t n = 0;
        for (size_t i = from; i < key.size(); ++i) n = (n << 8) | key[i];
        return n;
    };
    if (end.size() == 1) return false; // up to the end of the prefix
    return begin.size() == end.size() && begin.size() > 1 && begin[0] == end[0] && number(end, 1) == number(begin, 1) + 1;
}

//! The size of the files of a record's directory.
uint64_t FilesSize(const fs::path& path)
{
    uint64_t size = 0;
    for (fs::directory_iterator it(path), end; it != end; ++it) {
        boost::system::error_code error;
        const uintmax_t file = fs::file_size(it->path(), error);
        if (!error) size += file;
    }
    return size;
}

} // namespace

BOOST_AUTO_TEST_CASE(cap_trim)
{
    // 200,000 rows over 20,000 heights, then a size limit of half the files. The record removes its oldest heights
    // until its count of its bytes is at the target (TRIM_TARGET_PERCENT of the limit, scaled by how much larger the
    // files are than that count) and no further, and tells its listeners which heights went: one batch raises the
    // floor and the removal counter, and the batches after it erase the heights below the floor without raising
    // the counter. Then it compacts in pieces of at most the bound (made 256 KiB here, so that the pieces must be
    // split: every prefix of keys, the transactions' keys too, as the database estimates them; a piece above it is
    // one height or one two-byte txid prefix), after which the files are within the limit. The newest tenth of the
    // heights all stay, and a higher limit brings nothing back. The files are taken to be `scale` times their size,
    // so that the smallest limit setMaxSize takes is half of them.
    constexpr int HEIGHTS{20000};
    std::atomic<double> scale{1.0};
    Mutex mutex;
    std::vector<uint64_t> sizes;                   // what the record measured
    std::vector<std::pair<int32_t, uint64_t>> trims; // the floor and the record's count of its bytes after each trim
    uint64_t logical_before = 0;                   // that count before the first trim
    size_t trims_before_compaction = 0;
    constexpr uint64_t PIECE_BOUND{256 << 10};
    size_t pieces = 0;
    std::map<uint8_t, size_t> pieces_by_prefix;
    std::vector<std::string> oversized;
    std::atomic<int> floor_batches{0}, erase_batches{0};
    int floor_batches_before_compaction = 0, erase_batches_before_compaction = 0;
    Problems problems;
    Record* raw = nullptr;
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    hooks.compact_piece_bytes = PIECE_BOUND;
    // The steps of the compaction's plan, and the most estimates one made.
    std::atomic<size_t> plan_steps{0}, most_estimates{0};
    hooks.planned = [&](size_t estimates) {
        ++plan_steps;
        if (estimates > most_estimates) most_estimates = estimates;
    };
    hooks.file_size = [&] {
        const uint64_t size = uint64_t(double(FilesSize(m_path)) * scale);
        LOCK(mutex);
        sizes.push_back(size);
        return size;
    };
    hooks.before_write = [&](const BatchInfo& info) {
        if (info.kind != BatchInfo::Kind::TRIM) return;
        const VisibilityRef v = raw->getVisibility();
        const uint64_t published = v->removals;
        // What the batch does, from what it writes and not from its own flags: it raises the floor, or it keeps the
        // published floor and coverage.
        if ((info.floor > v->floor) != info.uncovers) problems.Add("a batch of a trim that raises the floor says otherwise");
        if (info.floor == v->floor && info.coverage.Ranges() != *v->coverage) problems.Add("an erase batch changed the coverage");
        if (info.uncovers) {
            // The batch of the floor: the removal counter is raised before it reaches the files, and it erases nothing.
            ++floor_batches;
            if (info.removals != published + 1) problems.Add("the floor was written before the counter rose");
            if (info.erases || info.erases_hidden) problems.Add("the batch of the floor erased rows");
        } else {
            // The heights below the published floor, which no reader's snapshot shows: the counter stays.
            ++erase_batches;
            if (!info.erases_hidden || info.erases) problems.Add("a batch of a trim erased rows that a reader sees");
            if (info.removals != published) problems.Add("erasing below the floor raised the counter");
        }
    };
    hooks.after_write = [&](const BatchInfo& info) {
        LOCK(mutex);
        if (info.kind == BatchInfo::Kind::TRIM) {
            trims.emplace_back(info.floor, info.logical_bytes);
        } else if (trims.empty()) {
            logical_before = info.logical_bytes;
        }
    };
    hooks.compacting = [&](const std::vector<unsigned char>& begin, const std::vector<unsigned char>& end, uint64_t estimate) {
        LOCK(mutex);
        if (pieces++ == 0) {
            trims_before_compaction = trims.size();
            floor_batches_before_compaction = floor_batches;
            erase_batches_before_compaction = erase_batches;
        }
        ++pieces_by_prefix[begin.at(0)];
        // (The estimate when the piece is compacted, after the pieces before it, differs a little from the one its
        // plan took.)
        if (estimate > 2 * PIECE_BOUND && !OneKeyPiece(begin, end)) {
            oversized.push_back(strprintf("prefix %c, %u bytes", char(begin.at(0)), estimate));
        }
    };
    std::shared_ptr<Record> record = Make(hooks);
    raw = record.get();
    record->load();
    record->start();
    Changes changes(*record);
    const CBlockIndex* prev = Tip();
    const int32_t first = prev->nHeight + 1;
    for (int i = 0; i < HEIGHTS; ++i) {
        const CBlockIndex* index = Fake(prev, ArithToUint256(arith_uint256(i + 1) << 128));
        record->BlockConnected(RowsBlock(uint32_t(i + 1), 10, 200), index);
        prev = index;
        // In bursts the queue's bound never reaches, so that no block is left out.
        if (i % 1000 == 999) BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->live_tip == prev->nHeight; }, Ms{120000}));
    }
    const int32_t tip = prev->nHeight;
    BOOST_REQUIRE_EQUAL(record->getStatus().rows, uint64_t{HEIGHTS} * 10);

    const uint64_t cap = 100 * MIB;
    scale = 2.0 * double(cap) / double(FilesSize(m_path));
    BOOST_REQUIRE(record->setMaxSize(cap));
    BOOST_CHECK_EQUAL(record->getStatus().cap_bytes, cap);
    // Done when the files, measured after the compaction, are within the limit.
    BOOST_REQUIRE(WaitUntil([&] { LOCK(mutex); return pieces > 0 && !sizes.empty() && sizes.back() <= cap; }, Ms{120000}));
    const VisibilityRef v = record->getVisibility();
    BOOST_CHECK(!record->setMaxSize(cap - 1)); // the record's state is as it was
    {
        LOCK(mutex);
        BOOST_REQUIRE(!trims.empty() && trims_before_compaction > 0);
        // One floor, then the heights below it in slices; the compaction brought the files within the limit, so
        // that no other trim followed.
        BOOST_CHECK_EQUAL(floor_batches_before_compaction, 1);
        BOOST_CHECK(erase_batches_before_compaction >= 2);
        BOOST_CHECK_EQUAL(floor_batches.load(), 1);
        // The target the first trim took: from the size measured when the limit was set.
        uint64_t trigger = 0;
        for (const uint64_t size : sizes) {
            if (size > cap) {
                trigger = size;
                break;
            }
        }
        BOOST_REQUIRE(trigger > 0);
        const double target = double(cap) * TRIM_TARGET_PERCENT / 100.0 * double(logical_before) / double(trigger);
        const std::pair<int32_t, uint64_t> first_trim = trims.at(trims_before_compaction - 1);
        const double per_height = double(logical_before) / HEIGHTS;
        // It stops at the target, not further: the last height it removed was needed.
        BOOST_CHECK(double(first_trim.second) <= target);
        BOOST_CHECK(double(first_trim.second) + 2 * per_height > target);
        // The floor stops within 2 % of the height that the target predicts.
        const double predicted = first + (double(logical_before) - target) / per_height;
        BOOST_CHECK_MESSAGE(std::abs(double(first_trim.first) - predicted) <= 0.02 * HEIGHTS,
                            "floor " << first_trim.first << ", predicted " << predicted);
        // Every prefix of keys is compacted, none in a piece larger than the bound but for one height or one txid
        // prefix; the rows' and the transactions' keys had to be split (how many pieces there are depends on what
        // the database has compacted by itself meanwhile: CompactionPieces).
        for (const uint8_t p : {prefix::BLOCK, prefix::PROOF, prefix::ROW, prefix::PIECE, prefix::TX, prefix::SPENT, prefix::PENDING, prefix::TXID}) {
            BOOST_CHECK_MESSAGE(pieces_by_prefix[p] >= 1, "no piece of prefix " << char(p));
        }
        BOOST_CHECK(pieces_by_prefix[prefix::ROW] > 1);
        BOOST_CHECK(pieces_by_prefix[prefix::TXID] > 1);
        // A step of the plan makes at most PLAN_ESTIMATES_A_STEP estimates; the plan took more steps than prefixes.
        BOOST_CHECK(most_estimates <= PLAN_ESTIMATES_A_STEP);
        BOOST_CHECK(plan_steps > 8U);
        for (const std::string& piece : oversized) BOOST_ERROR("a piece above the bound: " << piece);
    }
    // The newest tenth of the heights all stay; the heights below the floor are gone, and listeners heard of them.
    BOOST_CHECK(v->floor > first);
    for (int32_t h = tip - HEIGHTS / 10; h <= tip; ++h) {
        if (!v->IsVisible(h)) {
            BOOST_ERROR("height " << h << " of the newest tenth is not visible");
            break;
        }
    }
    BOOST_CHECK_EQUAL(RowsAt(*record, tip - HEIGHTS / 10).size(), 10U);
    BOOST_CHECK(!v->IsVisible(v->floor - 1));
    BOOST_CHECK(v->gaps->empty() || v->gaps->front().lo >= v->floor);
    BOOST_CHECK(WaitUntil([&] { return changes.ReportedAll(RecordChange::ROWS_REMOVED, first, v->floor - 1); }));
    BOOST_CHECK_EQUAL(record->getStatus().rows, uint64_t(tip - v->floor + 1) * 10);

    // A higher limit, or none, brings nothing back.
    BOOST_REQUIRE(record->setMaxSize(0));
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().cap_bytes == 0; }));
    Rounds(*hooks.hold);
    BOOST_CHECK_EQUAL(record->getVisibility()->floor, v->floor);
    BOOST_CHECK(!record->getVisibility()->IsVisible(v->floor - 1));
    record->stop();
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
    // The record's count of its bytes is the sum of its block entries' counts.
    const std::pair<Stats, uint64_t> totals = StoredTotals(m_path);
    BOOST_CHECK_EQUAL(totals.first.logical_bytes, totals.second);
}

BOOST_AUTO_TEST_CASE(compaction_pieces)
{
    // The heights a trim removed are compacted in consecutive pieces that together are the whole range, each of at
    // most the bound by the database's estimate, or of a single height; the range is halved until they are.
    const auto estimate = [](HeightRange range) { return uint64_t(int64_t{range.hi} - range.lo + 1) * 1000; };
    for (const HeightRange heights : {HeightRange{0, 0}, HeightRange{10, 9999}, HeightRange{5, 5004}, HeightRange{0, 16383}}) {
        const std::vector<HeightRange> pieces = CompactionPieces(heights, 2000000, estimate);
        BOOST_REQUIRE(!pieces.empty());
        BOOST_CHECK_EQUAL(pieces.front().lo, heights.lo);
        BOOST_CHECK_EQUAL(pieces.back().hi, heights.hi);
        for (size_t i = 0; i < pieces.size(); ++i) {
            BOOST_CHECK(estimate(pieces[i]) <= 2000000 || pieces[i].lo == pieces[i].hi);
            if (i > 0) BOOST_CHECK_EQUAL(pieces[i].lo, pieces[i - 1].hi + 1);
        }
        // Halving stops as soon as a piece fits: never below half the bound, apart from the range's own size.
        if (estimate(heights) > 2000000) {
            for (const HeightRange& piece : pieces) BOOST_CHECK(estimate(piece) > 1000000 - 1000);
        } else {
            BOOST_CHECK_EQUAL(pieces.size(), 1U);
        }
    }
    // A single height larger than the bound is one piece; an empty range none.
    BOOST_CHECK(CompactionPieces({7, 7}, 10, estimate) == std::vector<HeightRange>({{7, 7}}));
    BOOST_CHECK(CompactionPieces({8, 7}, 10, estimate).empty());
}

BOOST_AUTO_TEST_CASE(max_size_switch)
{
    // setMaxSize takes 0 or a limit from MIN_MAX_SIZE_MIB to MAX_MAX_SIZE_MIB mebibytes, in bytes, and returns false,
    // changing nothing, for any other value, before init has loaded the record and after it stopped. A limit the files
    // are at removes nothing; one byte under their size removes the oldest heights at once. While the record is off
    // the limit is kept, and it applies when the record runs again.
    std::atomic<uint64_t> files{0}; // the size the files are taken to have at the next measurement; 0: their own
    std::atomic<uint64_t> sticky{0}; // the size they are taken to have at every measurement; 0: as `files`
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    hooks.file_size = [&] {
        if (sticky) return sticky.load();
        const uint64_t size = files.exchange(0);
        return size ? size : FilesSize(m_path);
    };
    LogLines lines;
    std::shared_ptr<Record> record = Make(hooks);
    const StopAtEnd stop_at_end(record);
    BOOST_CHECK(!record->setMaxSize(100 * MIB));
    BOOST_CHECK_EQUAL(record->getStatus().cap_bytes, 0U);
    record->load();
    record->start();
    for (const uint64_t refused : {uint64_t{1}, 100 * MIB - 1, uint64_t(MAX_MAX_SIZE_MIB) * MIB + 1, std::numeric_limits<uint64_t>::max()}) {
        BOOST_CHECK(!record->setMaxSize(refused));
        BOOST_CHECK_EQUAL(record->getStatus().cap_bytes, 0U);
    }
    for (const uint64_t taken : {100 * MIB, uint64_t(MAX_MAX_SIZE_MIB) * MIB, uint64_t{0}}) {
        BOOST_CHECK(record->setMaxSize(taken));
        BOOST_CHECK_EQUAL(record->getStatus().cap_bytes, taken);
    }
    std::vector<const CBlockIndex*> mined;
    for (int i = 0; i < 6; ++i) mined.push_back(Mine({}, {CTxOut(0, OpReturn(strprintf("row %d", i)))}));
    Catch(*record);
    m_backfill = true;
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    const size_t trimmed_lines = Numbers(lines, LogEvent::TRIMMED).size();

    // At the limit: measured at once, nothing goes.
    files = 100 * MIB;
    BOOST_REQUIRE(record->setMaxSize(100 * MIB));
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().size_bytes == 100 * MIB; }));
    Rounds(*hooks.hold);
    BOOST_CHECK_EQUAL(record->getVisibility()->floor, -1);
    BOOST_CHECK_EQUAL(Numbers(lines, LogEvent::TRIMMED).size(), trimmed_lines);

    // One byte over it: the oldest heights go at once.
    files = 100 * MIB + 1;
    BOOST_REQUIRE(record->setMaxSize(100 * MIB));
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->floor > 0; }));
    const int32_t floor = record->getVisibility()->floor;
    BOOST_CHECK(floor > mined.front()->nHeight);
    BOOST_CHECK(record->getVisibility()->IsVisible(mined.back()->nHeight));

    // Off: the limit is kept and taken; switched on, the record measures its files and applies it. The status shows
    // what the snapshot shows: no floor while the record is off.
    record->setRecordEnabled(false);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::OFF; }));
    BOOST_CHECK_EQUAL(record->getStatus().floor, -1);
    BOOST_CHECK_EQUAL(record->getVisibility()->floor, -1);
    BOOST_CHECK(record->setMaxSize(200 * MIB));
    BOOST_CHECK_EQUAL(record->getStatus().cap_bytes, 200 * MIB);
    // (Switched off right after its trim, the record may owe the trim's compaction: it does that first, and the
    // measurement that counts comes after it. So the files are taken to be over the limit until the floor rises.)
    sticky = 200 * MIB + 1;
    record->setRecordEnabled(true);
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->floor > floor; }));
    sticky = 0;
    BOOST_CHECK_EQUAL(record->getStatus().cap_bytes, 200 * MIB);
    BOOST_CHECK_EQUAL(record->getStatus().floor, record->getVisibility()->floor);
    record->stop();
    BOOST_CHECK_EQUAL(record->getStatus().floor, -1);
    BOOST_CHECK(!record->setMaxSize(100 * MIB));
    BOOST_CHECK_EQUAL(record->getStatus().cap_bytes, 200 * MIB);
}

BOOST_AUTO_TEST_CASE(trim_stops_when_limit_raised)
{
    // A trim first finds its floor, then writes it, then erases the heights below it. When the limit is taken away
    // while the floor is being found, nothing is removed. When it is taken away after the floor was written, the
    // heights below the floor are erased all the same: no reader can see them any more.
    for (const bool before_floor : {true, false}) {
        const fs::path path = GetDataDir() / strprintf("trim-stops-%d", int(before_floor));
        std::atomic<uint64_t> files{0};
        std::atomic<bool> armed{false};
        std::atomic<int> trims{0};
        std::atomic<int32_t> floor_written{-1};
        Record* raw = nullptr;
        RecordTestHooks hooks;
        hooks.hold = std::make_shared<WorkerHold>();
        hooks.file_size = [&] {
            const uint64_t size = files.exchange(0);
            return size ? size : FilesSize(path);
        };
        // The worker's first look at a block entry after the limit was set is the trim finding its floor.
        hooks.on_read = [&](uint8_t prefix_byte, bool worker) {
            if (before_floor && worker && prefix_byte == prefix::BLOCK && armed.exchange(false)) BOOST_CHECK(raw->setMaxSize(0));
        };
        hooks.after_write = [&](const BatchInfo& info) {
            if (info.kind != BatchInfo::Kind::TRIM) return;
            ++trims;
            if (!info.uncovers) return;
            floor_written = info.floor;
            if (!before_floor) BOOST_CHECK(raw->setMaxSize(0));
        };
        LogLines lines;
        auto record = Own(std::make_shared<Record>(path, RecordOptions(), hooks));
        raw = record.get();
        record->load();
        record->start();
        const CBlockIndex* prev = Tip();
        for (int i = 0; i < 3000; ++i) {
            const CBlockIndex* index = Fake(prev, ArithToUint256(arith_uint256(i + 1) << 128));
            record->BlockConnected(RowsBlock(uint32_t(i + 1), 10, 200), index);
            prev = index;
            if (i % 1000 == 999) BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->live_tip == prev->nHeight; }, Ms{120000}));
        }
        const uint64_t rows = record->getStatus().rows;
        // Files taken to be a hundred times over the limit: the trim would remove nearly every height.
        files = 100 * 100 * MIB;
        armed = true;
        BOOST_REQUIRE(record->setMaxSize(100 * MIB));
        if (before_floor) {
            BOOST_REQUIRE(WaitUntil([&] { return !armed && record->getStatus().cap_bytes == 0; }));
            // The worker has given the trim up when it looks at the limit again: rounds in which it would write a
            // floor.
            Rounds(*hooks.hold);
            BOOST_CHECK_EQUAL(trims.load(), 0);
            BOOST_CHECK_EQUAL(record->getVisibility()->floor, -1);
            BOOST_CHECK_EQUAL(record->getStatus().rows, rows);
            BOOST_CHECK(Numbers(lines, LogEvent::TRIMMED).empty());
        } else {
            BOOST_REQUIRE(WaitUntil([&] { return floor_written > 0; }));
            // Every height below the floor goes, and the floor stays where it was written.
            BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().rows == uint64_t(prev->nHeight - floor_written + 1) * 10; }, Ms{120000}));
            BOOST_CHECK_EQUAL(record->getVisibility()->floor, floor_written.load());
            BOOST_CHECK(floor_written > prev->nHeight - 100);
            BOOST_CHECK_EQUAL(Numbers(lines, LogEvent::TRIMMED).size(), 1U);
        }
        BOOST_CHECK_EQUAL(record->getStatus().cap_bytes, 0U);
        record->stop();
        const std::pair<Stats, uint64_t> totals = StoredTotals(path);
        BOOST_CHECK_EQUAL(totals.first.logical_bytes, totals.second);
    }
}

BOOST_AUTO_TEST_CASE(pruned_default_cap_kept)
{
    // The default limit of a pruned node is the prune target when that is larger than 1 GiB, and so can be above the
    // largest limit setMaxSize takes: the record starts with it and reports it, and setMaxSize does not take it.
    NodeFacts facts;
    facts.prune_mode = true;
    facts.prune_target_bytes = 10000000 * MIB;
    Options options = RecordOptions();
    options.max_size_bytes = DefaultMaxSizeBytes(facts);
    BOOST_REQUIRE_EQUAL(options.max_size_bytes, 10000000 * MIB);
    RecordTestHooks hooks;
    hooks.backfill_gate = [](int32_t) { return true; };
    auto record = Own(std::make_shared<Record>(m_path, options, hooks));
    BOOST_CHECK_EQUAL(record->getStatus().cap_bytes, 10000000 * MIB);
    record->load();
    record->start();
    Mine({}, {CTxOut(0, OpReturn("kept"))});
    Catch(*record);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    BOOST_CHECK(!record->setMaxSize(10000000 * MIB));
    BOOST_CHECK_EQUAL(record->getStatus().cap_bytes, 10000000 * MIB);
    BOOST_CHECK_EQUAL(record->getVisibility()->floor, -1);
    record->stop();
}

BOOST_AUTO_TEST_CASE(disk_guard)
{
    // With less free space than it needs (the node's own minimum, DISK_MARGIN_BYTES and the node's next flush) the
    // record writes nothing at all: PAUSED_LOW_DISK, with the space it needs; no batch, neither of the node's blocks
    // nor of the upkeep (the backfill is opened while paused, with heights to read); what it holds stays readable and
    // its tip stays behind the node's. When the space is back, found at the next look, the state is BACKFILLING while
    // a height is still to read and RUNNING when none is, and the blocks that waited are written.
    std::atomic<uint64_t> free_bytes{std::numeric_limits<uint64_t>::max()};
    std::atomic<int> measured{0};
    std::atomic<bool> paused{false};
    Problems problems;
    RecordTestHooks hooks;
    hooks.free_space = [&] { return free_bytes.load(); };
    hooks.file_size = [&] { ++measured; return FilesSize(m_path); };
    hooks.before_write = [&](const BatchInfo& info) {
        if (paused) problems.Add(strprintf("a batch of kind %d was written while paused", int(info.kind)));
    };
    LogLines lines;
    std::shared_ptr<Record> record = Start(hooks);
    // The record measures at once when its limit is set; two measurements in a row show that the first, and what it
    // decided, has ended.
    const auto measure = [&] {
        for (int i = 0; i < 2; ++i) {
            const int before = measured;
            BOOST_REQUIRE(record->setMaxSize(0));
            BOOST_REQUIRE(WaitUntil([&] { return measured > before; }));
        }
    };
    const CBlockIndex* a = Mine({}, {CTxOut(0, OpReturn("before"))});
    Catch(*record, a);
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().disk_needed_bytes >= NODE_MIN_FREE_BYTES + DISK_MARGIN_BYTES; }));
    // The heights below its first tip are still to be read (the backfill waits): BACKFILLING.
    BOOST_REQUIRE(record->getStatus().state == State::BACKFILLING);

    // Paused, and back with nothing queued and a height to read: BACKFILLING again.
    free_bytes = 3 * MIB;
    measure();
    BOOST_REQUIRE(record->getStatus().state == State::PAUSED_LOW_DISK);
    free_bytes = std::numeric_limits<uint64_t>::max();
    measure();
    BOOST_CHECK(record->getStatus().state == State::BACKFILLING);

    free_bytes = 3 * MIB;
    measure();
    BOOST_REQUIRE(record->getStatus().state == State::PAUSED_LOW_DISK);
    paused = true;
    const RecordStatus status = record->getStatus();
    BOOST_CHECK(status.disk_needed_bytes >= NODE_MIN_FREE_BYTES + DISK_MARGIN_BYTES);
    const std::vector<std::vector<int64_t>> low = Numbers(lines, LogEvent::DISK_LOW);
    BOOST_REQUIRE_EQUAL(low.size(), 2U);
    BOOST_CHECK(low[1] == std::vector<int64_t>({3, int64_t(status.disk_needed_bytes >> 20)}));
    // While paused: a block of the node, and the backfill opened with heights to read.
    m_backfill = true;
    const CBlockIndex* b = Mine({}, {CTxOut(0, OpReturn("while paused"))});
    SyncWithValidationInterfaceQueue();
    measure();
    BOOST_CHECK_EQUAL(record->getVisibility()->live_tip, a->nHeight);
    BOOST_CHECK(!record->waitForTip(0));
    RowView row;
    BOOST_CHECK(record->readRow({a->nHeight, 0}, row, nullptr) == ReadResult::FOUND);

    paused = false;
    free_bytes = std::numeric_limits<uint64_t>::max();
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->live_tip == b->nHeight; }, Ms{3 * PAUSED_CHECK_INTERVAL}));
    BOOST_CHECK(record->readRow({b->nHeight, 0}, row, nullptr) == ReadResult::FOUND);
    // The backfill reads what was left; then, paused and back with nothing to read: RUNNING.
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    free_bytes = 3 * MIB;
    measure();
    BOOST_REQUIRE(record->getStatus().state == State::PAUSED_LOW_DISK);
    free_bytes = std::numeric_limits<uint64_t>::max();
    measure();
    BOOST_CHECK(record->getStatus().state == State::RUNNING);

    // The space it needs is the node's minimum, the margin and the node's next flush of its coins cache; exactly that
    // much free is enough, one byte less is not.
    const uint64_t coins = WITH_LOCK(cs_main, return ::ChainstateActive().CoinsTip().GetCacheSize());
    const uint64_t needed = NODE_MIN_FREE_BYTES + DISK_MARGIN_BYTES + FLUSH_BYTES_PER_COIN * coins;
    free_bytes = needed;
    measure();
    BOOST_CHECK_EQUAL(record->getStatus().disk_needed_bytes, needed);
    BOOST_CHECK(record->getStatus().state == State::RUNNING);
    free_bytes = needed - 1;
    measure();
    BOOST_CHECK(record->getStatus().state == State::PAUSED_LOW_DISK);
    record->stop();
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
}

BOOST_AUTO_TEST_CASE(backfill_step_bounded)
{
    // A step of the backfill holds at most BACKFILL_STEP_BLOCKS blocks, at most BACKFILL_STEP_BYTES of rows (and one
    // block more), and at most one block whose coins it read with the block's undo data: the memory of a step. The
    // step's time is lengthened, so that these bounds and not the machine's speed end the steps.
    for (int i = 0; i < 2 * int(BACKFILL_STEP_BLOCKS); ++i) Mine();
    // Ten blocks of about 900 kB of rows each, below them.
    std::vector<CTxOut> large;
    for (int i = 0; i < 9; ++i) large.emplace_back(0, Script(MakeScript(99990, -1, i)));
    const CBlockIndex* below = Tip();
    for (int i = 0; i < 10; ++i) {
        for (CTxOut& out : large) out.scriptPubKey.back() = uint8_t(i);
        Mine({}, large);
    }
    // Three blocks whose transactions spend coins, at the top.
    for (int i = 0; i < 3; ++i) Mine({Message({OpReturn(strprintf("spends %d", i))})});
    Mutex mutex;
    std::vector<std::vector<int32_t>> steps(1); // the heights each step read
    RecordTestHooks hooks;
    hooks.backfill_step_time = Ms{60000};
    hooks.backfill_read = [&](int32_t height) { LOCK(mutex); steps.back().push_back(height); };
    hooks.before_write = [&](const BatchInfo& info) {
        LOCK(mutex);
        if (info.kind == BatchInfo::Kind::BACKFILL && !steps.back().empty()) steps.emplace_back();
    };
    m_backfill = true;
    std::shared_ptr<Record> record = Start(hooks);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    record->stop();
    LOCK(mutex);
    size_t largest = 0;
    bool large_split = false;
    for (const std::vector<int32_t>& step : steps) {
        largest = std::max(largest, step.size());
        int large_blocks = 0;
        int spending = 0;
        for (const int32_t height : step) {
            if (height > below->nHeight && height <= below->nHeight + 10) ++large_blocks;
            if (height > below->nHeight + 10) ++spending;
        }
        // 8 MiB of rows end a step after the ninth large block; one block with undo data ends it at once.
        BOOST_CHECK(large_blocks <= 9);
        if (large_blocks > 0 && large_blocks < 10) large_split = true;
        BOOST_CHECK(spending <= 1);
    }
    // The 128 small blocks fill steps of BACKFILL_STEP_BLOCKS.
    BOOST_CHECK_EQUAL(largest, BACKFILL_STEP_BLOCKS);
    BOOST_CHECK(large_split);
}

BOOST_AUTO_TEST_CASE(gap_reasons)
{
    // Every uncovered height from the floor to the tip has the reason the worker gave it: PENDING while it is to be
    // read, PRUNED when its block is gone, UNREADABLE when its block failed its checks. The state is BACKFILLING
    // exactly while a gap is PENDING, and backfill_height is the highest such height.
    HavePruned have_pruned;
    for (int i = 0; i < 3; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("gone %d", i)))});
    const int32_t last_gone = Tip()->nHeight;
    {
        LOCK(cs_main);
        ::g_chainman.m_blockman.PruneOneBlockFile(Tip()->nFile);
    }
    for (int i = 0; i < 7; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("kept %d", i)))});
    const int32_t tip = Tip()->nHeight;
    const int32_t bad = tip - 3;
    ChangeBlockByte(Tip()->GetAncestor(bad), 0, 0x7e);
    PruneMode pruned;
    // The backfill reads down to `allowed` only, at first.
    std::atomic<int32_t> allowed{tip - 4};
    Problems problems;
    Record* raw = nullptr;
    RecordTestHooks hooks;
    hooks.backfill_gate = [&](int32_t height) { return height >= allowed; };
    hooks.published = [&](const VisibilityRef& v) {
        // Each snapshot: the gaps are in height order, apart from each other or of different reasons, and inside
        // the window; the state agrees with them.
        int64_t last_hi = -2;
        GapReason last_reason = GapReason::PENDING;
        int32_t pending_top = -1;
        for (const GapRange& gap : *v->gaps) {
            if (gap.lo > gap.hi || gap.lo <= last_hi || (gap.lo == last_hi + 1 && gap.reason == last_reason) || gap.hi > v->live_tip) {
                problems.Add(strprintf("gap %d-%d is out of order", gap.lo, gap.hi));
            }
            if (v->IsVisible(gap.lo) || v->IsVisible(gap.hi)) problems.Add(strprintf("gap %d-%d is covered", gap.lo, gap.hi));
            if (gap.reason == GapReason::PENDING) pending_top = gap.hi;
            last_hi = gap.hi;
            last_reason = gap.reason;
        }
        const RecordStatus status = raw->getStatus();
        if (status.generation == v->generation) {
            if ((status.state == State::BACKFILLING) != (pending_top >= 0)) problems.Add("the state does not follow the gaps");
            if (status.backfill_height != pending_top) problems.Add("backfill_height is not the highest pending height");
        }
    };
    m_backfill = true;
    std::shared_ptr<Record> record = Make(hooks);
    raw = record.get();
    record->load();
    record->start();
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->IsVisible(tip - 4) && record->getVisibility()->gaps->size() == 2; }));
    VisibilityRef v = record->getVisibility();
    BOOST_CHECK(*v->gaps == std::vector<GapRange>({{0, tip - 5, GapReason::PENDING}, {bad, bad, GapReason::UNREADABLE}}));
    RecordStatus status = record->getStatus();
    BOOST_CHECK(status.state == State::BACKFILLING);
    BOOST_CHECK_EQUAL(status.backfill_height, tip - 5);

    allowed = 0;
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    v = record->getVisibility();
    BOOST_CHECK(*v->gaps == std::vector<GapRange>({{0, last_gone, GapReason::PRUNED}, {bad, bad, GapReason::UNREADABLE}}));
    BOOST_CHECK_EQUAL(record->getStatus().backfill_height, -1);
    record->stop();
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
}

BOOST_AUTO_TEST_CASE(gap_list_bounded)
{
    // The list of gaps stays within MAX_GAP_RANGES at every snapshot, with the most covered ranges the record keeps
    // and the most ranges of unreadable heights: 10,000 covered heights, each followed by a run of uncovered heights,
    // 8,995 of one height whose block is gone, 1,000 of three heights whose middle one is unreadable, and 5 of three
    // heights whose middle block is on disk. The record is given the blocks itself; the blocks with rows are left out
    // of its queue and become those runs. Reading a middle block that is on disk would start a covered range of its
    // own, which the full list cannot take: that run is SKIPPED, the record does not fail.
    RecordTestHooks hooks;
    hooks.queue_bound = 0;
    std::atomic<size_t> largest{0};
    std::atomic<uint64_t> snapshots{0};
    hooks.published = [&](const VisibilityRef& v) {
        size_t size = v->gaps->size();
        size_t seen = largest.load();
        while (size > seen && !largest.compare_exchange_weak(seen, size)) {}
        ++snapshots;
    };
    std::shared_ptr<Record> record = Start(hooks);
    const std::shared_ptr<const CBlock> without = LooseBlock({CTxOut(1, CScript() << OP_TRUE)});
    const std::shared_ptr<const CBlock> with = LooseBlock({CTxOut(0, OpReturn("left out"))});
    const CBlockIndex* prev = Tip();
    // A block the node has, whose entry a block index entry of the test copies (its hash and place on disk).
    const CBlockIndex* on_disk = prev->GetAncestor(10);
    const unsigned int on_disk_file = WITH_LOCK(cs_main, return on_disk->nFile);
    const unsigned int on_disk_pos = WITH_LOCK(cs_main, return on_disk->nDataPos);
    uint64_t n = 0;
    enum class Data { NONE, UNREADABLE, ON_DISK };
    const auto add = [&](bool rows, Data data) {
        const CBlockIndex* index = Fake(prev, data == Data::ON_DISK ? on_disk->GetBlockHash() : ArithToUint256(arith_uint256(++n) << 128));
        CBlockIndex* changed = const_cast<CBlockIndex*>(index);
        if (data == Data::UNREADABLE) {
            // A block the node has, at a position its file does not reach: its read fails.
            changed->nStatus = BLOCK_HAVE_DATA;
            changed->nFile = 0;
            changed->nDataPos = 0x7fffff00;
        } else if (data == Data::ON_DISK) {
            changed->nStatus = BLOCK_HAVE_DATA;
            changed->nFile = on_disk_file;
            changed->nDataPos = on_disk_pos;
        }
        record->BlockConnected(rows ? with : without, index);
        prev = index;
    };
    constexpr int SKIPPED_RUNS{5};
    for (int i = 0; i < int(MAX_COVERAGE_RANGES); ++i) {
        add(false, Data::NONE);
        if (i < int(MAX_UNREADABLE_RANGES) + SKIPPED_RUNS) {
            add(true, Data::NONE);
            add(true, i < int(MAX_UNREADABLE_RANGES) ? Data::UNREADABLE : Data::ON_DISK);
            add(true, Data::NONE);
        } else {
            add(true, Data::NONE);
        }
    }
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->live_tip == prev->nHeight; }, Ms{120000}));
    BOOST_REQUIRE_EQUAL(record->getVisibility()->coverage->size(), MAX_COVERAGE_RANGES);
    m_backfill = true;
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }, Ms{300000}));
    const VisibilityRef v = record->getVisibility();
    BOOST_CHECK_EQUAL(v->coverage->size(), MAX_COVERAGE_RANGES);
    BOOST_CHECK_EQUAL(v->gaps->size(), MAX_COVERAGE_RANGES + 2 * MAX_UNREADABLE_RANGES);
    BOOST_CHECK_EQUAL(v->GapHeights(GapReason::UNREADABLE), MAX_UNREADABLE_RANGES);
    BOOST_CHECK_EQUAL(v->GapHeights(GapReason::SKIPPED), uint64_t{3} * SKIPPED_RUNS);
    BOOST_CHECK_EQUAL(v->GapHeights(GapReason::PRUNED), MAX_COVERAGE_RANGES - SKIPPED_RUNS + MAX_UNREADABLE_RANGES);
    BOOST_CHECK(record->getStatus().reason == FailReason::NONE);
    BOOST_CHECK(largest <= MAX_GAP_RANGES);
    BOOST_CHECK(snapshots > MAX_COVERAGE_RANGES);
    record->stop();
}

BOOST_AUTO_TEST_CASE(backfill_follows_record_tip)
{
    // A height whose block changed between the backfill's read and its write is left out and read again: the node
    // went to another branch, and the blocks it connected moved the record's tip before the write. The new branch's
    // block at that height has rows and is left out of the queue, so the height stays uncovered and only the check
    // at the write can tell; once with rows in the block read, once without.
    for (const bool read_rows : {true, false}) {
        const fs::path path = GetDataDir() / strprintf("follows-%d", int(read_rows));
        const CBlockIndex* a1 = Mine();
        const CBlockIndex* a2 = Mine({}, read_rows ? std::vector<CTxOut>{CTxOut(0, OpReturn("a2"))} : std::vector<CTxOut>{});
        const CBlockIndex* a3 = Mine();
        const CBlockIndex* b2 = Process(MakeBlock(a1, {}, {CTxOut(0, OpReturn("b2"))}));
        const CBlockIndex* b3 = Process(MakeBlock(b2, {}));
        BOOST_REQUIRE(Tip() == a3);
        std::atomic<int> reads_of_a2{0};
        std::atomic<bool> b2_covered_by_backfill{false};
        RecordTestHooks hooks;
        hooks.queue_bound = 0;
        hooks.backfill_gate = [&](int32_t height) { return height >= a2->nHeight; };
        hooks.backfill_read = [&](int32_t height) {
            if (height != a2->nHeight || reads_of_a2++ > 0) return;
            // Between the read and the write, the node goes to branch b.
            Invalidate(a2);
            BlockValidationState state;
            BOOST_REQUIRE(ActivateBestChain(state, Params()));
            SyncWithValidationInterfaceQueue();
        };
        // Before the write: the wait below ends as soon as the height is visible, which can be before the worker comes to
        // after_write.
        hooks.before_write = [&](const BatchInfo& info) {
            if (info.kind == BatchInfo::Kind::BACKFILL && info.coverage.Contains(a2->nHeight)) {
                b2_covered_by_backfill = info.tip && info.tip->GetAncestor(a2->nHeight) == b2;
            }
        };
        auto record = Own(std::make_shared<Record>(path, RecordOptions(), hooks));
        record->load();
        record->start();
        BOOST_REQUIRE_MESSAGE(WaitUntil([&] { return record->getVisibility()->IsVisible(a2->nHeight); }),
                              "state " << int(record->getStatus().state) << " reason " << int(record->getStatus().reason)
                              << " reads " << reads_of_a2 << " tip " << record->getVisibility()->live_tip << " a2 " << a2->nHeight
                              << " gaps " << record->getVisibility()->gaps->size() << " node tip " << Tip()->nHeight);
        BOOST_CHECK(Tip() == b3);
        BOOST_CHECK(b2_covered_by_backfill);
        Problems problems;
        CheckHolds(*record, record->getVisibility(), b3, problems);
        for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
        const std::vector<RowView> rows = RowsAt(*record, a2->nHeight);
        BOOST_REQUIRE_EQUAL(rows.size(), 1U);
        BOOST_CHECK(rows[0].tx.txid == WITH_LOCK(m_blocks_mutex, return m_blocks.at(b2->GetBlockHash())->vtx[0]->GetHash()));
        record->stop();
        // Back to the first branch for the next round.
        Reconsider(a2);
        Invalidate(b2);
        BlockValidationState state;
        BOOST_REQUIRE(ActivateBestChain(state, Params()));
        BOOST_REQUIRE(Tip() == a3);
    }
}

BOOST_AUTO_TEST_CASE(logical_bytes_exact)
{
    // After batches of every kind (blocks the node connects, older blocks, the coins of both, a height written again,
    // heights removed for the size limit), the record's count of its bytes is the sum of its
    // block entries' counts, and each entry counts exactly the bytes of every key and value its height has.
    std::vector<const CBlockIndex*> old;
    for (int i = 0; i < 4; ++i) old.push_back(Mine({Message({OpReturn(strprintf("old %d", i)), Script(MakeScript(4500 + i, -1, i))})}));
    std::atomic<uint64_t> files{0};
    RecordTestHooks hooks;
    hooks.file_size = [&] {
        const uint64_t size = files.exchange(0);
        return size ? size : FilesSize(m_path);
    };
    m_backfill = true;
    std::shared_ptr<Record> record = Start(hooks);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    const CBlockIndex* live = Mine({Message({OpReturn("live")})}, {CTxOut(0, OpReturn("coinbase"))});
    Catch(*record);
    // The live block is replaced by another at its height.
    Invalidate(live);
    Mine({Message({OpReturn("again")})});
    Catch(*record);
    BOOST_REQUIRE(WaitUntil([&] {
        RowView row;
        return record->readRow({Tip()->nHeight, 0}, row, nullptr) == ReadResult::FOUND && row.tx.paid_by_kind != PaidByKind::PENDING;
    }));
    // The oldest heights go for the size limit.
    files = 100 * MIB + 1;
    BOOST_REQUIRE(record->setMaxSize(100 * MIB));
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->floor > old.front()->nHeight; }));
    record->stop();
    const std::pair<Stats, uint64_t> totals = StoredTotals(m_path);
    BOOST_CHECK_EQUAL(totals.first.logical_bytes, totals.second);
    uint64_t measured = 0;
    for (int32_t h = 0; h <= Tip()->nHeight; ++h) measured += BytesAt(m_path, h).total;
    BOOST_CHECK_EQUAL(measured, totals.second);
    BOOST_CHECK(totals.second > 0);
}

BOOST_AUTO_TEST_CASE(pruned_sync_coalesced)
{
    // On a node that prunes, batches with rows of older blocks are synced, at most once a second, and the write that
    // follows a second without a sync is synced, so that what the backfill wrote is durable within about a second.
    // (The test chain cannot be mined much higher: past MWEB's activation its block template needs an MWEB part.)
    for (int i = 0; i < 300; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("row %d", i)))});
    PruneMode pruned;
    Mutex mutex;
    std::vector<std::pair<Clock::time_point, BatchInfo::Kind>> synced;
    Clock::time_point last_rows;
    RecordTestHooks hooks;
    // Slow enough that the backfill takes a few seconds.
    hooks.backfill_read = [](int32_t) { std::this_thread::sleep_for(Ms{10}); };
    size_t backfill_batches = 0;
    hooks.before_write = [&](const BatchInfo& info) {
        LOCK(mutex);
        // One reading of the clock for both: a batch of older blocks that is synced itself is its own sync, and
        // with two readings it would count as written after it.
        const Clock::time_point now = Clock::now();
        if (info.sync) synced.emplace_back(now, info.kind);
        if (info.kind == BatchInfo::Kind::BACKFILL) ++backfill_batches;
        // Only rows of older blocks are owed a sync: a batch of older blocks without rows (the test chain's first
        // blocks have none) is not synced, and a wait for a sync after it could only end at the next stop.
        if (info.older_rows) last_rows = now;
    };
    m_backfill = true;
    std::shared_ptr<Record> record = Start(hooks);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    // The last rows of older blocks are synced: with their own batch, or with the write that follows within about a
    // second.
    BOOST_REQUIRE(WaitUntil([&] { LOCK(mutex); return !synced.empty() && synced.back().first >= last_rows; }));
    record->stop();
    LOCK(mutex);
    size_t backfill_synced = 0;
    for (size_t i = 0; i < synced.size(); ++i) {
        if (synced[i].second == BatchInfo::Kind::BACKFILL) ++backfill_synced;
        if (i > 0 && synced[i].second != BatchInfo::Kind::LAST && synced[i].first - synced[i - 1].first < Ms{990}) {
            BOOST_ERROR("two synced writes " << std::chrono::duration_cast<Ms>(synced[i].first - synced[i - 1].first).count() << " ms apart");
        }
    }
    // Some batches of older blocks were synced, and far fewer than were written.
    BOOST_CHECK(backfill_synced >= 1);
    BOOST_CHECK_MESSAGE(3 * synced.size() < backfill_batches, synced.size() << " synced writes, " << backfill_batches << " batches of older blocks");
}

BOOST_AUTO_TEST_CASE(cheap_members_never_wait)
{
    // While another thread holds cs_main for two seconds and the backfill waits for it, the cheap members return at
    // once: none of them waits for cs_main or for the worker.
    std::shared_ptr<Record> record = Start();
    Catch(*record);
    std::promise<void> locked;
    std::promise<void> release;
    std::thread holder([&] {
        LOCK(cs_main);
        locked.set_value();
        release.get_future().wait_for(std::chrono::seconds{2});
    });
    locked.get_future().wait();
    m_backfill = true;
    std::this_thread::sleep_for(Ms{100}); // the worker now waits for cs_main to read an older block
    const auto quick = [&](const char* name, const std::function<void()>& call) {
        const Clock::time_point begun = Clock::now();
        call();
        BOOST_CHECK_MESSAGE(Clock::now() - begun < Ms{100}, name << " waited");
    };
    quick("getStatus", [&] { record->getStatus(); });
    quick("getVisibility", [&] { record->getVisibility(); });
    quick("getRemovals", [&] { record->getRemovals(); });
    quick("setMaxSize", [&] { BOOST_CHECK(record->setMaxSize(100 * MIB)); });
    quick("setRecordEnabled", [&] { record->setRecordEnabled(true); });
    quick("requestRebuild", [&] { record->requestRebuild(); });
    quick("setRecordEnabled", [&] { record->setRecordEnabled(false); });
    release.set_value();
    holder.join();
    record->stop();
}

BOOST_AUTO_TEST_CASE(fake_matches_record)
{
    // The test double gives what the record gives when a test takes it through the same events, as the readers'
    // tests do: a backfill that meets a pruned and an unreadable range, a trim, a pause for lack of disk space with
    // a block that waits, a switch off and on, and a stop. The snapshots (coverage, gaps, floor, tip) and the fields
    // of the status that readers use agree at each step.
    HavePruned have_pruned;
    for (int i = 0; i < 3; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("gone %d", i)))});
    const int32_t last_gone = Tip()->nHeight;
    {
        LOCK(cs_main);
        ::g_chainman.m_blockman.PruneOneBlockFile(Tip()->nFile);
    }
    for (int i = 0; i < 7; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("kept %d", i)))});
    const CBlockIndex* tip = Tip();
    const int32_t bad = tip->nHeight - 3;
    ChangeBlockByte(tip->GetAncestor(bad), 0, 0x7e);
    std::atomic<uint64_t> files{0};
    std::atomic<uint64_t> free_bytes{std::numeric_limits<uint64_t>::max()};
    RecordTestHooks hooks;
    hooks.file_size = [&] {
        const uint64_t size = files.exchange(0);
        return size ? size : FilesSize(m_path);
    };
    hooks.free_space = [&] { return free_bytes.load(); };
    // The record prunes (it reads that when it is made); the node then mines on without pruning.
    auto pruned = std::make_unique<PruneMode>();
    std::shared_ptr<Record> record = Start(hooks);
    pruned.reset();
    test::FakeRecord fake;
    const auto compare = [&](const char* step) {
        const VisibilityRef r = record->getVisibility();
        const VisibilityRef f = fake.getVisibility();
        BOOST_CHECK_MESSAGE(*r->coverage == *f->coverage, step << ": coverage");
        BOOST_CHECK_MESSAGE(*r->gaps == *f->gaps, step << ": gaps");
        BOOST_CHECK_MESSAGE(r->floor == f->floor && r->live_tip == f->live_tip && r->live_tip_hash == f->live_tip_hash, step << ": floor and tip");
        const RecordStatus rs = record->getStatus();
        const RecordStatus fs = fake.getStatus();
        BOOST_CHECK_MESSAGE(rs.state == fs.state, step << ": state");
        BOOST_CHECK_MESSAGE(rs.floor == fs.floor && rs.live_tip == fs.live_tip && rs.live_tip_hash == fs.live_tip_hash, step << ": status floor and tip");
        BOOST_CHECK_MESSAGE(*rs.coverage == *fs.coverage, step << ": status coverage");
        BOOST_CHECK_MESSAGE(rs.backfill_height == fs.backfill_height, step << ": backfill_height");
        BOOST_CHECK_MESSAGE(rs.oldest_visible == fs.oldest_visible && rs.oldest_visible_time == fs.oldest_visible_time, step << ": oldest visible");
        BOOST_CHECK_MESSAGE(rs.rows == fs.rows, step << ": rows");
    };
    // The record's rows, given to the fake as they become visible.
    const auto copy_rows = [&](int32_t lo, int32_t hi) {
        for (int32_t h = lo; h <= hi; ++h) {
            fake.SetBlock(h, tip->GetAncestor(h)->GetBlockHash(), tip->GetAncestor(h)->nTime);
            for (const RowView& row : RowsAt(*record, h)) {
                std::vector<unsigned char> script;
                BOOST_REQUIRE(record->readScript(row.key, 0, row.script_size, script, nullptr) == ReadResult::FOUND);
                fake.AddView(row, script);
            }
        }
    };

    // A new record runs at the node's tip and covers nothing yet: every height is to be read.
    Catch(*record);
    fake.SetBlock(tip->nHeight, tip->GetBlockHash(), tip->nTime);
    fake.Show({}, -1, tip->nHeight);
    compare("at the tip");

    // The backfill: heights read, one unreadable, the rest gone.
    m_backfill = true;
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    copy_rows(last_gone + 1, tip->nHeight);
    fake.SetGapReason({0, last_gone}, GapReason::PRUNED);
    fake.SetGapReason({bad, bad}, GapReason::UNREADABLE);
    fake.Show({{last_gone + 1, bad - 1}, {bad + 1, tip->nHeight}});
    compare("read");

    // The fake's other reads, from the rows, blocks and transactions the test gave it, answer as the record's do.
    for (int32_t h = last_gone + 1; h <= tip->nHeight; ++h) {
        BlockView record_block;
        BlockView fake_block;
        const ReadResult found = record->readBlock(h, record_block, nullptr);
        BOOST_CHECK_MESSAGE(fake.readBlock(h, fake_block, nullptr) == found, "readBlock " << h);
        if (found != ReadResult::FOUND) continue;
        BOOST_CHECK(fake_block.hash == record_block.hash && fake_block.time == record_block.time);
        BOOST_CHECK(fake_block.nrows == record_block.nrows && fake_block.ntx == record_block.ntx);
        for (const RowView& row : RowsAt(*record, h)) {
            TxKey record_key;
            TxKey fake_key;
            BOOST_REQUIRE(record->findTransaction(row.tx.txid, record_key, nullptr) == ReadResult::FOUND);
            BOOST_REQUIRE(fake.findTransaction(row.tx.txid, fake_key, nullptr) == ReadResult::FOUND);
            BOOST_CHECK(record_key == fake_key);
            // The whole transaction given to the fake; a read with small limits is cut as the record cuts it.
            TxView whole;
            BOOST_REQUIRE(record->readTransaction(record_key, SCRIPT_HEAD_SIZE, ALL_SPENT, whole, nullptr) == ReadResult::FOUND);
            fake.AddTransaction(whole);
            TxView record_tx;
            TxView fake_tx;
            BOOST_REQUIRE(record->readTransaction(record_key, 5, 0, record_tx, nullptr) == ReadResult::FOUND);
            BOOST_REQUIRE(fake.readTransaction(fake_key, 5, 0, fake_tx, nullptr) == ReadResult::FOUND);
            BOOST_REQUIRE_EQUAL(record_tx.vout.size(), fake_tx.vout.size());
            for (size_t i = 0; i < record_tx.vout.size(); ++i) BOOST_CHECK(record_tx.vout[i].script == fake_tx.vout[i].script);
        }
        int32_t record_height = -1;
        int32_t fake_height = -1;
        const int64_t time = tip->GetAncestor(h)->GetBlockTime();
        BOOST_CHECK(record->findHeightForTime(time, record_height, nullptr) == fake.findHeightForTime(time, fake_height, nullptr));
        BOOST_CHECK_EQUAL(record_height, fake_height);
    }

    // A trim: the oldest heights go.
    files = 100 * MIB + 1;
    BOOST_REQUIRE(record->setMaxSize(100 * MIB));
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->floor > 0; }));
    const int32_t floor = record->getVisibility()->floor;
    BOOST_REQUIRE(floor > last_gone + 1 && floor < bad);
    fake.RaiseRemovals();
    fake.EraseRows({0, floor - 1});
    fake.Show({{floor, bad - 1}, {bad + 1, tip->nHeight}}, floor, tip->nHeight);
    // The rows below the floor are erased in the steps after the floor's batch.
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().rows == AllRows(*record, false).size(); }));
    compare("trimmed");

    // Paused for lack of disk space; a block of the node waits, and is written as a connected block once the space
    // is back.
    free_bytes = 3 * MIB;
    BOOST_REQUIRE(record->setMaxSize(100 * MIB));
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::PAUSED_LOW_DISK; }));
    fake.SetState(State::PAUSED_LOW_DISK);
    compare("paused");
    const CBlockIndex* waited = Mine({}, {CTxOut(0, OpReturn("waited"))});
    SyncWithValidationInterfaceQueue();
    compare("paused, a block waits");
    free_bytes = std::numeric_limits<uint64_t>::max();
    BOOST_REQUIRE(record->setMaxSize(100 * MIB));
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->live_tip == waited->nHeight; }));
    fake.SetState(State::RUNNING);
    fake.SetBlock(waited->nHeight, waited->GetBlockHash(), waited->nTime);
    for (const RowView& row : RowsAt(*record, waited->nHeight)) {
        std::vector<unsigned char> script;
        BOOST_REQUIRE(record->readScript(row.key, 0, row.script_size, script, nullptr) == ReadResult::FOUND);
        fake.AddView(row, script);
    }
    fake.Show({{floor, bad - 1}, {bad + 1, waited->nHeight}}, floor, waited->nHeight);
    compare("cleared");

    // Switched off, and on again: the files are read again, and the unreadable block is found again.
    record->setRecordEnabled(false);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::OFF; }));
    fake.SetState(State::OFF);
    compare("off");
    record->setRecordEnabled(true);
    BOOST_REQUIRE(WaitUntil([&] {
        return record->getStatus().state == State::RUNNING && record->getVisibility()->GapHeights(GapReason::UNREADABLE) == 1;
    }));
    fake.SetState(State::RUNNING);
    fake.Show({{floor, bad - 1}, {bad + 1, waited->nHeight}}, floor, waited->nHeight);
    compare("on again");

    record->stop();
    fake.SetState(State::STOPPED);
    compare("stopped");
}

BOOST_AUTO_TEST_CASE(trim_finished_after_crash)
{
    // The process ends right after the floor of a trim was written, before the heights below it were erased. The
    // next start finds their block entries below the floor and erases them first: the floor stays, and the rows the
    // record counts are the rows it shows. The tip's block was left out of the record's queue (it is larger than the
    // queue's bound), so the backfill still has a height to read and the erasing of stale rows, which would erase
    // them too, does not run. (The bound holds several of the small blocks, which the worker counts until it has
    // written them, so that none of those is left out.)
    std::atomic<uint64_t> files{0};
    std::atomic<bool> crashed{false};
    std::atomic<int32_t> floor_written{-1};
    RecordTestHooks hooks;
    hooks.queue_bound = 12000;
    hooks.file_size = [&] {
        const uint64_t size = files.exchange(0);
        return size ? size : FilesSize(m_path);
    };
    hooks.after_write = [&](const BatchInfo& info) {
        if (info.kind != BatchInfo::Kind::TRIM || !info.uncovers || crashed.exchange(true)) return;
        floor_written = info.floor;
        throw TestCrash();
    };
    std::shared_ptr<Record> record = Start(hooks);
    for (int i = 0; i < 40; ++i) {
        std::vector<CTxOut> rows;
        for (int n = 0; n < 5; ++n) rows.emplace_back(0, OpReturn(strprintf("height %d row %d", i, n)));
        Mine({}, rows);
        Catch(*record);
    }
    Mine({}, {CTxOut(0, Script(MakeScript(5000, -1, 0))), CTxOut(0, Script(MakeScript(5000, -1, 1))), CTxOut(0, Script(MakeScript(5000, -1, 2)))});
    Catch(*record);
    BOOST_REQUIRE(!record->getVisibility()->IsVisible(Tip()->nHeight));
    const uint64_t rows_before = record->getStatus().rows;
    BOOST_REQUIRE_EQUAL(rows_before, 200U);
    files = 100 * 100 * MIB;
    BOOST_REQUIRE(record->setMaxSize(100 * MIB));
    BOOST_REQUIRE(WaitUntil([&] { return crashed.load(); }));
    record->stop();
    BOOST_REQUIRE(floor_written > Tip()->nHeight - 40);
    BOOST_REQUIRE(floor_written <= Tip()->nHeight);

    record = Start();
    const int32_t stored_floor = record->getVisibility()->floor;
    BOOST_CHECK_EQUAL(stored_floor, floor_written.load());
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().rows == AllRows(*record, false).size(); }));
    BOOST_CHECK_EQUAL(record->getStatus().rows, uint64_t(Tip()->nHeight - stored_floor) * 5);
    BOOST_CHECK_EQUAL(record->getVisibility()->floor, stored_floor);
    BOOST_CHECK(record->getStatus().state == State::BACKFILLING);
    record->stop();
    const std::pair<Stats, uint64_t> totals = StoredTotals(m_path);
    BOOST_CHECK_EQUAL(totals.first.logical_bytes, totals.second);
}

BOOST_AUTO_TEST_CASE(history_crash_points)
{
    // The process ends before or after any write of the backfill (its blocks and the coins their transactions
    // spend) or of a trim (its floor, and the erasing below it). The next start finds the record consistent (every
    // covered height holds its block's rows; the totals are those of the block entries), reads on to the end, and
    // erases what a trim left below its floor: the rows it counts are then the rows it shows. It reads no height
    // again that a batch written before the end covered. The ends fall on the backfill's batches and on the trim's.
    for (int i = 0; i < 6; ++i) {
        const std::vector<CTxOut> coinbase = i % 2 ? std::vector<CTxOut>{CTxOut(0, OpReturn(strprintf("cb %d", i)))} : std::vector<CTxOut>{};
        Mine({Message({OpReturn(strprintf("old %d", i)), Script(MakeScript(4100 + i, -1, i))})}, coinbase);
    }
    // More heights than one step of the backfill reads.
    for (int i = 0; i < 70; ++i) Mine();
    const auto settled = [&](Record& record) {
        if (record.getStatus().state != State::RUNNING) return false;
        for (const RowView& row : AllRows(record, false)) {
            if (row.tx.paid_by_kind == PaidByKind::PENDING) return false;
        }
        return true;
    };
    enum class End { BEFORE, AFTER };
    int runs = 0;
    // The runs by the kind of the batch at which they ended, and whether they ended before or after it.
    std::map<std::pair<BatchInfo::Kind, End>, int> ends;
    for (int at = 1; at <= 30; ++at) {
        for (const End end : {End::BEFORE, End::AFTER}) {
            const fs::path path = GetDataDir() / strprintf("history-crash-%d-%d", at, int(end));
            std::atomic<int> batches{0};
            std::atomic<bool> ended{false};
            std::atomic<uint64_t> files{0};
            std::atomic<bool> trimmed{false};
            BatchInfo::Kind ended_at{BatchInfo::Kind::LAST};
            HeightSet written; // the coverage of the last batch written before the end (read once the worker ended)
            RecordTestHooks hooks;
            hooks.backfill_gate = [](int32_t) { return true; };
            hooks.file_size = [&] {
                const uint64_t size = files.exchange(0);
                return size ? size : FilesSize(path);
            };
            hooks.before_write = [&](const BatchInfo& info) {
                if (ended || info.kind == BatchInfo::Kind::LAST) return;
                if (++batches == at && end == End::BEFORE) {
                    ended_at = info.kind;
                    ended = true;
                    throw TestCrash();
                }
            };
            hooks.after_write = [&](const BatchInfo& info) {
                if (ended || info.kind == BatchInfo::Kind::LAST) return;
                written = info.coverage;
                if (info.kind == BatchInfo::Kind::TRIM_DONE) trimmed = true;
                if (batches == at && end == End::AFTER) {
                    ended_at = info.kind;
                    ended = true;
                    throw TestCrash();
                }
            };
            auto record = Own(std::make_shared<Record>(path, RecordOptions(), hooks));
            record->load();
            record->start();
            WaitUntil([&] { return ended || settled(*record); });
            if (!ended) {
                // The backfill is done: a trim, to its end.
                files = 100 * MIB + 1;
                BOOST_REQUIRE(record->setMaxSize(100 * MIB));
                WaitUntil([&] { return ended || trimmed; });
            }
            record->stop();
            if (!ended) continue; // fewer writes than `at`
            ++runs;
            ++ends[{ended_at, end}];
            RecordTestHooks reading;
            reading.backfill_gate = [](int32_t) { return true; };
            LogLines lines;
            auto again = Own(std::make_shared<Record>(path, RecordOptions(), reading));
            again->load();
            again->start();
            BOOST_CHECK_MESSAGE(WaitUntil([&] { return settled(*again); }), "write " << at << ": the next start did not read on");
            BOOST_CHECK_MESSAGE(WaitUntil([&] { return again->getStatus().rows == AllRows(*again, false).size(); }),
                                "write " << at << ": rows below the floor were left");
            for (const std::vector<int64_t>& line : Numbers(lines, LogEvent::OLDER_BLOCK)) {
                BOOST_CHECK_MESSAGE(!written.Contains(int32_t(line.at(0))), "write " << at << ": height " << line.at(0) << " was read again");
            }
            Problems problems;
            CheckHolds(*again, again->getVisibility(), Tip(), problems);
            again->stop();
            for (const std::string& problem : problems.List()) BOOST_ERROR(strprintf("write %d, %s: %s", at, end == End::BEFORE ? "before" : "after", problem));
            const std::pair<Stats, uint64_t> totals = StoredTotals(path);
            BOOST_CHECK_EQUAL(totals.first.logical_bytes, totals.second);
        }
    }
    BOOST_CHECK(runs >= 20);
    for (const BatchInfo::Kind kind : {BatchInfo::Kind::BACKFILL, BatchInfo::Kind::PENDING, BatchInfo::Kind::TRIM, BatchInfo::Kind::TRIM_DONE}) {
        for (const End end : {End::BEFORE, End::AFTER}) {
            BOOST_CHECK_MESSAGE(ends[std::make_pair(kind, end)] > 0, "no run ended " << (end == End::BEFORE ? "before" : "after") << " a batch of kind " << int(kind));
        }
    }
}

BOOST_AUTO_TEST_CASE(stale_rows_erased)
{
    // Rows the record holds at heights it does not cover are erased once every height has been read: here the rows
    // of two blocks above the record's tip, after the chain became shorter on another branch while the record was not
    // running. No snapshot shows them, so erasing them does not raise the removal counter.
    m_backfill = true;
    LogLines lines;
    std::shared_ptr<Record> record = Start();
    const CBlockIndex* fork = Tip();
    std::vector<const CBlockIndex*> a;
    for (int i = 0; i < 4; ++i) a.push_back(Mine({}, {CTxOut(0, OpReturn(strprintf("a%d", i)))}));
    Catch(*record);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    record->stop();
    Invalidate(a[0]);
    BOOST_REQUIRE(Tip() == fork);
    for (int i = 0; i < 2; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("b%d", i)))});
    BOOST_REQUIRE(BytesAt(m_path, a[3]->nHeight).total > 0);
    record = Start();
    const uint64_t removals = record->getRemovals();
    BOOST_REQUIRE(WaitUntil([&] { return !Numbers(lines, LogEvent::STALE_ERASED).empty(); }));
    BOOST_CHECK(Numbers(lines, LogEvent::STALE_ERASED).back() == std::vector<int64_t>({2}));
    // The line comes before the batch that erases the last of them.
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().rows == 2; }));
    BOOST_CHECK_EQUAL(record->getRemovals(), removals);
    const RecordStatus status = record->getStatus();
    BOOST_CHECK(status.state == State::RUNNING);
    BOOST_CHECK_EQUAL(status.blocks, 2U);
    BOOST_CHECK_EQUAL(status.rows, 2U);
    Problems problems;
    CheckHolds(*record, record->getVisibility(), Tip(), problems);
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
    record->stop();
    BOOST_CHECK_EQUAL(BytesAt(m_path, a[2]->nHeight).total, 0U);
    BOOST_CHECK_EQUAL(BytesAt(m_path, a[3]->nHeight).total, 0U);
    const std::pair<Stats, uint64_t> totals = StoredTotals(m_path);
    BOOST_CHECK_EQUAL(totals.first.logical_bytes, totals.second);
    BOOST_CHECK_EQUAL(totals.first.blocks, 2U);
}

BOOST_AUTO_TEST_CASE(stale_rows_spare_covered_heights)
{
    // The rows that are erased as stale are those of heights the record does not cover, and no others. A height that
    // the record covers above its tip is seen by no reader, but its rows are not stale: after a start at which the
    // node is behind the record's tip on the same branch, the stored coverage still names the height, and a later
    // start on the longer chain shows it again without reading its block. Here the record holds, above the node's
    // tip, b's row at a height it covers and c's row at a height it does not cover: c's row goes, b's row stays.
    LogLines lines;
    std::shared_ptr<Record> record = Start();
    const CBlockIndex* a = Mine({}, {CTxOut(0, OpReturn("a"))});
    const CBlockIndex* b = Mine({}, {CTxOut(0, OpReturn("b"))});
    const CBlockIndex* c = Mine({}, {CTxOut(0, OpReturn("c"))});
    Catch(*record);
    record->stop();
    // While no record runs, the node replaces c by two other blocks. The next record cuts its coverage at b. It reads
    // no older block (the fixture holds that back), so c's row stays where it is, at a height that is no longer
    // covered, and nothing is erased yet: the height is still to be read.
    Invalidate(c);
    Mine();
    const CBlockIndex* longer = Mine();
    record = Start();
    BOOST_REQUIRE(*record->getVisibility()->coverage == std::vector<HeightRange>({{a->nHeight, b->nHeight}}));
    record->stop();
    BOOST_REQUIRE(BytesAt(m_path, c->nHeight).total > 0);
    // The node goes back to a: the record's tip is now ahead of the node's on the same branch, so the record goes on
    // covering b's height. This record reads the older blocks and then looks for stale rows.
    Invalidate(b);
    BOOST_REQUIRE(Tip() == a);
    m_backfill = true;
    record = Start();
    const VisibilityRef behind = record->getVisibility();
    BOOST_REQUIRE(!behind->coverage->empty());
    BOOST_CHECK_EQUAL(behind->coverage->back().hi, b->nHeight);
    BOOST_CHECK(!behind->IsVisible(b->nHeight));
    BOOST_REQUIRE(WaitUntil([&] { return !Numbers(lines, LogEvent::STALE_ERASED).empty(); }));
    BOOST_CHECK(Numbers(lines, LogEvent::STALE_ERASED).back() == std::vector<int64_t>({1}));
    // The line comes before the batch that erases the rows; a stop lets the worker end the step it is in.
    record->stop();
    BOOST_CHECK(BytesAt(m_path, b->nHeight).total > 0);
    BOOST_CHECK_EQUAL(BytesAt(m_path, c->nHeight).total, 0U);
    // The node connects b again while no record runs. The next record finds its tip on the active chain and shows
    // b's height at once, without reading b: the row must be there.
    Reconsider(b);
    BOOST_REQUIRE(Tip() == longer);
    record = Start();
    BOOST_CHECK(record->getVisibility()->IsVisible(b->nHeight));
    BOOST_CHECK_EQUAL(RowsAt(*record, b->nHeight).size(), 1U);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    Problems problems;
    CheckHolds(*record, record->getVisibility(), Tip(), problems);
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
    record->stop();
}

BOOST_AUTO_TEST_CASE(unreadable_list_full)
{
    // The record keeps at most MAX_UNREADABLE_RANGES ranges of unreadable heights. With that many kept, a block
    // found unreadable that would start another range is not kept: its run is SKIPPED until the next start, and the
    // record writes on.
    // The heights below `bad` still hold their blocks' rows from a run before, uncovered (as after a start that cut
    // the coverage): the run skipped is not erased as stale, and the next start tries it again.
    for (int i = 0; i < 7; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("row %d", i)))});
    const CBlockIndex* tip = Tip();
    m_backfill = true;
    std::shared_ptr<Record> record = Start();
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    record->stop();
    m_backfill = false;
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        StoredCoverage stored;
        BOOST_REQUIRE(db.Read(uint8_t{prefix::COVERAGE}, stored));
        stored.ranges.clear();
        for (int32_t i = 0; i < int32_t(MAX_UNREADABLE_RANGES); ++i) stored.unreadable.push_back({10000 + 3 * i, 10000 + 3 * i});
        BOOST_REQUIRE(db.Write(uint8_t{prefix::COVERAGE}, stored));
    }
    const int32_t bad = tip->nHeight - 3;
    BOOST_REQUIRE(BytesAt(m_path, bad - 1).total > 0);
    ChangeBlockByte(tip->GetAncestor(bad), 0, 0x7e);
    LogLines lines;
    m_backfill = true;
    // The erasing of stale rows runs in the first round of the worker that finds nothing left to read: rounds after
    // RUNNING show that it ran.
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    record = Start(hooks);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    Rounds(*hooks.hold);
    BOOST_CHECK(*record->getVisibility()->gaps == std::vector<GapRange>({{0, bad, GapReason::SKIPPED}}));
    const std::vector<std::vector<int64_t>> full = Numbers(lines, LogEvent::UNREADABLE_FULL);
    BOOST_REQUIRE_EQUAL(full.size(), 1U);
    BOOST_CHECK(full[0] == std::vector<int64_t>({int64_t(MAX_UNREADABLE_RANGES), bad + 1}));
    BOOST_CHECK(record->getStatus().reason == FailReason::NONE);
    record->stop();
    BOOST_CHECK(BytesAt(m_path, bad - 1).total > 0);
    CDBWrapper db(m_path, 1 << 20, false, false, true);
    StoredCoverage stored;
    BOOST_REQUIRE(db.Read(uint8_t{prefix::COVERAGE}, stored));
    BOOST_CHECK_EQUAL(stored.unreadable.size(), MAX_UNREADABLE_RANGES);
    BOOST_CHECK(stored.unreadable.front() == HeightRange({10000, 10000}));
}

BOOST_AUTO_TEST_CASE(readers_complete_during_trim)
{
    // A reader that reads the visible record in a loop while a trim erases many slices completes every operation it
    // began after the trim's floor was published: the batch of the floor raises the removal counter, the slices that
    // erase the heights below it do not. Each operation reads twice with one snapshot, and the worker writes one
    // slice between the two reads (it waits for the reader before each slice). Reads of rows by the worker are
    // slowed while it erases, so that a slice of BACKFILL_STEP_TIME holds a few heights.
    constexpr int HEIGHTS{600};
    std::atomic<uint64_t> files{0};
    std::atomic<bool> floor_published{false}, erase_done{false}, reader_mid{false};
    std::atomic<int> slices{0}, ops_after{0}, failed_after{0};
    Problems problems;
    RecordTestHooks hooks;
    hooks.file_size = [&] {
        const uint64_t size = files.exchange(0);
        return size ? size : FilesSize(m_path);
    };
    hooks.on_read = [&](uint8_t prefix_byte, bool worker) {
        if (worker && prefix_byte == prefix::ROW && floor_published && !erase_done) std::this_thread::sleep_for(Ms{1});
    };
    hooks.before_write = [&](const BatchInfo& info) {
        if (info.kind != BatchInfo::Kind::TRIM || info.uncovers) return;
        if (!WaitUntil([&] { return reader_mid.load(); })) problems.Add("the reader did not come");
    };
    hooks.after_write = [&](const BatchInfo& info) {
        if (info.kind != BatchInfo::Kind::TRIM) return;
        if (info.uncovers) {
            floor_published = true;
        } else {
            ++slices;
        }
    };
    hooks.compacting = [&](const std::vector<unsigned char>&, const std::vector<unsigned char>&, uint64_t) { erase_done = true; };
    std::shared_ptr<Record> record = Make(hooks);
    record->load();
    record->start();
    const CBlockIndex* prev = Tip();
    for (int i = 0; i < HEIGHTS; ++i) {
        const CBlockIndex* index = Fake(prev, ArithToUint256(arith_uint256(i + 1) << 128));
        record->BlockConnected(RowsBlock(uint32_t(i + 1), 10, 200), index);
        prev = index;
    }
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->live_tip == prev->nHeight; }, Ms{120000}));
    std::thread reader([&] {
        while (!erase_done) {
            const bool after = floor_published;
            const VisibilityRef v = record->getVisibility();
            RowRequest request;
            request.from = ROW_KEY_AFTER_ALL;
            request.older = true;
            request.max_rows = 50;
            request.visibility = v;
            const RowBatch first = record->readRows(request);
            const int seen = slices;
            reader_mid = true;
            WaitUntil([&] { return slices > seen || erase_done; });
            reader_mid = false;
            request.from = first.next;
            const RowBatch second = record->readRows(request);
            const bool complete = !first.failed && !second.failed && !first.rows.empty() && !second.rows.empty() &&
                                  record->getRemovals() == v->removals;
            if (after) {
                ++ops_after;
                if (!complete) ++failed_after;
            }
        }
    });
    // About two thirds of the heights go: the files are taken to be 2.7 times the limit once.
    files = 270 * MIB;
    BOOST_REQUIRE(record->setMaxSize(100 * MIB));
    const bool done = WaitUntil([&] { return erase_done.load(); }, Ms{120000});
    erase_done = true;
    reader.join();
    BOOST_REQUIRE(done);
    BOOST_CHECK(slices >= 20);
    BOOST_CHECK(ops_after >= 20);
    BOOST_CHECK_EQUAL(failed_after.load(), 0);
    BOOST_CHECK(record->getVisibility()->floor > prev->nHeight - HEIGHTS / 2);
    record->stop();
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
}

BOOST_AUTO_TEST_CASE(state_lines_outside_mutex)
{
    // The record writes the line of each state change to the debug log after it has let go of its mutex: a cheap
    // member called while the line is written does not wait. After a failure the status gives the reason while the
    // state is FAILED, and NONE once the record has stopped.
    std::weak_ptr<Record> weak;
    std::atomic<int> lines{0}, waited{0};
    const auto finished = std::make_shared<std::atomic<int>>(0);
    struct Callback {
        std::list<std::function<void(const std::string&)>>::iterator it;
        ~Callback() { LogInstance().DeleteCallback(it); }
    } callback{LogInstance().PushBackCallback([&](const std::string& line) {
        if (line.find(std::string(LOG_PREFIX) + " state ") == std::string::npos) return;
        const std::shared_ptr<Record> record = weak.lock();
        if (!record) return;
        ++lines;
        // Another thread asks for the status while the line is written; it holds the record, so it may end later.
        auto done = std::make_shared<std::atomic<bool>>(false);
        std::thread([record, done, finished] {
            record->getStatus();
            *done = true;
            ++*finished;
        }).detach();
        if (!WaitUntil([&] { return done->load(); }, Ms{2000})) ++waited;
    })};
    std::atomic<bool> fail_next{false};
    RecordTestHooks hooks;
    hooks.before_write = [&](const BatchInfo&) {
        if (fail_next.exchange(false)) throw dbwrapper_error("a write that fails");
    };
    std::shared_ptr<Record> record = Make(hooks);
    weak = record;
    record->load();
    record->start();
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::BACKFILLING; }));
    record->setRecordEnabled(false);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::OFF; }));
    record->setRecordEnabled(true);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::BACKFILLING; }));
    fail_next = true;
    Mine({}, {CTxOut(0, OpReturn("a block whose write fails"))});
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
    BOOST_CHECK(record->getStatus().reason == FailReason::WRITE_FAILED);
    record->stop();
    BOOST_CHECK(record->getStatus().state == State::STOPPED);
    BOOST_CHECK(record->getStatus().reason == FailReason::NONE);
    // OPENING, BACKFILLING, OFF, OPENING, BACKFILLING, FAILED, STOPPED.
    BOOST_CHECK(lines >= 7);
    BOOST_CHECK_EQUAL(waited.load(), 0);
    BOOST_CHECK(WaitUntil([&] { return *finished == lines; }));
}

BOOST_AUTO_TEST_CASE(gap_reason_change_notified)
{
    // The last step of a backfill may only give heights their reason: no row is added or removed, the gaps go from
    // PENDING to PRUNED, and listeners hear of it with STATUS alone. The snapshot of the notification shows the new
    // reason. The blocks below the record's tip are gone; the blocks after it are covered as they come.
    HavePruned have_pruned;
    std::vector<const CBlockIndex*> gone;
    for (int i = 0; i < 3; ++i) gone.push_back(Mine({}, {CTxOut(0, OpReturn(strprintf("gone %d", i)))}));
    {
        LOCK(cs_main);
        ::g_chainman.m_blockman.PruneOneBlockFile(gone.back()->nFile);
    }
    const CBlockIndex* last_gone = gone.back();
    std::shared_ptr<Record> record = Start();
    Changes changes(*record);
    for (int i = 0; i < 2; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("kept %d", i)))});
    Catch(*record);
    // Every change so far was heard.
    BOOST_REQUIRE(WaitUntil([&] {
        const std::vector<RecordChange> list = changes.List();
        return !list.empty() && list.back().generation == record->getVisibility()->generation;
    }));
    BOOST_CHECK_EQUAL(record->getVisibility()->GapHeights(GapReason::PENDING), uint64_t(last_gone->nHeight) + 1);
    const size_t heard = changes.List().size();
    m_backfill = true;
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->GapHeights(GapReason::PRUNED) == uint64_t(last_gone->nHeight) + 1; }));
    const uint64_t generation = record->getVisibility()->generation;
    BOOST_CHECK(*record->getVisibility()->gaps == std::vector<GapRange>({{0, last_gone->nHeight, GapReason::PRUNED}}));
    BOOST_REQUIRE(WaitUntil([&] {
        const std::vector<RecordChange> list = changes.List();
        return list.size() > heard && list.back().generation >= generation;
    }));
    const std::vector<RecordChange> list = changes.List();
    for (size_t i = heard; i < list.size(); ++i) BOOST_CHECK_EQUAL(int(list[i].kinds), int(RecordChange::STATUS));
    BOOST_CHECK(record->getStatus().state == State::RUNNING);
    record->stop();
}

BOOST_AUTO_TEST_CASE(gaps_with_scattered_pruning)
{
    // Near the prune boundary the node's block files are not in height order, so the heights whose blocks are gone
    // need not be contiguous: here one run of 2,400 uncovered heights in which blocks on disk, gone and unreadable
    // alternate. At every snapshot no height in a gap with the reason PRUNED lies below one with the reason PENDING
    // in the same run of uncovered heights, at most one run has both, and the list of gaps holds at most one gap per
    // run, two more per gap of unreadable heights and one (MAX_GAP_RANGES). At the end every height whose block is
    // gone is PRUNED and every unreadable one UNREADABLE; each block on disk was read.
    Problems problems;
    std::atomic<uint64_t> snapshots{0};
    RecordTestHooks hooks;
    hooks.queue_bound = 0;
    hooks.published = [&](const VisibilityRef& v) {
        ++snapshots;
        const std::vector<HeightRange>& coverage = *v->coverage;
        size_t unreadable = 0, mixed = 0;
        // The gaps of one run, lowest first: the run is told by the number of covered ranges below it.
        std::map<size_t, std::vector<GapReason>> runs;
        for (const GapRange& gap : *v->gaps) {
            if (gap.reason == GapReason::UNREADABLE) ++unreadable;
            const size_t run = std::lower_bound(coverage.begin(), coverage.end(), gap.lo,
                                                [](const HeightRange& range, int32_t h) { return range.hi < h; }) - coverage.begin();
            runs[run].push_back(gap.reason);
        }
        for (const auto& run : runs) {
            bool classified_below = false, pending = false, classified = false;
            for (const GapReason reason : run.second) {
                if (reason == GapReason::PENDING) {
                    pending = true;
                    if (classified_below) problems.Add("a PRUNED or SKIPPED height below a PENDING one in a run");
                } else if (reason == GapReason::PRUNED || reason == GapReason::SKIPPED) {
                    classified = true;
                    if (!pending) classified_below = true;
                }
            }
            if (pending && classified) ++mixed;
        }
        if (mixed > 1) problems.Add("more than one run with heights read and heights to read");
        if (v->gaps->size() > coverage.size() + 1 + 2 * unreadable + 1) {
            problems.Add(strprintf("%u gaps with %u covered ranges and %u unreadable gaps", v->gaps->size(), coverage.size(), unreadable));
        }
    };
    std::shared_ptr<Record> record = Start(hooks);
    const std::shared_ptr<const CBlock> with = LooseBlock({CTxOut(0, OpReturn("left out"))});
    const std::shared_ptr<const CBlock> without = LooseBlock({CTxOut(1, CScript() << OP_TRUE)});
    const CBlockIndex* prev = Tip();
    // A block the node has, whose entry the test's block index entries copy (its hash and place on disk).
    const CBlockIndex* on_disk = prev->GetAncestor(10);
    const unsigned int on_disk_file = WITH_LOCK(cs_main, return on_disk->nFile);
    const unsigned int on_disk_pos = WITH_LOCK(cs_main, return on_disk->nDataPos);
    // D: on disk, N: gone, U: unreadable.
    const std::string pattern{"DNDNNDUNDDNN"};
    uint64_t n = 0, gone = 0, bad = 0;
    for (int i = 0; i < 2400; ++i) {
        const char data = pattern[i % pattern.size()];
        const CBlockIndex* index = Fake(prev, data == 'D' ? on_disk->GetBlockHash() : ArithToUint256(arith_uint256(++n) << 128));
        CBlockIndex* changed = const_cast<CBlockIndex*>(index);
        if (data == 'U') {
            // A block the node has, at a position its file does not reach: its read fails.
            changed->nStatus = BLOCK_HAVE_DATA;
            changed->nFile = 0;
            changed->nDataPos = 0x7fffff00;
            ++bad;
        } else if (data == 'D') {
            changed->nStatus = BLOCK_HAVE_DATA;
            changed->nFile = on_disk_file;
            changed->nDataPos = on_disk_pos;
        } else {
            ++gone;
        }
        // With rows, so that the full queue leaves it out and its height stays uncovered.
        record->BlockConnected(with, index);
        prev = index;
    }
    // A covered tip above the run.
    const CBlockIndex* top = Fake(prev, ArithToUint256(arith_uint256(++n) << 128));
    record->BlockConnected(without, top);
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->live_tip == top->nHeight; }, Ms{120000}));
    m_backfill = true;
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }, Ms{300000}));
    const VisibilityRef v = record->getVisibility();
    BOOST_CHECK_EQUAL(v->GapHeights(GapReason::PRUNED), gone);
    BOOST_CHECK_EQUAL(v->GapHeights(GapReason::UNREADABLE), bad);
    BOOST_CHECK_EQUAL(v->GapHeights(GapReason::PENDING) + v->GapHeights(GapReason::SKIPPED), 0U);
    BOOST_CHECK(record->getStatus().reason == FailReason::NONE);
    BOOST_CHECK(snapshots > 100);
    record->stop();
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
}

BOOST_AUTO_TEST_CASE(connect_below_floor_writes_nothing)
{
    // A block that connects below the floor (here the node goes back below it and forward again; a reindex does the
    // same) writes nothing: its height was removed for the size limit and stays so, so that no row lies below the
    // floor that a trim could not remove and the count of the record's bytes holds visible heights only.
    std::atomic<uint64_t> files{0};
    RecordTestHooks hooks;
    hooks.file_size = [&] {
        const uint64_t size = files.exchange(0);
        return size ? size : FilesSize(m_path);
    };
    std::shared_ptr<Record> record = Start(hooks);
    std::vector<const CBlockIndex*> mined;
    for (int i = 0; i < 20; ++i) mined.push_back(Mine({}, {CTxOut(0, OpReturn(strprintf("height %d", i)))}));
    Catch(*record);
    files = 100 * 100 * MIB;
    BOOST_REQUIRE(record->setMaxSize(100 * MIB));
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->floor > mined.front()->nHeight + 5; }));
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().rows == AllRows(*record, false).size(); }));
    BOOST_REQUIRE(record->setMaxSize(0));
    const int32_t floor = record->getVisibility()->floor;
    const CBlockIndex* below = mined.back()->GetAncestor(floor - 3);
    BOOST_REQUIRE(below);
    // Back to below the floor, and forward again on the same blocks.
    Invalidate(below);
    Catch(*record);
    Reconsider(below);
    Catch(*record);
    BOOST_CHECK_EQUAL(record->getVisibility()->floor, floor);
    for (int32_t h = floor - 3; h < floor; ++h) BOOST_CHECK(!record->getVisibility()->IsVisible(h));
    BOOST_CHECK_EQUAL(record->getStatus().rows, AllRows(*record, false).size());
    record->stop();
    for (int32_t h = mined.front()->nHeight; h < floor; ++h) BOOST_CHECK_MESSAGE(BytesAt(m_path, h).total == 0, "height " << h);
    const std::pair<Stats, uint64_t> totals = StoredTotals(m_path);
    BOOST_CHECK_EQUAL(totals.first.logical_bytes, totals.second);
}

BOOST_AUTO_TEST_CASE(txid_kept_when_block_returns)
{
    // A block whose rows the record still holds, uncovered (a start cut the coverage), comes back to the chain after
    // its transaction was written one block higher on the other branch and that branch left again. The height is
    // covered as it is, and the transaction's location, which the other branch's erasing took away, is written
    // again: findTransaction finds what the snapshot shows.
    std::atomic<int32_t> lowest{std::numeric_limits<int32_t>::max()};
    RecordTestHooks hooks;
    hooks.backfill_gate = [&](int32_t height) { return height >= lowest.load(); };
    std::shared_ptr<Record> record = Start(hooks);
    const CBlockIndex* fork = Tip();
    const CMutableTransaction t = Message({OpReturn("moves")});
    const CBlockIndex* a1 = Mine({t});
    Catch(*record, a1);
    TxKey key;
    BOOST_REQUIRE(record->findTransaction(t.GetHash(), key, nullptr) == ReadResult::FOUND);
    BOOST_REQUIRE_EQUAL(key.height, a1->nHeight);
    record->stop();
    // While the record does not run, the node leaves a1 for a branch whose second block holds the transaction.
    Invalidate(a1);
    const CBlockIndex* b1 = Process(MakeBlock(fork, {}));
    const CBlockIndex* b2 = Process(MakeBlock(b1, {t}));
    BOOST_REQUIRE(Tip() == b2);
    // The next start cuts the coverage at the fork; the backfill reads b2 only, for now.
    lowest = b2->nHeight;
    record = Start(hooks);
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->IsVisible(b2->nHeight); }));
    BOOST_REQUIRE(record->findTransaction(t.GetHash(), key, nullptr) == ReadResult::FOUND);
    BOOST_CHECK_EQUAL(key.height, b2->nHeight);
    BOOST_REQUIRE(!record->getVisibility()->IsVisible(a1->nHeight));
    // The node goes back to a1 before the backfill reads b1's height.
    Invalidate(b1);
    {
        LOCK(cs_main);
        ResetBlockFailureFlags(const_cast<CBlockIndex*>(a1));
    }
    BlockValidationState state;
    BOOST_REQUIRE(ActivateBestChain(state, Params()));
    SyncWithValidationInterfaceQueue();
    BOOST_REQUIRE(Tip() == a1);
    Catch(*record, a1);
    BOOST_CHECK(record->getVisibility()->IsVisible(a1->nHeight));
    BOOST_CHECK_EQUAL(RowsAt(*record, a1->nHeight).size(), 1U);
    const ReadResult found = record->findTransaction(t.GetHash(), key, nullptr);
    BOOST_CHECK_MESSAGE(found == ReadResult::FOUND, "findTransaction of the visible transaction gave " << int(found));
    if (found == ReadResult::FOUND) BOOST_CHECK_EQUAL(key.height, a1->nHeight);
    record->stop();
}

BOOST_AUTO_TEST_CASE(unchanged_heights_not_written_again)
{
    // A height that already holds the rows of the block that is connected there (a reindex connects every block
    // again) or that the backfill reads there (a start that cut the coverage) is covered again without writing them
    // again: the batches stay small, and the record's count of its bytes and its rows do not change.
    std::vector<const CBlockIndex*> mined;
    std::shared_ptr<Record> record = Start();
    for (int i = 0; i < 6; ++i) mined.push_back(Mine({}, {CTxOut(0, Script(MakeScript(4000, -1, uint32_t(i))))}));
    Catch(*record);
    const uint64_t rows = record->getStatus().rows;
    BOOST_REQUIRE_EQUAL(rows, 6U);
    record->stop();
    const uint64_t logical_before = StoredTotals(m_path).first.logical_bytes;
    const auto forget_tip = [&] {
        // The stored tip is a block the node does not know, as after the node's block index was built again: the
        // next start covers nothing, and the rows stay stored.
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        CBlockLocator locator;
        locator.vHave.push_back(uint256S("0123"));
        BOOST_REQUIRE(db.Write(uint8_t{prefix::TIP}, locator));
    };
    Mutex mutex;
    size_t largest = 0;
    uint64_t logical = 0;
    RecordTestHooks hooks;
    hooks.before_write = [&](const BatchInfo& info) {
        LOCK(mutex);
        if (info.kind == BatchInfo::Kind::ITEMS || info.kind == BatchInfo::Kind::BACKFILL) largest = std::max(largest, info.bytes);
        logical = info.logical_bytes;
    };
    const auto check = [&](const char* how) {
        BOOST_CHECK_MESSAGE(WaitUntil([&] { return AllRows(*record, false).size() == rows; }), how << ": rows visible again");
        BOOST_CHECK_EQUAL(record->getStatus().rows, rows);
        LOCK(mutex);
        BOOST_CHECK_MESSAGE(largest < 2000, how << ": a batch of " << largest << " bytes");
        largest = 0;
    };

    // The node connects the blocks again, as a reindex does.
    forget_tip();
    record = Start(hooks);
    BOOST_REQUIRE(record->getVisibility()->coverage->empty());
    for (const CBlockIndex* index : mined) {
        record->BlockConnected(WITH_LOCK(m_blocks_mutex, return m_blocks.at(index->GetBlockHash())), index);
    }
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->live_tip == mined.back()->nHeight; }));
    check("connected again");
    BOOST_CHECK_EQUAL(WITH_LOCK(mutex, return logical), logical_before);
    record->stop();

    // The backfill reads them again.
    forget_tip();
    m_backfill = true;
    record = Start(hooks);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    check("read again");
    BOOST_CHECK_EQUAL(WITH_LOCK(mutex, return logical), logical_before);
    record->stop();
}

BOOST_AUTO_TEST_CASE(trim_not_repeated_after_restart)
{
    // A trim has written its floor and erased the heights below it; the program ends while its compaction has done
    // one piece (stopped, or crashed), so the files still hold the erased rows. The next start, with the same limit
    // and nothing new, finishes the compaction before it measures for another trim: no second trim, the floor and
    // the rows stay.
    for (int i = 0; i < 250; ++i) {
        std::vector<CTxOut> rows;
        for (int n = 0; n < 5; ++n) rows.emplace_back(0, Script(MakeScript(900, -1, uint32_t(i * 8 + n))));
        Mine({}, rows);
    }
    const uint64_t cap = 100 * MIB;
    for (const bool crash : {false, true}) {
        const fs::path path = GetDataDir() / strprintf("trim-restart-%d", int(crash));
        std::atomic<double> scale{1.0};
        std::atomic<bool> hold{true}, reached{false};
        RecordTestHooks hooks;
        hooks.backfill_gate = [](int32_t) { return true; };
        hooks.file_size = [&] { return uint64_t(double(FilesSize(path)) * scale); };
        hooks.compacting = [&](const std::vector<unsigned char>&, const std::vector<unsigned char>&, uint64_t) {
            if (reached.exchange(true)) return;
            if (crash) throw TestCrash();
            WaitUntil([&] { return !hold.load(); }, Ms{60000});
        };
        auto record = Own(std::make_shared<Record>(path, RecordOptions(), hooks));
        record->load();
        record->start();
        BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }, Ms{120000}));
        // The files are taken to be 10 % over the limit.
        scale = 1.1 * double(cap) / double(FilesSize(path));
        BOOST_REQUIRE(record->setMaxSize(cap));
        BOOST_REQUIRE(WaitUntil([&] { return reached.load(); }, Ms{120000}));
        const int32_t floor = record->getVisibility()->floor;
        BOOST_REQUIRE(floor > 0);
        const uint64_t rows = record->getStatus().rows;
        std::thread stopper([&] { record->stop(); });
        hold = false;
        stopper.join();

        std::atomic<int> floors{0}, done{0};
        RecordTestHooks next;
        next.backfill_gate = [](int32_t) { return true; };
        next.file_size = [&] { return uint64_t(double(FilesSize(path)) * scale); };
        next.before_write = [&](const BatchInfo& info) {
            if (info.kind == BatchInfo::Kind::TRIM && info.uncovers) ++floors;
            if (info.kind == BatchInfo::Kind::TRIM_DONE) ++done;
        };
        Options options = RecordOptions();
        options.max_size_bytes = cap;
        auto again = Own(std::make_shared<Record>(path, options, next));
        again->load();
        again->start();
        // The mark of the owed clean-up goes once the compaction has ended; the files are then measured, within the
        // limit.
        BOOST_REQUIRE_MESSAGE(WaitUntil([&] { return done > 0 && again->getStatus().size_bytes <= cap; }), "crash " << crash);
        BOOST_CHECK_MESSAGE(floors == 0, "crash " << crash << ": a second trim");
        BOOST_CHECK_EQUAL(again->getVisibility()->floor, floor);
        BOOST_CHECK_EQUAL(again->getStatus().rows, rows);
        again->stop();
    }
}

BOOST_AUTO_TEST_CASE(disk_low_at_start)
{
    // The disk is measured before the run's first write: a record whose disk is low from the start writes nothing,
    // not even its first batch, and waits PAUSED_LOW_DISK. Once the space is back it writes.
    std::atomic<uint64_t> free_bytes{3 * MIB};
    std::atomic<int> batches{0};
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    hooks.free_space = [&] { return free_bytes.load(); };
    hooks.before_write = [&](const BatchInfo&) { ++batches; };
    std::shared_ptr<Record> record = Start(hooks);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::PAUSED_LOW_DISK; }));
    Rounds(*hooks.hold);
    BOOST_CHECK_EQUAL(batches.load(), 0);
    free_bytes = std::numeric_limits<uint64_t>::max();
    BOOST_REQUIRE(record->setMaxSize(0)); // measured at once
    BOOST_CHECK(WaitUntil([&] {
        const State state = record->getStatus().state;
        return batches > 0 && (state == State::RUNNING || state == State::BACKFILLING);
    }));
    record->stop();
}

BOOST_AUTO_TEST_CASE(paused_queue_bounded)
{
    // While the record is paused for lack of disk space it takes nothing from its queue, which stays within its
    // bounds and one note: the blocks left out are joined into the last note, which stands for the newest. Once the
    // space is back, the record's tip is the node's newest block, the blocks that were queued are written as
    // connected blocks, and the heights left out are PENDING.
    std::atomic<uint64_t> free_bytes{0};
    std::atomic<size_t> most_items{0}, most_bytes{0};
    RecordTestHooks hooks;
    hooks.queue_items = 8;
    hooks.free_space = [&] { return free_bytes.load(); };
    hooks.queued = [&](size_t items, size_t bytes) {
        size_t seen = most_items;
        while (items > seen && !most_items.compare_exchange_weak(seen, items)) {}
        seen = most_bytes;
        while (bytes > seen && !most_bytes.compare_exchange_weak(seen, bytes)) {}
    };
    std::shared_ptr<Record> record = Start(hooks);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::PAUSED_LOW_DISK; }));
    const std::shared_ptr<const CBlock> with = LooseBlock({CTxOut(0, OpReturn("waited"))});
    const std::shared_ptr<const CBlock> without = LooseBlock({CTxOut(1, CScript() << OP_TRUE)});
    const CBlockIndex* prev = Tip();
    std::vector<const CBlockIndex*> given;
    for (int i = 0; i < 5000; ++i) {
        const CBlockIndex* index = Fake(prev, ArithToUint256(arith_uint256(i + 1) << 128));
        record->BlockConnected(i % 3 == 0 ? with : without, index);
        given.push_back(index);
        prev = index;
    }
    BOOST_CHECK_EQUAL(most_items.load(), 9U);
    BOOST_CHECK(record->getStatus().state == State::PAUSED_LOW_DISK);
    free_bytes = std::numeric_limits<uint64_t>::max();
    BOOST_REQUIRE(record->setMaxSize(0));
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->live_tip == prev->nHeight; }));
    const VisibilityRef v = record->getVisibility();
    // The first eight blocks were queued and are written; the rest are one hole up to the newest.
    BOOST_CHECK(v->IsVisible(given[0]->nHeight) && v->IsVisible(given[7]->nHeight));
    BOOST_CHECK(!v->IsVisible(given[8]->nHeight));
    BOOST_CHECK(v->live_tip_hash == prev->GetBlockHash());
    BOOST_REQUIRE(!v->gaps->empty());
    BOOST_CHECK(v->gaps->back() == GapRange({given[8]->nHeight, prev->nHeight, GapReason::PENDING}));
    record->stop();
}

BOOST_AUTO_TEST_CASE(unreadable_range_split)
{
    // The stored list of unreadable heights holds MAX_UNREADABLE_RANGES ranges, one of them three heights whose
    // middle block reads now: covering it splits the range, and the list, one range over its bound, forgets its
    // highest. The record runs at both starts, with the middle height visible.
    for (int i = 0; i < 7; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("row %d", i)))});
    const CBlockIndex* tip = Tip();
    std::shared_ptr<Record> record = Start();
    record->stop();
    const int32_t mid = tip->nHeight - 3;
    {
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        StoredCoverage stored;
        BOOST_REQUIRE(db.Read(uint8_t{prefix::COVERAGE}, stored));
        stored.unreadable.push_back({mid - 1, mid + 1});
        for (int32_t i = 0; i < int32_t(MAX_UNREADABLE_RANGES) - 1; ++i) stored.unreadable.push_back({10000 + 3 * i, 10000 + 3 * i});
        BOOST_REQUIRE(db.Write(uint8_t{prefix::COVERAGE}, stored));
    }
    ChangeBlockByte(tip->GetAncestor(mid - 1), 0, 0x7e);
    ChangeBlockByte(tip->GetAncestor(mid + 1), 0, 0x7e);
    m_backfill = true;
    for (int start = 1; start <= 2; ++start) {
        record = Start();
        BOOST_CHECK_MESSAGE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }), "start " << start);
        BOOST_CHECK(record->getStatus().reason == FailReason::NONE);
        BOOST_CHECK(record->getVisibility()->IsVisible(mid));
        record->stop();
        CDBWrapper db(m_path, 1 << 20, false, false, true);
        StoredCoverage stored;
        BOOST_REQUIRE(db.Read(uint8_t{prefix::COVERAGE}, stored));
        BOOST_CHECK_EQUAL(stored.unreadable.size(), MAX_UNREADABLE_RANGES);
        BOOST_CHECK(stored.unreadable.front() == HeightRange({mid - 1, mid - 1}));
    }
}

BOOST_AUTO_TEST_CASE(pruned_reads_block_under_cs_main)
{
    // On a node that prunes, the block's file is read while cs_main is held, so that the node cannot delete the
    // file meanwhile (deleting an open file fails on Windows, and the node stops on that failure): another thread
    // cannot take cs_main while the file is read. On a node that does not prune the file is read without it.
    HavePruned have_pruned;
    for (int i = 0; i < 4; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("row %d", i)))});
    for (const bool prune : {true, false}) {
        std::unique_ptr<PruneMode> mode;
        if (prune) mode = std::make_unique<PruneMode>();
        std::atomic<int> reads{0}, locked_out{0};
        // A few tries show that the other thread is locked out. Where it must not be, it tries for long, in case
        // another thread of the node holds the lock for a moment.
        const int tries{prune ? 5 : 5000};
        RecordTestHooks hooks;
        hooks.backfill_gate = [](int32_t) { return true; };
        hooks.reading_block = [&](bool) {
            ++reads;
            bool got = false;
            std::thread other([&] {
                // A thread of the node that would delete the file.
                for (int i = 0; i < tries && !got; ++i) {
                    TRY_LOCK(cs_main, lock);
                    got = lock;
                    if (!got) std::this_thread::sleep_for(Ms{1});
                }
            });
            other.join();
            if (!got) ++locked_out;
        };
        const fs::path path = GetDataDir() / strprintf("under-cs-main-%d", int(prune));
        auto record = Own(std::make_shared<Record>(path, RecordOptions(), hooks));
        record->load();
        record->start();
        BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
        record->stop();
        BOOST_CHECK(reads > 4);
        BOOST_CHECK_EQUAL(locked_out.load(), prune ? reads.load() : 0);
    }
}

BOOST_AUTO_TEST_CASE(stale_rows_wait_for_initial_download)
{
    // Rows left at heights the record does not cover are erased only after the node's initial download, also on
    // a node that prunes, whose backfill does not wait for it: here rows above the record's tip after the chain
    // became shorter on another branch while the record was not running. (On the same branch the record would go on
    // covering those heights, and their rows would not be stale.)
    HavePruned have_pruned;
    LogLines lines;
    std::shared_ptr<Record> record = Start();
    const CBlockIndex* fork = Tip();
    std::vector<const CBlockIndex*> a;
    for (int i = 0; i < 3; ++i) a.push_back(Mine({}, {CTxOut(0, OpReturn(strprintf("a%d", i)))}));
    Catch(*record);
    record->stop();
    Invalidate(a[0]);
    BOOST_REQUIRE(Tip() == fork);
    Mine();
    RecordTestHooks hooks;
    hooks.backfill_gate = [](int32_t) { return true; };
    hooks.hold = std::make_shared<WorkerHold>();
    PruneMode pruned;
    record = Make(hooks);
    record->load();
    StartInDownload(*record, *hooks.hold);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING && record->getStatus().initial_download; }));
    // Rounds of the worker with nothing left to read: the rows above the tip are still held.
    Rounds(*hooks.hold, 5);
    BOOST_CHECK(Numbers(lines, LogEvent::STALE_ERASED).empty());
    BOOST_CHECK(record->getStatus().rows > AllRows(*record, false).size());
    uiInterface.NotifyBlockTip(SynchronizationState::POST_INIT, Tip());
    BOOST_CHECK(WaitUntil([&] { return !Numbers(lines, LogEvent::STALE_ERASED).empty(); }));
    // The line comes before the batch that erases the last of them.
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().rows == AllRows(*record, false).size(); }));
    record->stop();
}

BOOST_AUTO_TEST_CASE(download_end_without_block)
{
    // The node leaves its initial download without a notification when no block comes: the record asks the node
    // again now and then, and a node that does not prune then reads its older blocks, with no new block.
    for (int i = 0; i < 3; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("old %d", i)))});
    std::atomic<bool> download{true};
    RecordTestHooks hooks;
    hooks.initial_download = [&] { return download.load(); };
    hooks.hold = std::make_shared<WorkerHold>();
    m_backfill = true;
    std::shared_ptr<Record> record = Make(hooks);
    record->load();
    StartInDownload(*record, *hooks.hold);
    BOOST_CHECK(record->getStatus().state == State::BACKFILLING);
    download = false;
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    BOOST_CHECK(!record->getStatus().initial_download);
    BOOST_CHECK_EQUAL(AllRows(*record, false).size(), 3U);
    record->stop();
}

BOOST_AUTO_TEST_CASE(no_progress_line_while_waiting)
{
    // The line that says how far the backfill has come is written only while it may read: a node that does not
    // prune waits for the end of its initial download, and says nothing meanwhile.
    LogLines lines;
    std::atomic<int> asked{0};
    RecordTestHooks hooks;
    hooks.backfill_progress_interval = Ms{20};
    hooks.backfill_gate = [&](int32_t) { ++asked; return true; };
    // Slow, so that the reading lasts many intervals.
    hooks.backfill_read = [](int32_t) { std::this_thread::sleep_for(Ms{10}); };
    hooks.hold = std::make_shared<WorkerHold>();
    std::shared_ptr<Record> record = Make(hooks);
    record->load();
    StartInDownload(*record, *hooks.hold);
    // Many intervals of 20 ms pass while the backfill waits.
    const int after = asked;
    BOOST_REQUIRE(WaitUntil([&] { return asked > after + 30; }));
    BOOST_CHECK(Numbers(lines, LogEvent::BACKFILL_PROGRESS).empty());
    BOOST_CHECK(Numbers(lines, LogEvent::OLDER_BLOCK).empty());
    uiInterface.NotifyBlockTip(SynchronizationState::POST_INIT, Tip());
    BOOST_CHECK(WaitUntil([&] { return !Numbers(lines, LogEvent::BACKFILL_PROGRESS).empty(); }));
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    record->stop();
}

BOOST_AUTO_TEST_CASE(undo_tried_twice_in_a_run)
{
    // Undo data the node has and that cannot be read is tried once more in the same run, after UNDO_RETRY_DELAY
    // (made short here). When the second try reads it, the coins are found. When it fails too, the coins are taken
    // as not available, as for undo data the node deleted: the rows are final, and a reader sees the record RUNNING
    // with nothing pending. A later start does not make a final row pending again, even when the undo data reads.
    LogLines lines;
    RecordTestHooks hooks;
    hooks.hold = std::make_shared<WorkerHold>();
    hooks.undo_retry_delay = Ms{300};
    m_backfill = true;
    std::shared_ptr<Record> record = Start(hooks);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    // Mines a block of one paid message while the worker waits, and spoils its undo data before the worker reads it.
    const auto spoiled = [&](const std::string& text, std::string& kept) {
        hooks.hold->Close();
        BOOST_REQUIRE(WaitUntil([&] { return hooks.hold->WaitUntilHeld(Ms{10}); }));
        const CBlockIndex* index = Mine({Message({OpReturn(text)})});
        kept = UndoBytes(index, std::string(16, '\xee'));
        SyncWithValidationInterfaceQueue();
        hooks.hold->Open();
        Catch(*record, index);
        return index;
    };
    const auto line = [&](const CBlockIndex* index, int attempt) {
        return strprintf("%s the undo data of block %d could not be read (try %d of 2)", LOG_PREFIX, index->nHeight, attempt);
    };
    const auto paid_by = [&](const CBlockIndex* index) {
        RowView row;
        BOOST_REQUIRE(record->readRow({index->nHeight, 0}, row, nullptr) == ReadResult::FOUND);
        return row.tx;
    };

    // The second try reads the undo data.
    std::string kept_a;
    const CBlockIndex* a = spoiled("tried again", kept_a);
    BOOST_REQUIRE(WaitUntil([&] { return !lines.Containing(line(a, 1)).empty(); }));
    BOOST_CHECK(paid_by(a).paid_by_kind == PaidByKind::PENDING);
    UndoBytes(a, kept_a);
    BOOST_CHECK(WaitUntil([&] { return paid_by(a).paid_by_kind == PaidByKind::SCRIPT; }));
    BOOST_CHECK(lines.Containing(line(a, 2)).empty());

    // The second try fails too: final, not available.
    std::string kept_b;
    const CBlockIndex* b = spoiled("unreadable twice", kept_b);
    BOOST_REQUIRE(WaitUntil([&] { return !lines.Containing(line(b, 2)).empty(); }));
    BOOST_CHECK(WaitUntil([&] { return paid_by(b).paid_by_kind == PaidByKind::UNAVAILABLE; }));
    BOOST_CHECK(!(paid_by(b).tx_flags & TX_SPENT_PENDING));
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    BOOST_CHECK(record->getVisibility()->gaps->empty());
    Rounds(*hooks.hold);
    BOOST_CHECK_EQUAL(lines.Containing(line(b, 1)).size(), 1U);
    BOOST_CHECK_EQUAL(lines.Containing(line(b, 2)).size(), 1U);
    record->stop();

    // A later start, with the undo data readable again: the row stays final.
    UndoBytes(b, kept_b);
    record = Start(hooks);
    Catch(*record);
    Rounds(*hooks.hold);
    BOOST_CHECK(paid_by(b).paid_by_kind == PaidByKind::UNAVAILABLE);
    BOOST_CHECK(paid_by(a).paid_by_kind == PaidByKind::SCRIPT);
    record->stop();
}

BOOST_AUTO_TEST_CASE(backfill_undo_unreadable)
{
    // A block the backfill reads whose undo data cannot be read: its coins stay to be looked up (not given up at the
    // first failure), and a start before the second try, when the undo data reads again, finds them.
    LogLines lines;
    const TestCoin coin = Take();
    const CMutableTransaction paid = Spend({coin}, {CTxOut(0, OpReturn("paid")), CTxOut(coin.value - 12000, m_script)});
    const CBlockIndex* b = Mine({paid});
    for (int i = 0; i < 3; ++i) Mine();
    std::string rev_path;
    std::string kept_undo(16, '\0');
    {
        LOCK(cs_main);
        rev_path = GetBlockPosFilename(FlatFilePos(b->nFile, 0)).string();
        rev_path.replace(rev_path.rfind("blk"), 3, "rev");
        std::fstream file(rev_path, std::ios::in | std::ios::out | std::ios::binary);
        BOOST_REQUIRE(file.good());
        file.seekg(b->nUndoPos);
        file.read(&kept_undo[0], kept_undo.size());
        file.seekp(b->nUndoPos);
        const std::string junk(16, '\xee');
        file.write(junk.data(), junk.size());
    }
    m_backfill = true;
    std::shared_ptr<Record> record = Start();
    const std::string undo_line = strprintf("%s the undo data of block %d could not be read", LOG_PREFIX, b->nHeight);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING && !lines.Containing(undo_line).empty(); }));
    RowView row;
    BOOST_REQUIRE(record->readRow({b->nHeight, 0}, row, nullptr) == ReadResult::FOUND);
    BOOST_CHECK(row.tx.paid_by_kind == PaidByKind::PENDING);
    BOOST_CHECK(row.tx.tx_flags & TX_SPENT_PENDING);
    record->stop();
    BOOST_CHECK_EQUAL(lines.Containing(undo_line).size(), 1U);
    {
        std::fstream file(rev_path, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(b->nUndoPos);
        file.write(kept_undo.data(), kept_undo.size());
    }
    record = Start();
    BOOST_CHECK(WaitUntil([&] {
        RowView again;
        return record->readRow({b->nHeight, 0}, again, nullptr) == ReadResult::FOUND && again.tx.paid_by_kind == PaidByKind::SCRIPT;
    }));
    record->stop();
}

BOOST_AUTO_TEST_CASE(undo_file_ends_early)
{
    // An undo file that ends before a block's undo data, as in a blocks directory that was copied only in part. The
    // node's reader of undo data returns false for undo data that is damaged, but for this it throws. To the record
    // both are undo data that the node has and that could not be read: it tries twice, the first time when it reads
    // the block and the second time when it looks the coins up again, and then takes the block's coins as not
    // available. It does not fail.
    LogLines lines;
    const TestCoin coin = Take();
    const CMutableTransaction paid = Spend({coin}, {CTxOut(0, OpReturn("paid")), CTxOut(coin.value - 12000, m_script)});
    const CBlockIndex* b = Mine({paid});
    // The file is cut where b's undo data begin: before the eight bytes (the network's mark and the size) that
    // precede them. What is cut off is put back at the end.
    std::string rev_path;
    uint32_t cut_at = 0;
    {
        LOCK(cs_main);
        BOOST_REQUIRE(b->nStatus & BLOCK_HAVE_UNDO);
        rev_path = GetBlockPosFilename(FlatFilePos(b->nFile, 0)).string();
        rev_path.replace(rev_path.rfind("blk"), 3, "rev");
        cut_at = b->nUndoPos - 8;
    }
    std::string cut_off;
    {
        std::ifstream file(rev_path, std::ios::binary);
        BOOST_REQUIRE(file.good());
        file.seekg(cut_at);
        cut_off.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    BOOST_REQUIRE(!cut_off.empty());
    fs::resize_file(rev_path, cut_at);

    RecordTestHooks hooks;
    hooks.undo_retry_delay = Ms{300};
    m_backfill = true;
    std::shared_ptr<Record> record = Start(hooks);
    const auto line = [&](int attempt) {
        return strprintf("%s the undo data of block %d could not be read (try %d of 2)", LOG_PREFIX, b->nHeight, attempt);
    };
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::FAILED || !lines.Containing(line(2)).empty(); }));
    BOOST_REQUIRE(record->getStatus().state != State::FAILED);
    BOOST_CHECK_EQUAL(lines.Containing(line(1)).size(), 1U);
    BOOST_CHECK(WaitUntil([&] {
        RowView row;
        return record->readRow({b->nHeight, 0}, row, nullptr) == ReadResult::FOUND && row.tx.paid_by_kind == PaidByKind::UNAVAILABLE;
    }));
    BOOST_CHECK(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    BOOST_CHECK(record->getVisibility()->gaps->empty());
    record->stop();
    {
        std::ofstream file(rev_path, std::ios::binary | std::ios::app);
        file.write(cut_off.data(), cut_off.size());
    }
}

BOOST_AUTO_TEST_CASE(walk_bounded)
{
    // A run of more heights whose blocks are gone than one walk looks at: each walk classifies at most
    // BACKFILL_WALK_HEIGHTS of them in one hold of cs_main, so the PRUNED heights grow by at most that much from one
    // snapshot to the next, and at the end all of them are PRUNED.
    const int GONE{BACKFILL_WALK_HEIGHTS + 2500};
    std::atomic<uint64_t> largest_step{0};
    std::atomic<uint64_t> last_pruned{0};
    RecordTestHooks hooks;
    hooks.queue_bound = 0;
    hooks.published = [&](const VisibilityRef& v) {
        const uint64_t pruned = v->GapHeights(GapReason::PRUNED);
        if (pruned > last_pruned) {
            const uint64_t step = pruned - last_pruned;
            if (step > largest_step) largest_step = step;
        }
        last_pruned = pruned;
    };
    std::shared_ptr<Record> record = Start(hooks);
    const std::shared_ptr<const CBlock> with = LooseBlock({CTxOut(0, OpReturn("left out"))});
    const std::shared_ptr<const CBlock> without = LooseBlock({CTxOut(1, CScript() << OP_TRUE)});
    const CBlockIndex* prev = Tip();
    for (int i = 0; i < GONE; ++i) {
        // Blocks with rows that the full queue leaves out, whose data the node does not have.
        const CBlockIndex* index = Fake(prev, ArithToUint256(arith_uint256(i + 1) << 128));
        record->BlockConnected(with, index);
        prev = index;
    }
    const CBlockIndex* top = Fake(prev, ArithToUint256(arith_uint256(GONE + 1) << 128));
    record->BlockConnected(without, top);
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->live_tip == top->nHeight; }, Ms{120000}));
    m_backfill = true;
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }, Ms{120000}));
    BOOST_CHECK(record->getVisibility()->GapHeights(GapReason::PRUNED) >= uint64_t(GONE));
    BOOST_CHECK(largest_step <= uint64_t(BACKFILL_WALK_HEIGHTS));
    BOOST_CHECK(largest_step > 0);
    record->stop();
}

BOOST_AUTO_TEST_CASE(status_counts_blocks)
{
    // `blocks` counts the blocks with rows, `rows` their rows and `txs` the transactions with rows: one block with
    // two rows in one transaction and one in another.
    std::shared_ptr<Record> record = Start();
    const CBlockIndex* index = Mine({Message({OpReturn("one"), OpReturn("two")}), Message({OpReturn("three")})});
    Catch(*record, index);
    const RecordStatus status = record->getStatus();
    BOOST_CHECK_EQUAL(status.blocks, 1U);
    BOOST_CHECK_EQUAL(status.rows, 3U);
    BOOST_CHECK_EQUAL(status.txs, 2U);
    record->stop();
}

BOOST_AUTO_TEST_CASE(measured_after_bytes_written)
{
    // The files are measured again after MEASURE_AFTER_BYTES written (here made 16 KiB), not only once a minute.
    std::atomic<int> measured{0};
    RecordTestHooks hooks;
    hooks.measure_after_bytes = 16 << 10;
    hooks.file_size = [&] { ++measured; return FilesSize(m_path); };
    std::shared_ptr<Record> record = Start(hooks);
    BOOST_REQUIRE(WaitUntil([&] { return measured > 0; }));
    const int first = measured;
    // Small blocks: under the threshold together.
    for (int i = 0; i < 3; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("small %d", i)))});
    Catch(*record);
    BOOST_CHECK_EQUAL(measured.load(), first);
    // Then more than 16 KiB.
    for (int i = 0; i < 4; ++i) Mine({}, {CTxOut(0, Script(MakeScript(9000, -1, uint32_t(i))))});
    Catch(*record);
    BOOST_CHECK(WaitUntil([&] { return measured > first; }));
    record->stop();
}

BOOST_AUTO_TEST_CASE(failure_snapshot_carries_counter)
{
    // A batch that raises the removal counter and then fails to be written changes nothing in the files: when the
    // record fails, its current snapshot carries the counter's value, so a reader's check passes, and the rows it
    // shows are still read.
    std::atomic<bool> fail{false};
    RecordTestHooks hooks;
    hooks.before_write = [&](const BatchInfo& info) {
        if (fail && info.uncovers) throw dbwrapper_error("a write that fails");
    };
    std::shared_ptr<Record> record = Start(hooks);
    const CBlockIndex* a = Mine({Message({OpReturn("a")})});
    const CBlockIndex* b = Mine({Message({OpReturn("b")})});
    Catch(*record, b);
    const VisibilityRef before = record->getVisibility();
    fail = true;
    Invalidate(b);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::FAILED; }));
    const VisibilityRef v = record->getVisibility();
    BOOST_CHECK(record->getRemovals() > before->removals);
    BOOST_CHECK_EQUAL(v->removals, record->getRemovals());
    BOOST_CHECK(v->generation > before->generation);
    BOOST_CHECK(*v->coverage == *before->coverage);
    BOOST_CHECK_EQUAL(RowsAt(*record, a->nHeight).size(), 1U);
    BOOST_CHECK_EQUAL(RowsAt(*record, b->nHeight).size(), 1U);
    record->stop();
}

BOOST_AUTO_TEST_CASE(readers_during_history)
{
    // While the record reads older blocks, follows a reorganisation and removes old heights for the size limit, what
    // a reader sees is written: just before each batch, the published snapshot holds exactly the rows of its tip's
    // chain, and a batch that erases rows it shows or uncovers heights raises the removal counter before it is
    // written, and no other batch raises it.
    // Readers on another thread never see a row their snapshot does not show.
    for (int i = 0; i < 8; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("old %d", i)))});
    Problems problems;
    Record* raw = nullptr;
    std::atomic<const CBlockIndex*> published_tip{nullptr};
    std::atomic<int> checked{0};
    std::atomic<uint64_t> files{0};
    RecordTestHooks hooks;
    hooks.backfill_gate = [](int32_t) { return true; };
    // Slow, so that the reorganisation and the readers meet the backfill.
    hooks.backfill_read = [](int32_t) { std::this_thread::sleep_for(Ms{2}); };
    hooks.file_size = [&] {
        const uint64_t size = files.exchange(0);
        return size ? size : FilesSize(m_path);
    };
    hooks.before_write = [&](const BatchInfo& info) {
        const VisibilityRef v = raw->getVisibility();
        CheckHolds(*raw, v, published_tip, problems);
        if ((info.erases || info.uncovers) && info.removals <= v->removals) problems.Add("a batch removed rows before the counter rose");
        if (!info.erases && !info.uncovers && info.removals != v->removals) problems.Add("a batch that removes nothing a reader sees raised the counter");
        ++checked;
    };
    hooks.after_write = [&](const BatchInfo& info) { published_tip = info.tip; };
    std::shared_ptr<Record> record = Make(hooks);
    raw = record.get();
    published_tip = Tip();
    record->load();
    record->start();
    Watcher watcher(*record);
    const CBlockIndex* top = Tip();
    Invalidate(top);
    for (int i = 0; i < 2; ++i) Mine({}, {CTxOut(0, OpReturn(strprintf("new %d", i)))});
    Catch(*record);
    BOOST_REQUIRE(WaitUntil([&] { return record->getStatus().state == State::RUNNING; }));
    files = 100 * MIB + 1;
    BOOST_REQUIRE(record->setMaxSize(100 * MIB));
    BOOST_REQUIRE(WaitUntil([&] { return record->getVisibility()->floor > 0; }));
    watcher.Stop();
    record->stop();
    BOOST_CHECK(checked > 3);
    BOOST_CHECK(watcher.reads > 0);
    for (const std::string& problem : problems.List()) BOOST_ERROR(problem);
    for (const std::string& problem : watcher.problems.List()) BOOST_ERROR(problem);
}

BOOST_AUTO_TEST_SUITE_END()
