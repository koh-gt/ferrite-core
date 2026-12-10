// Copyright (c) 2012-2020 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <wallet/wallet.h>

#include <algorithm>
#include <future>
#include <memory>
#include <stdint.h>
#include <vector>

#include <chainparams.h>
#include <consensus/consensus.h>
#include <interfaces/chain.h>
#include <interfaces/wallet.h>
#include <mw/models/block/Block.h>
#include <mw/models/block/Header.h>
#include <node/context.h>
#include <policy/policy.h>
#include <rpc/server.h>
#include <test/util/logging.h>
#include <test/util/setup_common.h>
#include <test_framework/TxBuilder.h>
#include <util/ref.h>
#include <util/translation.h>
#include <validation.h>
#include <wallet/coincontrol.h>
#include <wallet/test/wallet_test_fixture.h>
#include <wallet/txrecord.h>

#include <boost/test/unit_test.hpp>
#include <univalue.h>

RPCHelpMan importmulti();
RPCHelpMan dumpwallet();
RPCHelpMan importwallet();

// Ensure that fee levels defined in the wallet are at least as high
// as the default levels for node policy.
static_assert(DEFAULT_TRANSACTION_MINFEE >= DEFAULT_MIN_RELAY_TX_FEE, "wallet minimum fee is smaller than default relay fee");
static_assert(WALLET_INCREMENTAL_RELAY_FEE >= DEFAULT_INCREMENTAL_RELAY_FEE, "wallet incremental fee is smaller than default incremental relay fee");

BOOST_FIXTURE_TEST_SUITE(wallet_tests, WalletTestingSetup)

static std::shared_ptr<CWallet> TestLoadWallet(interfaces::Chain& chain)
{
    DatabaseOptions options;
    DatabaseStatus status;
    bilingual_str error;
    std::vector<bilingual_str> warnings;
    auto database = MakeWalletDatabase("", options, status, error);
    auto wallet = CWallet::Create(chain, "", std::move(database), options.create_flags, error, warnings);
    wallet->postInitProcess();
    return wallet;
}

static void TestUnloadWallet(std::shared_ptr<CWallet>&& wallet)
{
    SyncWithValidationInterfaceQueue();
    wallet->m_chain_notifications_handler.reset();
    UnloadWallet(std::move(wallet));
}

// The fee of a test spend. Bitcoin's helper paid DEFAULT_TRANSACTION_MAXFEE, which is 0.1 BTC there but 500 FEC on
// Ferrite, more than the 100 FEC of a regtest coinbase: the spend had a negative output and its block was rejected.
// This is Bitcoin's amount.
static const CAmount TEST_SPEND_FEE{COIN / 10};

static CMutableTransaction TestSimpleSpend(const CTransaction& from, uint32_t index, const CKey& key, const CScript& pubkey)
{
    CMutableTransaction mtx;
    mtx.vout.push_back({from.vout[index].nValue - TEST_SPEND_FEE, pubkey});
    mtx.vin.push_back({CTxIn{from.GetHash(), index}});
    FillableSigningProvider keystore;
    keystore.AddKey(key);
    std::map<COutPoint, Coin> coins;
    coins[mtx.vin[0].prevout].out = from.vout[index];
    std::map<int, std::string> input_errors;
    BOOST_CHECK(SignTransaction(mtx, &keystore, coins, SIGHASH_ALL, input_errors));
    return mtx;
}

static void AddKey(CWallet& wallet, const CKey& key)
{
    auto spk_man = wallet.GetOrCreateLegacyScriptPubKeyMan();
    LOCK2(wallet.cs_wallet, spk_man->cs_KeyStore);
    spk_man->AddKeyPubKey(key, key.GetPubKey());
}

BOOST_FIXTURE_TEST_CASE(scan_for_wallet_transactions, TestChain100Setup)
{
    // Cap last block file size, and mine new block in a new block file.
    CBlockIndex* oldTip = ::ChainActive().Tip();
    GetBlockFileInfo(oldTip->GetBlockPos().nFile)->nSize = MAX_BLOCKFILE_SIZE;
    CreateAndProcessBlock({}, GetScriptForRawPubKey(coinbaseKey.GetPubKey()));
    CBlockIndex* newTip = ::ChainActive().Tip();

    NodeContext node;
    auto chain = interfaces::MakeChain(node);

    // Verify ScanForWalletTransactions fails to read an unknown start block.
    {
        CWallet wallet(chain.get(), "", CreateDummyWalletDatabase());
        {
            LOCK(wallet.cs_wallet);
            wallet.SetLastBlockProcessed(::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash());
        }
        AddKey(wallet, coinbaseKey);
        WalletRescanReserver reserver(wallet);
        reserver.reserve();
        CWallet::ScanResult result = wallet.ScanForWalletTransactions({} /* start_block */, 0 /* start_height */, {} /* max_height */, reserver, false /* update */);
        BOOST_CHECK_EQUAL(result.status, CWallet::ScanResult::FAILURE);
        BOOST_CHECK(result.last_failed_block.IsNull());
        BOOST_CHECK(result.last_scanned_block.IsNull());
        BOOST_CHECK(!result.last_scanned_height);
        BOOST_CHECK_EQUAL(wallet.GetBalance().m_mine_immature, 0);
    }

    // Verify ScanForWalletTransactions picks up transactions in both the old
    // and new block files.
    {
        CWallet wallet(chain.get(), "", CreateDummyWalletDatabase());
        {
            LOCK(wallet.cs_wallet);
            wallet.SetLastBlockProcessed(::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash());
        }
        AddKey(wallet, coinbaseKey);
        WalletRescanReserver reserver(wallet);
        reserver.reserve();
        CWallet::ScanResult result = wallet.ScanForWalletTransactions(oldTip->GetBlockHash(), oldTip->nHeight, {} /* max_height */, reserver, false /* update */);
        BOOST_CHECK_EQUAL(result.status, CWallet::ScanResult::SUCCESS);
        BOOST_CHECK(result.last_failed_block.IsNull());
        BOOST_CHECK_EQUAL(result.last_scanned_block, newTip->GetBlockHash());
        BOOST_CHECK_EQUAL(*result.last_scanned_height, newTip->nHeight);
        BOOST_CHECK_EQUAL(wallet.GetBalance().m_mine_immature, 100 * COIN);
    }

    // Prune the older block file.
    {
        LOCK(cs_main);
        Assert(m_node.chainman)->m_blockman.PruneOneBlockFile(oldTip->GetBlockPos().nFile);
    }
    UnlinkPrunedFiles({oldTip->GetBlockPos().nFile});

    // Verify ScanForWalletTransactions only picks transactions in the new block
    // file.
    {
        CWallet wallet(chain.get(), "", CreateDummyWalletDatabase());
        {
            LOCK(wallet.cs_wallet);
            wallet.SetLastBlockProcessed(::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash());
        }
        AddKey(wallet, coinbaseKey);
        WalletRescanReserver reserver(wallet);
        reserver.reserve();
        CWallet::ScanResult result = wallet.ScanForWalletTransactions(oldTip->GetBlockHash(), oldTip->nHeight, {} /* max_height */, reserver, false /* update */);
        BOOST_CHECK_EQUAL(result.status, CWallet::ScanResult::FAILURE);
        BOOST_CHECK_EQUAL(result.last_failed_block, oldTip->GetBlockHash());
        BOOST_CHECK_EQUAL(result.last_scanned_block, newTip->GetBlockHash());
        BOOST_CHECK_EQUAL(*result.last_scanned_height, newTip->nHeight);
        BOOST_CHECK_EQUAL(wallet.GetBalance().m_mine_immature, 50 * COIN);
    }

    // Prune the remaining block file.
    {
        LOCK(cs_main);
        Assert(m_node.chainman)->m_blockman.PruneOneBlockFile(newTip->GetBlockPos().nFile);
    }
    UnlinkPrunedFiles({newTip->GetBlockPos().nFile});

    // Verify ScanForWalletTransactions scans no blocks.
    {
        CWallet wallet(chain.get(), "", CreateDummyWalletDatabase());
        {
            LOCK(wallet.cs_wallet);
            wallet.SetLastBlockProcessed(::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash());
        }
        AddKey(wallet, coinbaseKey);
        WalletRescanReserver reserver(wallet);
        reserver.reserve();
        CWallet::ScanResult result = wallet.ScanForWalletTransactions(oldTip->GetBlockHash(), oldTip->nHeight, {} /* max_height */, reserver, false /* update */);
        BOOST_CHECK_EQUAL(result.status, CWallet::ScanResult::FAILURE);
        BOOST_CHECK_EQUAL(result.last_failed_block, newTip->GetBlockHash());
        BOOST_CHECK(result.last_scanned_block.IsNull());
        BOOST_CHECK(!result.last_scanned_height);
        BOOST_CHECK_EQUAL(wallet.GetBalance().m_mine_immature, 0);
    }
}

BOOST_FIXTURE_TEST_CASE(importmulti_rescan, TestChain100Setup)
{
    // Cap last block file size, and mine new block in a new block file.
    CBlockIndex* oldTip = ::ChainActive().Tip();
    GetBlockFileInfo(oldTip->GetBlockPos().nFile)->nSize = MAX_BLOCKFILE_SIZE;
    CreateAndProcessBlock({}, GetScriptForRawPubKey(coinbaseKey.GetPubKey()));
    CBlockIndex* newTip = ::ChainActive().Tip();

    NodeContext node;
    auto chain = interfaces::MakeChain(node);

    // Prune the older block file.
    {
        LOCK(cs_main);
        Assert(m_node.chainman)->m_blockman.PruneOneBlockFile(oldTip->GetBlockPos().nFile);
    }
    UnlinkPrunedFiles({oldTip->GetBlockPos().nFile});

    // Verify importmulti RPC returns failure for a key whose creation time is
    // before the missing block, and success for a key whose creation time is
    // after.
    {
        std::shared_ptr<CWallet> wallet = std::make_shared<CWallet>(chain.get(), "", CreateDummyWalletDatabase());
        wallet->SetupLegacyScriptPubKeyMan();
        WITH_LOCK(wallet->cs_wallet, wallet->SetLastBlockProcessed(newTip->nHeight, newTip->GetBlockHash()));
        AddWallet(wallet);
        UniValue keys;
        keys.setArray();
        UniValue key;
        key.setObject();
        key.pushKV("scriptPubKey", HexStr(GetScriptForRawPubKey(coinbaseKey.GetPubKey())));
        key.pushKV("timestamp", 0);
        key.pushKV("internal", UniValue(true));
        keys.push_back(key);
        key.clear();
        key.setObject();
        CKey futureKey;
        futureKey.MakeNewKey(true);
        key.pushKV("scriptPubKey", HexStr(GetScriptForRawPubKey(futureKey.GetPubKey())));
        key.pushKV("timestamp", newTip->GetBlockTimeMax() + TIMESTAMP_WINDOW + 1);
        key.pushKV("internal", UniValue(true));
        keys.push_back(key);
        util::Ref context;
        JSONRPCRequest request(context);
        request.params.setArray();
        request.params.push_back(keys);

        UniValue response = importmulti().HandleRequest(request);
        BOOST_CHECK_EQUAL(response.write(),
            strprintf("[{\"success\":false,\"error\":{\"code\":-1,\"message\":\"Rescan failed for key with creation "
                      "timestamp %d. There was an error reading a block from time %d, which is after or within %d "
                      "seconds of key creation, and could contain transactions pertaining to the key. As a result, "
                      "transactions and coins using this key may not appear in the wallet. This error could be caused "
                      "by pruning or data corruption (see ferrited log for details) and could be dealt with by "
                      "downloading and rescanning the relevant blocks (see -reindex and -rescan "
                      "options).\"}},{\"success\":true}]",
                              0, oldTip->GetBlockTimeMax(), TIMESTAMP_WINDOW));
        RemoveWallet(wallet, nullopt);
    }
}

// Verify importwallet RPC starts rescan at earliest block with timestamp
// greater or equal than key birthday. Previously there was a bug where
// importwallet RPC would start the scan at the latest block with timestamp less
// than or equal to key birthday.
BOOST_FIXTURE_TEST_CASE(importwallet_rescan, TestChain100Setup)
{
    // Create two blocks with same timestamp to verify that importwallet rescan
    // will pick up both blocks, not just the first.
    const int64_t BLOCK_TIME = ::ChainActive().Tip()->GetBlockTimeMax() + 5;
    SetMockTime(BLOCK_TIME);
    m_coinbase_txns.emplace_back(CreateAndProcessBlock({}, GetScriptForRawPubKey(coinbaseKey.GetPubKey())).vtx[0]);
    m_coinbase_txns.emplace_back(CreateAndProcessBlock({}, GetScriptForRawPubKey(coinbaseKey.GetPubKey())).vtx[0]);

    // Set key birthday to block time increased by the timestamp window, so
    // rescan will start at the block time.
    const int64_t KEY_TIME = BLOCK_TIME + TIMESTAMP_WINDOW;
    SetMockTime(KEY_TIME);
    m_coinbase_txns.emplace_back(CreateAndProcessBlock({}, GetScriptForRawPubKey(coinbaseKey.GetPubKey())).vtx[0]);

    NodeContext node;
    auto chain = interfaces::MakeChain(node);

    std::string backup_file = (GetDataDir() / "wallet.backup").string();

    // Import key into wallet and call dumpwallet to create backup file.
    {
        std::shared_ptr<CWallet> wallet = std::make_shared<CWallet>(chain.get(), "", CreateDummyWalletDatabase());
        {
            auto spk_man = wallet->GetOrCreateLegacyScriptPubKeyMan();
            LOCK2(wallet->cs_wallet, spk_man->cs_KeyStore);
            spk_man->mapKeyMetadata[coinbaseKey.GetPubKey().GetID()].nCreateTime = KEY_TIME;
            spk_man->AddKeyPubKey(coinbaseKey, coinbaseKey.GetPubKey());

            AddWallet(wallet);
            wallet->SetLastBlockProcessed(::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash());
        }
        util::Ref context;
        JSONRPCRequest request(context);
        request.params.setArray();
        request.params.push_back(backup_file);

        ::dumpwallet().HandleRequest(request);
        RemoveWallet(wallet, nullopt);
    }

    // Call importwallet RPC and verify all blocks with timestamps >= BLOCK_TIME
    // were scanned, and no prior blocks were scanned.
    {
        std::shared_ptr<CWallet> wallet = std::make_shared<CWallet>(chain.get(), "", CreateDummyWalletDatabase());
        LOCK(wallet->cs_wallet);
        wallet->SetupLegacyScriptPubKeyMan();

        util::Ref context;
        JSONRPCRequest request(context);
        request.params.setArray();
        request.params.push_back(backup_file);
        AddWallet(wallet);
        wallet->SetLastBlockProcessed(::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash());
        ::importwallet().HandleRequest(request);
        RemoveWallet(wallet, nullopt);

        BOOST_CHECK_EQUAL(wallet->mapWallet.size(), 3U);
        BOOST_CHECK_EQUAL(m_coinbase_txns.size(), 103U);
        for (size_t i = 0; i < m_coinbase_txns.size(); ++i) {
            bool found = wallet->GetWalletTx(m_coinbase_txns[i]->GetHash());
            bool expected = i >= 100;
            BOOST_CHECK_EQUAL(found, expected);
        }
    }

    SetMockTime(0);
}

// Check that GetImmatureCredit() returns a newly calculated value instead of
// the cached value after a MarkDirty() call.
//
// This is a regression test written to verify a bugfix for the immature credit
// function. Similar tests probably should be written for the other credit and
// debit functions.
BOOST_FIXTURE_TEST_CASE(coin_mark_dirty_immature_credit, TestChain100Setup)
{
    NodeContext node;
    auto chain = interfaces::MakeChain(node);

    CWallet wallet(chain.get(), "", CreateDummyWalletDatabase());
    auto spk_man = wallet.GetOrCreateLegacyScriptPubKeyMan();
    CWalletTx wtx(&wallet, m_coinbase_txns.back());

    LOCK2(wallet.cs_wallet, spk_man->cs_KeyStore);
    wallet.SetLastBlockProcessed(::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash());

    CWalletTx::Confirmation confirm(CWalletTx::Status::CONFIRMED, ::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash(), 0);
    wtx.m_confirm = confirm;

    // Call GetImmatureCredit() once before adding the key to the wallet to
    // cache the current immature credit amount, which is 0.
    BOOST_CHECK_EQUAL(wtx.GetImmatureCredit(), 0);

    // Invalidate the cached value, add the key, and make sure a new immature
    // credit amount is calculated.
    wtx.MarkDirty();
    BOOST_CHECK(spk_man->AddKeyPubKey(coinbaseKey, coinbaseKey.GetPubKey()));
    BOOST_CHECK_EQUAL(wtx.GetImmatureCredit(), 50*COIN);
}

/** Regtest on which the coinbasematurity deployment applies to every block, so that every coinbase needs 100 blocks. */
struct CoinbaseMaturityTestingSetup : public TestingSetup {
    CoinbaseMaturityTestingSetup() : TestingSetup{CBaseChainParams::REGTEST, {"-vbparams=coinbasematurity:-1:0"}} {}
};

/** A coinbase in a wallet is mature after maturity_confirmations confirmations: GetCoinbaseMaturityConfirmations,
 *  GetBlocksToMaturity and IsImmature at every depth up to 120, and the figures the GUI shows (WalletTxStatus). A
 *  coinbase that is not in the active chain counts as created in the next block. */
static void CheckWalletCoinbaseMaturity(interfaces::Chain& chain, int maturity_confirmations)
{
    const auto wallet = std::make_shared<CWallet>(&chain, "", CreateDummyWalletDatabase());
    const auto wallet_interface = interfaces::MakeWallet(wallet);
    CMutableTransaction coinbase;
    coinbase.vin.resize(1);
    coinbase.vout.emplace_back(50 * COIN, CScript() << OP_TRUE);
    BOOST_REQUIRE(CTransaction(coinbase).IsCoinBase());
    const uint256 genesis = Params().GenesisBlock().GetHash();
    LOCK(wallet->cs_wallet);
    CWalletTx* wtx = wallet->AddToWallet(MakeTransactionRef(coinbase), boost::none, {CWalletTx::Status::CONFIRMED, 0, genesis, 0});
    BOOST_REQUIRE(wtx);
    const auto check = [&](int depth) {
        BOOST_CHECK_EQUAL(wtx->GetDepthInMainChain(), depth);
        BOOST_CHECK_EQUAL(wtx->GetCoinbaseMaturityConfirmations(), maturity_confirmations);
        BOOST_CHECK_EQUAL(wtx->GetBlocksToMaturity(), std::max(0, maturity_confirmations - depth));
        BOOST_CHECK_EQUAL(wtx->IsImmature(), depth < maturity_confirmations);
        interfaces::WalletTxStatus status;
        interfaces::WalletOrderForm order_form;
        bool in_mempool;
        int num_blocks;
        wallet_interface->getWalletTxDetails(wtx->GetHash(), status, order_form, in_mempool, num_blocks);
        BOOST_CHECK_EQUAL(status.coinbase_maturity_confirmations, maturity_confirmations);
        BOOST_CHECK_EQUAL(status.blocks_to_maturity, std::max(0, maturity_confirmations - depth));
    };
    // Created in the block at height 0; the wallet's last block is depth - 1.
    for (int depth = 1; depth <= 120; ++depth) {
        wallet->SetLastBlockProcessed(depth - 1, genesis);
        check(depth);
    }
    wtx->setUnconfirmed();
    check(0);
}

BOOST_FIXTURE_TEST_CASE(coinbase_maturity_without_rule, RegTestingSetup)
{
    // The coinbasematurity deployment does not apply (the regtest default): mature after 11 confirmations, one
    // more than the 10 blocks after which the node accepts a spend.
    CheckWalletCoinbaseMaturity(*m_node.chain, COINBASE_MATURITY + 1);
}

BOOST_FIXTURE_TEST_CASE(coinbase_maturity_with_rule, CoinbaseMaturityTestingSetup)
{
    // The deployment applies from height 0: mature after 101 confirmations.
    CheckWalletCoinbaseMaturity(*m_node.chain, COINBASE_MATURITY_EXTENDED + 1);
}

static int64_t AddTx(ChainstateManager& chainman, CWallet& wallet, uint32_t lockTime, int64_t mockTime, int64_t blockTime)
{
    CMutableTransaction tx;
    CWalletTx::Confirmation confirm;
    tx.nLockTime = lockTime;
    SetMockTime(mockTime);
    CBlockIndex* block = nullptr;
    if (blockTime > 0) {
        LOCK(cs_main);
        auto inserted = chainman.BlockIndex().emplace(GetRandHash(), new CBlockIndex);
        assert(inserted.second);
        const uint256& hash = inserted.first->first;
        block = inserted.first->second;
        block->nTime = blockTime;
        block->phashBlock = &hash;
        confirm = {CWalletTx::Status::CONFIRMED, block->nHeight, hash, 0};
    }

    // If transaction is already in map, to avoid inconsistencies, unconfirmation
    // is needed before confirm again with different block.
    return wallet.AddToWallet(MakeTransactionRef(tx), boost::none, confirm, [&](CWalletTx& wtx, bool /* new_tx */) {
        wtx.setUnconfirmed();
        return true;
    })->nTimeSmart;
}

// Simple test to verify assignment of CWalletTx::nSmartTime value. Could be
// expanded to cover more corner cases of smart time logic.
BOOST_AUTO_TEST_CASE(ComputeTimeSmart)
{
    // New transaction should use clock time if lower than block time.
    BOOST_CHECK_EQUAL(AddTx(*m_node.chainman, m_wallet, 1, 100, 120), 100);

    // Test that updating existing transaction does not change smart time.
    BOOST_CHECK_EQUAL(AddTx(*m_node.chainman, m_wallet, 1, 200, 220), 100);

    // New transaction should use clock time if there's no block time.
    BOOST_CHECK_EQUAL(AddTx(*m_node.chainman, m_wallet, 2, 300, 0), 300);

    // New transaction should use block time if lower than clock time.
    BOOST_CHECK_EQUAL(AddTx(*m_node.chainman, m_wallet, 3, 420, 400), 400);

    // New transaction should use latest entry time if higher than
    // min(block time, clock time).
    BOOST_CHECK_EQUAL(AddTx(*m_node.chainman, m_wallet, 4, 500, 390), 400);

    // If there are future entries, new transaction should use time of the
    // newest entry that is no more than 300 seconds ahead of the clock time.
    BOOST_CHECK_EQUAL(AddTx(*m_node.chainman, m_wallet, 5, 50, 600), 300);

    // Reset mock time for other tests.
    SetMockTime(0);
}

BOOST_AUTO_TEST_CASE(LoadReceiveRequests)
{
    CTxDestination dest = PKHash();
    LOCK(m_wallet.cs_wallet);
    WalletBatch batch{m_wallet.GetDatabase()};
    m_wallet.AddDestData(batch, dest, "misc", "val_misc");
    m_wallet.AddDestData(batch, dest, "rr0", "val_rr0");
    m_wallet.AddDestData(batch, dest, "rr1", "val_rr1");

    auto values = m_wallet.GetDestValues("rr");
    BOOST_CHECK_EQUAL(values.size(), 2U);
    BOOST_CHECK_EQUAL(values[0], "val_rr0");
    BOOST_CHECK_EQUAL(values[1], "val_rr1");
}

// Test some watch-only LegacyScriptPubKeyMan methods by the procedure of loading (LoadWatchOnly),
// checking (HaveWatchOnly), getting (GetWatchPubKey) and removing (RemoveWatchOnly) a
// given PubKey, resp. its corresponding P2PK Script. Results of the the impact on
// the address -> PubKey map is dependent on whether the PubKey is a point on the curve
static void TestWatchOnlyPubKey(LegacyScriptPubKeyMan* spk_man, const CPubKey& add_pubkey)
{
    CScript p2pk = GetScriptForRawPubKey(add_pubkey);
    CKeyID add_address = add_pubkey.GetID();
    CPubKey found_pubkey;
    LOCK(spk_man->cs_KeyStore);

    // all Scripts (i.e. also all PubKeys) are added to the general watch-only set
    BOOST_CHECK(!spk_man->HaveWatchOnly(p2pk));
    spk_man->LoadWatchOnly(p2pk);
    BOOST_CHECK(spk_man->HaveWatchOnly(p2pk));

    // only PubKeys on the curve shall be added to the watch-only address -> PubKey map
    bool is_pubkey_fully_valid = add_pubkey.IsFullyValid();
    if (is_pubkey_fully_valid) {
        BOOST_CHECK(spk_man->GetWatchPubKey(add_address, found_pubkey));
        BOOST_CHECK(found_pubkey == add_pubkey);
    } else {
        BOOST_CHECK(!spk_man->GetWatchPubKey(add_address, found_pubkey));
        BOOST_CHECK(found_pubkey == CPubKey()); // passed key is unchanged
    }

    spk_man->RemoveWatchOnly(p2pk);
    BOOST_CHECK(!spk_man->HaveWatchOnly(p2pk));

    if (is_pubkey_fully_valid) {
        BOOST_CHECK(!spk_man->GetWatchPubKey(add_address, found_pubkey));
        BOOST_CHECK(found_pubkey == add_pubkey); // passed key is unchanged
    }
}

// Cryptographically invalidate a PubKey whilst keeping length and first byte
static void PollutePubKey(CPubKey& pubkey)
{
    std::vector<unsigned char> pubkey_raw(pubkey.begin(), pubkey.end());
    std::fill(pubkey_raw.begin()+1, pubkey_raw.end(), 0);
    pubkey = CPubKey(pubkey_raw);
    assert(!pubkey.IsFullyValid());
    assert(pubkey.IsValid());
}

// Test watch-only logic for PubKeys
BOOST_AUTO_TEST_CASE(WatchOnlyPubKeys)
{
    CKey key;
    CPubKey pubkey;
    LegacyScriptPubKeyMan* spk_man = m_wallet.GetOrCreateLegacyScriptPubKeyMan();

    BOOST_CHECK(!spk_man->HaveWatchOnly());

    // uncompressed valid PubKey
    key.MakeNewKey(false);
    pubkey = key.GetPubKey();
    assert(!pubkey.IsCompressed());
    TestWatchOnlyPubKey(spk_man, pubkey);

    // uncompressed cryptographically invalid PubKey
    PollutePubKey(pubkey);
    TestWatchOnlyPubKey(spk_man, pubkey);

    // compressed valid PubKey
    key.MakeNewKey(true);
    pubkey = key.GetPubKey();
    assert(pubkey.IsCompressed());
    TestWatchOnlyPubKey(spk_man, pubkey);

    // compressed cryptographically invalid PubKey
    PollutePubKey(pubkey);
    TestWatchOnlyPubKey(spk_man, pubkey);

    // invalid empty PubKey
    pubkey = CPubKey();
    TestWatchOnlyPubKey(spk_man, pubkey);
}

class ListCoinsTestingSetup : public TestChain100Setup
{
public:
    ListCoinsTestingSetup()
    {
        CreateAndProcessBlock({}, GetScriptForRawPubKey(coinbaseKey.GetPubKey()));
        wallet = MakeUnique<CWallet>(m_chain.get(), "", CreateMockWalletDatabase());
        {
            LOCK2(wallet->cs_wallet, ::cs_main);
            wallet->SetLastBlockProcessed(::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash());
        }
        bool firstRun;
        wallet->LoadWallet(firstRun);
        AddKey(*wallet, coinbaseKey);
        WalletRescanReserver reserver(*wallet);
        reserver.reserve();
        CWallet::ScanResult result = wallet->ScanForWalletTransactions(::ChainActive().Genesis()->GetBlockHash(), 0 /* start_height */, {} /* max_height */, reserver, false /* update */);
        BOOST_CHECK_EQUAL(result.status, CWallet::ScanResult::SUCCESS);
        BOOST_CHECK_EQUAL(result.last_scanned_block, ::ChainActive().Tip()->GetBlockHash());
        BOOST_CHECK_EQUAL(*result.last_scanned_height, ::ChainActive().Height());
        BOOST_CHECK(result.last_failed_block.IsNull());
    }

    ~ListCoinsTestingSetup()
    {
        wallet.reset();
    }

    CWalletTx& AddTx(CRecipient recipient)
    {
        CTransactionRef tx;
        CAmount fee;
        int changePos = -1;
        bilingual_str error;
        CCoinControl dummy;
        FeeCalculation fee_calc_out;
        {
            bool result = wallet->CreateTransaction({recipient}, tx, fee, changePos, error, dummy, fee_calc_out);
            BOOST_CHECK(error.translated == "");
            BOOST_CHECK(result);
            //BOOST_CHECK(wallet->CreateTransaction({recipient}, tx, fee, changePos, error, dummy, fee_calc_out));
        }
        wallet->CommitTransaction(tx, {}, {});
        CMutableTransaction blocktx;
        {
            LOCK(wallet->cs_wallet);
            blocktx = CMutableTransaction(*wallet->mapWallet.at(tx->GetHash()).tx);
        }
        CreateAndProcessBlock({CMutableTransaction(blocktx)}, GetScriptForRawPubKey(coinbaseKey.GetPubKey()));

        LOCK(wallet->cs_wallet);
        wallet->SetLastBlockProcessed(wallet->GetLastBlockHeight() + 1, ::ChainActive().Tip()->GetBlockHash());
        auto it = wallet->mapWallet.find(tx->GetHash());
        BOOST_CHECK(it != wallet->mapWallet.end());
        CWalletTx::Confirmation confirm(CWalletTx::Status::CONFIRMED, ::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash(), 1);
        it->second.m_confirm = confirm;
        return it->second;
    }

    std::unique_ptr<interfaces::Chain> m_chain = interfaces::MakeChain(m_node);
    std::unique_ptr<CWallet> wallet;
};

BOOST_FIXTURE_TEST_CASE(ListCoins, ListCoinsTestingSetup)
{
    std::string coinbaseAddress = coinbaseKey.GetPubKey().GetID().ToString();

    // Confirm ListCoins initially returns 1 coin grouped under coinbaseKey
    // address.
    std::map<CTxDestination, std::vector<COutputCoin>> list;
    {
        LOCK(wallet->cs_wallet);
        list = wallet->ListCoins();
    }
    BOOST_CHECK_EQUAL(list.size(), 1U);
    BOOST_CHECK_EQUAL(boost::get<PKHash>(list.begin()->first).ToString(), coinbaseAddress);
    BOOST_CHECK_EQUAL(list.begin()->second.size(), 1U);

    // Check initial balance from one mature coinbase transaction.
    BOOST_CHECK_EQUAL(50 * COIN, wallet->GetAvailableBalance());

    // Add a transaction creating a change address, and confirm ListCoins still
    // returns the coin associated with the change address underneath the
    // coinbaseKey pubkey, even though the change address has a different
    // pubkey.
    AddTx(CRecipient{GetScriptForRawPubKey({}), 1 * COIN, false /* subtract fee */});
    {
        LOCK(wallet->cs_wallet);
        list = wallet->ListCoins();
    }
    BOOST_CHECK_EQUAL(list.size(), 1U);
    BOOST_CHECK_EQUAL(boost::get<PKHash>(list.begin()->first).ToString(), coinbaseAddress);
    BOOST_CHECK_EQUAL(list.begin()->second.size(), 2U);

    // Lock both coins. Confirm number of available coins drops to 0.
    {
        LOCK(wallet->cs_wallet);
        std::vector<COutputCoin> available;
        wallet->AvailableCoins(available);
        BOOST_CHECK_EQUAL(available.size(), 2U);
    }
    for (const auto& group : list) {
        for (const auto& coin : group.second) {
            LOCK(wallet->cs_wallet);
            wallet->LockCoin(coin.GetIndex());
        }
    }
    {
        LOCK(wallet->cs_wallet);
        std::vector<COutputCoin> available;
        wallet->AvailableCoins(available);
        BOOST_CHECK_EQUAL(available.size(), 0U);
    }
    // Confirm ListCoins still returns same result as before, despite coins
    // being locked.
    {
        LOCK(wallet->cs_wallet);
        list = wallet->ListCoins();
    }
    BOOST_CHECK_EQUAL(list.size(), 1U);
    BOOST_CHECK_EQUAL(boost::get<PKHash>(list.begin()->first).ToString(), coinbaseAddress);
    BOOST_CHECK_EQUAL(list.begin()->second.size(), 2U);
}

BOOST_FIXTURE_TEST_CASE(wallet_disableprivkeys, TestChain100Setup)
{
    NodeContext node;
    auto chain = interfaces::MakeChain(node);
    std::shared_ptr<CWallet> wallet = std::make_shared<CWallet>(chain.get(), "", CreateDummyWalletDatabase());
    wallet->SetupLegacyScriptPubKeyMan();
    wallet->SetMinVersion(FEATURE_LATEST);
    wallet->SetWalletFlag(WALLET_FLAG_DISABLE_PRIVATE_KEYS);
    BOOST_CHECK(!wallet->TopUpKeyPool(1000));
    CTxDestination dest;
    std::string error;
    BOOST_CHECK(!wallet->GetNewDestination(OutputType::BECH32, "", dest, error));
}

// Explicit calculation which is used to test the wallet constant
// We get the same virtual size due to rounding(weight/4) for both use_max_sig values
static size_t CalculateNestedKeyhashInputSize(bool use_max_sig)
{
    // Generate ephemeral valid pubkey
    CKey key;
    key.MakeNewKey(true);
    CPubKey pubkey = key.GetPubKey();

    // Generate pubkey hash
    uint160 key_hash(Hash160(pubkey));

    // Create inner-script to enter into keystore. Key hash can't be 0...
    CScript inner_script = CScript() << OP_0 << std::vector<unsigned char>(key_hash.begin(), key_hash.end());

    // Create outer P2SH script for the output
    uint160 script_id(Hash160(inner_script));
    CScript script_pubkey = CScript() << OP_HASH160 << std::vector<unsigned char>(script_id.begin(), script_id.end()) << OP_EQUAL;

    // Add inner-script to key store and key to watchonly
    FillableSigningProvider keystore;
    keystore.AddCScript(inner_script);
    keystore.AddKeyPubKey(key, pubkey);

    // Fill in dummy signatures for fee calculation.
    SignatureData sig_data;

    if (!ProduceSignature(keystore, use_max_sig ? DUMMY_MAXIMUM_SIGNATURE_CREATOR : DUMMY_SIGNATURE_CREATOR, script_pubkey, sig_data)) {
        // We're hand-feeding it correct arguments; shouldn't happen
        assert(false);
    }

    CTxIn tx_in;
    UpdateInput(tx_in, sig_data);
    return (size_t)GetVirtualTransactionInputSize(tx_in);
}

BOOST_FIXTURE_TEST_CASE(dummy_input_size_test, TestChain100Setup)
{
    BOOST_CHECK_EQUAL(CalculateNestedKeyhashInputSize(false), DUMMY_NESTED_P2WPKH_INPUT_SIZE);
    BOOST_CHECK_EQUAL(CalculateNestedKeyhashInputSize(true), DUMMY_NESTED_P2WPKH_INPUT_SIZE);
}

bool malformed_descriptor(std::ios_base::failure e)
{
    std::string s(e.what());
    return s.find("Missing checksum") != std::string::npos;
}

BOOST_FIXTURE_TEST_CASE(wallet_descriptor_test, BasicTestingSetup)
{
    std::vector<unsigned char> malformed_record;
    CVectorWriter vw(0, 0, malformed_record, 0);
    vw << std::string("notadescriptor");
    vw << (uint64_t)0;
    vw << (int32_t)0;
    vw << (int32_t)0;
    vw << (int32_t)1;

    VectorReader vr(0, 0, malformed_record, 0);
    WalletDescriptor w_desc;
    BOOST_CHECK_EXCEPTION(vr >> w_desc, std::ios_base::failure, malformed_descriptor);
}

//! Test CWallet::Create() and its behavior handling potential race
//! conditions if it's called the same time an incoming transaction shows up in
//! the mempool or a new block.
//!
//! It isn't possible to verify there aren't race condition in every case, so
//! this test just checks two specific cases and ensures that timing of
//! notifications in these cases doesn't prevent the wallet from detecting
//! transactions.
//!
//! In the first case, block and mempool transactions are created before the
//! wallet is loaded, but notifications about these transactions are delayed
//! until after it is loaded. The notifications are superfluous in this case, so
//! the test verifies the transactions are detected before they arrive.
//!
//! In the second case, block and mempool transactions are created after the
//! wallet rescan and notifications are immediately synced, to verify the wallet
//! must already have a handler in place for them, and there's no gap after
//! rescanning where new transactions in new blocks could be lost.
BOOST_FIXTURE_TEST_CASE(CreateWallet, TestChain100Setup)
{
    // Create new wallet with known key and unload it.
    auto chain = interfaces::MakeChain(m_node);
    auto wallet = TestLoadWallet(*chain);
    CKey key;
    key.MakeNewKey(true);
    AddKey(*wallet, key);
    TestUnloadWallet(std::move(wallet));


    // Add log hook to detect AddToWallet events from rescans, blockConnected,
    // and transactionAddedToMempool notifications
    int addtx_count = 0;
    DebugLogHelper addtx_counter("[default wallet] AddToWallet", [&](const std::string* s) {
        if (s) ++addtx_count;
        return false;
    });


    bool rescan_completed = false;
    DebugLogHelper rescan_check("[default wallet] Rescan completed", [&](const std::string* s) {
        if (s) rescan_completed = true;
        return false;
    });


    // Block the queue to prevent the wallet receiving blockConnected and
    // transactionAddedToMempool notifications, and create block and mempool
    // transactions paying to the wallet
    std::promise<void> promise;
    CallFunctionInValidationInterfaceQueue([&promise] {
        promise.get_future().wait();
    });
    std::string error;
    m_coinbase_txns.push_back(CreateAndProcessBlock({}, GetScriptForRawPubKey(coinbaseKey.GetPubKey())).vtx[0]);
    auto block_tx = TestSimpleSpend(*m_coinbase_txns[0], 0, coinbaseKey, GetScriptForRawPubKey(key.GetPubKey()));
    m_coinbase_txns.push_back(CreateAndProcessBlock({block_tx}, GetScriptForRawPubKey(coinbaseKey.GetPubKey())).vtx[0]);
    auto mempool_tx = TestSimpleSpend(*m_coinbase_txns[1], 0, coinbaseKey, GetScriptForRawPubKey(key.GetPubKey()));
    BOOST_CHECK(chain->broadcastTransaction(MakeTransactionRef(mempool_tx), DEFAULT_TRANSACTION_MAXFEE, false, error));


    // Reload wallet and make sure new transactions are detected despite events
    // being blocked
    wallet = TestLoadWallet(*chain);
    BOOST_CHECK(rescan_completed);
    BOOST_CHECK_EQUAL(addtx_count, 2);
    {
        LOCK(wallet->cs_wallet);
        BOOST_CHECK_EQUAL(wallet->mapWallet.count(block_tx.GetHash()), 1U);
        BOOST_CHECK_EQUAL(wallet->mapWallet.count(mempool_tx.GetHash()), 1U);
    }


    // Unblock notification queue and make sure stale blockConnected and
    // transactionAddedToMempool events are processed
    promise.set_value();
    SyncWithValidationInterfaceQueue();
    BOOST_CHECK_EQUAL(addtx_count, 4);


    TestUnloadWallet(std::move(wallet));


    // Load wallet again, this time creating new block and mempool transactions
    // paying to the wallet as the wallet finishes loading and syncing the
    // queue so the events have to be handled immediately. Releasing the wallet
    // lock during the sync is a little artificial but is needed to avoid a
    // deadlock during the sync and simulates a new block notification happening
    // as soon as possible.
    addtx_count = 0;
    auto handler = HandleLoadWallet([&](std::unique_ptr<interfaces::Wallet> wallet) EXCLUSIVE_LOCKS_REQUIRED(wallet->wallet()->cs_wallet) {
            BOOST_CHECK(rescan_completed);
            m_coinbase_txns.push_back(CreateAndProcessBlock({}, GetScriptForRawPubKey(coinbaseKey.GetPubKey())).vtx[0]);
            block_tx = TestSimpleSpend(*m_coinbase_txns[2], 0, coinbaseKey, GetScriptForRawPubKey(key.GetPubKey()));
            m_coinbase_txns.push_back(CreateAndProcessBlock({block_tx}, GetScriptForRawPubKey(coinbaseKey.GetPubKey())).vtx[0]);
            mempool_tx = TestSimpleSpend(*m_coinbase_txns[3], 0, coinbaseKey, GetScriptForRawPubKey(key.GetPubKey()));
            BOOST_CHECK(chain->broadcastTransaction(MakeTransactionRef(mempool_tx), DEFAULT_TRANSACTION_MAXFEE, false, error));
            LEAVE_CRITICAL_SECTION(wallet->wallet()->cs_wallet);
            SyncWithValidationInterfaceQueue();
            ENTER_CRITICAL_SECTION(wallet->wallet()->cs_wallet);
        });
    wallet = TestLoadWallet(*chain);
    BOOST_CHECK_EQUAL(addtx_count, 4);
    {
        LOCK(wallet->cs_wallet);
        BOOST_CHECK_EQUAL(wallet->mapWallet.count(block_tx.GetHash()), 1U);
        BOOST_CHECK_EQUAL(wallet->mapWallet.count(mempool_tx.GetHash()), 1U);
    }


    TestUnloadWallet(std::move(wallet));
}

BOOST_FIXTURE_TEST_CASE(ZapSelectTx, TestChain100Setup)
{
    auto chain = interfaces::MakeChain(m_node);
    auto wallet = TestLoadWallet(*chain);
    CKey key;
    key.MakeNewKey(true);
    AddKey(*wallet, key);

    std::string error;
    m_coinbase_txns.push_back(CreateAndProcessBlock({}, GetScriptForRawPubKey(coinbaseKey.GetPubKey())).vtx[0]);
    auto block_tx = TestSimpleSpend(*m_coinbase_txns[0], 0, coinbaseKey, GetScriptForRawPubKey(key.GetPubKey()));
    CreateAndProcessBlock({block_tx}, GetScriptForRawPubKey(coinbaseKey.GetPubKey()));

    SyncWithValidationInterfaceQueue();

    {
        auto block_hash = block_tx.GetHash();
        auto prev_hash = m_coinbase_txns[0]->GetHash();

        LOCK(wallet->cs_wallet);
        BOOST_CHECK(wallet->HasWalletSpend(prev_hash));
        BOOST_CHECK_EQUAL(wallet->mapWallet.count(block_hash), 1u);

        std::vector<uint256> vHashIn{ block_hash }, vHashOut;
        BOOST_CHECK_EQUAL(wallet->ZapSelectTx(vHashIn, vHashOut), DBErrors::LOAD_OK);

        BOOST_CHECK(!wallet->HasWalletSpend(prev_hash));
        BOOST_CHECK_EQUAL(wallet->mapWallet.count(block_hash), 0u);
    }

    TestUnloadWallet(std::move(wallet));
}

// The record of an MWEB spend with a hash of its own, stored under another key (here the key of a transaction
// record), is refused when the wallet is loaded, and the transaction record under that key is kept.
// removeprunedfunds of that key then finds the key once for each record and erases both.
BOOST_AUTO_TEST_CASE(MWEBSpendRecordUnderOtherKey)
{
    CWallet wallet(m_chain.get(), "", CreateMockWalletDatabase());

    CMutableTransaction mtx;
    mtx.vin.emplace_back(COutPoint(uint256::ONE, 0));
    mtx.vout.emplace_back(COIN, CScript() << OP_TRUE);
    CWalletTx tx_entry(&wallet, MakeTransactionRef(mtx));
    tx_entry.nOrderPos = 0;
    const uint256 key = tx_entry.GetHash();

    const mw::Hash spent_id{std::vector<uint8_t>(32, 0x5a)};
    CWalletTx spend_entry(&wallet, MakeTransactionRef(), MWEB::WalletTxInfo::SpendWithOwnHash(spent_id));
    spend_entry.nOrderPos = 1;
    const uint256 own_hash = spend_entry.GetHash();
    BOOST_REQUIRE(own_hash != key);

    BOOST_REQUIRE(WalletBatch(wallet.GetDatabase()).WriteTx(tx_entry));
    BOOST_REQUIRE(wallet.GetDatabase().MakeBatch()->Write(std::make_pair(std::string("mweb_spend"), key), spend_entry));

    bool first_run;
    BOOST_CHECK(wallet.LoadWallet(first_run) == DBErrors::NONCRITICAL_ERROR);
    {
        LOCK(wallet.cs_wallet);
        BOOST_CHECK_EQUAL(wallet.mapWallet.count(key), 1U);
        BOOST_CHECK_EQUAL(wallet.mapWallet.count(own_hash), 0U);
        BOOST_CHECK(!wallet.IsSpent(spent_id));
    }
    {
        std::unique_ptr<DatabaseBatch> batch = wallet.GetDatabase().MakeBatch();
        BOOST_CHECK(batch->Exists(std::make_pair(std::string("tx"), key)));
        BOOST_CHECK(batch->Exists(std::make_pair(std::string("mweb_spend"), key)));
        BOOST_CHECK(!batch->Exists(std::make_pair(std::string("mweb_spend"), own_hash)));
    }

    {
        LOCK(wallet.cs_wallet);
        std::vector<uint256> hashes_in{key}, hashes_out;
        BOOST_CHECK(wallet.ZapSelectTx(hashes_in, hashes_out) == DBErrors::LOAD_OK);
        BOOST_CHECK_EQUAL(hashes_out.size(), 2U);
        BOOST_CHECK_EQUAL(wallet.mapWallet.count(key), 0U);
    }
    std::unique_ptr<DatabaseBatch> batch = wallet.GetDatabase().MakeBatch();
    BOOST_CHECK(!batch->Exists(std::make_pair(std::string("tx"), key)));
    BOOST_CHECK(!batch->Exists(std::make_pair(std::string("mweb_spend"), key)));
}

// The hash of a spend entry with a hash of its own is the key of its record in the wallet file, and the wallet
// computes it again when it loads the record, so it must never change.
BOOST_AUTO_TEST_CASE(MWEBSpendOwnHashValue)
{
    const mw::Hash spent_id{std::vector<uint8_t>(32, 0x5a)};
    const MWEB::WalletTxInfo spend = MWEB::WalletTxInfo::SpendWithOwnHash(spent_id);
    BOOST_CHECK(spend.HasOwnSpendHash());
    BOOST_CHECK_EQUAL(spend.hash, uint256S("9f3fa711160d173166247c10d32b43d92b88429374eb6285553bd8ddeea6b5ec"));
    BOOST_CHECK(!MWEB::WalletTxInfo(spent_id).HasOwnSpendHash());
}

// A block on top of the genesis block whose MWEB data is @p mweb_tx, ending with its HogEx transaction. The wallet does
// not validate blocks, so only the parts that it reads are meaningful; @p time makes the hashes of two blocks differ.
static CBlock MWEBBlock(const mw::Transaction::CPtr& mweb_tx, uint32_t time)
{
    const uint256 genesis_hash = WITH_LOCK(::cs_main, return ::ChainActive().Genesis()->GetBlockHash());
    CBlock block;
    block.hashPrevBlock = genesis_hash;
    block.nTime = time;
    CMutableTransaction hogex;
    hogex.m_hogEx = true;
    hogex.vin.emplace_back(COutPoint{genesis_hash, 1000});
    hogex.vout.emplace_back(0, CScript() << OP_TRUE);
    block.vtx.push_back(MakeTransactionRef(hogex));
    auto header = std::make_shared<mw::Header>(1, mw::Hash(), mw::Hash(), mw::Hash(),
        mweb_tx->GetKernelOffset(), mweb_tx->GetStealthOffset(), 0, 0);
    block.mweb_block = MWEB::Block{std::make_shared<mw::Block>(header, mweb_tx->GetBody())};
    return block;
}

// The wallet's MWEB coin, as the wallet keeps it once it has found the coin with its keychain.
static void SaveMWEBCoin(CWallet& wallet, const test::TxOutput& output)
{
    mw::Coin coin;
    coin.address_index = 1;
    coin.amount = output.GetAmount();
    coin.output_id = output.GetOutputID();
    wallet.GetMWWallet()->SaveToWallet({coin});
}

// For a block that spends one of the wallet's MWEB coins, the wallet confirms the wallet transaction that the block
// holds, else the record of the spend by a transaction that the wallet does not have, which it reuses where it has one
// already, and never a wallet transaction that spends the coin but is not in the block: that one is conflicted, also
// where an earlier version marked it as confirmed. The entries are added in the order in which the first spend of the
// coin is the wrong choice at every step.
BOOST_AUTO_TEST_CASE(MWEBSpendInBlock)
{
    CWallet wallet(m_chain.get(), "", CreateMockWalletDatabase());
    const test::Tx funding = test::Tx::CreatePegIn(10'000);
    const test::TxOutput& coin = funding.GetOutputs().front();
    const mw::Hash spent_id = coin.GetOutputID();
    const auto spend_of_coin = [&coin](CAmount fee) {
        return test::TxBuilder().AddInput(coin).AddOutput(10'000 - fee).AddPlainKernel(fee).Build().GetTransaction();
    };
    const auto mweb_only = [](const mw::Transaction::CPtr& mweb_tx) {
        CMutableTransaction mtx;
        mtx.mweb_tx = MWEB::Tx{mweb_tx};
        return MakeTransactionRef(std::move(mtx));
    };
    const uint256 genesis_hash = WITH_LOCK(::cs_main, return ::ChainActive().Genesis()->GetBlockHash());
    const CWalletTx::Confirmation unconfirmed;
    // An earlier version's rescan could leave a transaction that is not in the block marked as confirmed.
    const CWalletTx::Confirmation confirmed_by_mistake{CWalletTx::Status::CONFIRMED, 1, uint256S("01"), 0};

    LOCK(wallet.cs_wallet);
    wallet.SetLastBlockProcessed(0, genesis_hash);
    SaveMWEBCoin(wallet, coin);
    const CWalletTx* not_in_block = wallet.AddToWallet(mweb_only(spend_of_coin(1'000)), boost::none, confirmed_by_mistake);
    BOOST_REQUIRE(not_in_block != nullptr);
    const CWalletTx* record = wallet.AddToWallet(MakeTransactionRef(), MWEB::WalletTxInfo::SpendWithOwnHash(spent_id), unconfirmed);
    BOOST_REQUIRE(record != nullptr);
    const mw::Transaction::CPtr in_block_body = spend_of_coin(2'000);
    const CWalletTx* in_block = wallet.AddToWallet(mweb_only(in_block_body), boost::none, unconfirmed);
    BOOST_REQUIRE(in_block != nullptr);
    const size_t entries = wallet.mapWallet.size();

    // A block that holds the wallet's transaction confirms it, and adds no record.
    const CBlock block = MWEBBlock(in_block_body, 1);
    wallet.blockConnected(block, 1);
    BOOST_CHECK(in_block->isConfirmed());
    BOOST_CHECK_EQUAL(in_block->m_confirm.hashBlock, block.GetHash());
    BOOST_CHECK(not_in_block->isConflicted());
    BOOST_CHECK(!record->isConfirmed());
    BOOST_CHECK_EQUAL(wallet.mapWallet.size(), entries);
    BOOST_CHECK(wallet.IsSpent(spent_id));

    // That block is replaced by one with a spend that the wallet does not have: the record that the wallet has is
    // confirmed, no second one is added, and both wallet transactions are conflicted.
    wallet.blockDisconnected(block, 1);
    BOOST_CHECK(!in_block->isConfirmed() && !in_block->isConflicted());
    BOOST_CHECK(!not_in_block->isConfirmed() && !not_in_block->isConflicted());
    BOOST_CHECK(!record->isConfirmed() && !record->isConflicted());
    const CBlock other_block = MWEBBlock(spend_of_coin(3'000), 2);
    wallet.blockConnected(other_block, 1);
    BOOST_CHECK(record->isConfirmed());
    BOOST_CHECK_EQUAL(record->m_confirm.hashBlock, other_block.GetHash());
    BOOST_CHECK(in_block->isConflicted());
    BOOST_CHECK(not_in_block->isConflicted());
    BOOST_CHECK_EQUAL(wallet.mapWallet.size(), entries);
    BOOST_CHECK(wallet.IsSpent(spent_id));
}

// A wallet restored from its seed knows its MWEB coins from blocks only: it keeps each under the coin's output ID. The
// spend of such a coin by a transaction that the wallet does not have is recorded under a hash of its own, in a record
// of its own type in the wallet file, so that it does not fall onto the coin's entry, and the coin is spent. When the
// block is disconnected, the record is erased from memory and from the file, and the coin is unspent again.
BOOST_AUTO_TEST_CASE(MWEBSpendOfCoinKnownFromBlock)
{
    CWallet wallet(m_chain.get(), "", CreateMockWalletDatabase());
    const test::Tx funding = test::Tx::CreatePegIn(10'000);
    const test::TxOutput& coin = funding.GetOutputs().front();
    const mw::Hash output_id = coin.GetOutputID();
    const uint256 genesis_hash = WITH_LOCK(::cs_main, return ::ChainActive().Genesis()->GetBlockHash());
    const CWalletTx::Confirmation in_genesis{CWalletTx::Status::CONFIRMED, 0, genesis_hash, 0};

    LOCK(wallet.cs_wallet);
    wallet.SetLastBlockProcessed(0, genesis_hash);
    SaveMWEBCoin(wallet, coin);
    mw::Coin found;
    BOOST_REQUIRE(wallet.GetCoin(output_id, found));
    const CWalletTx* entry = wallet.AddToWallet(MakeTransactionRef(), MWEB::WalletTxInfo(found), in_genesis);
    BOOST_REQUIRE(entry != nullptr);
    BOOST_CHECK_EQUAL(wallet.GetBalance().m_mine_trusted, 10'000);

    const CBlock block = MWEBBlock(test::TxBuilder().AddInput(coin).AddOutput(9'000).AddPlainKernel(1'000).Build().GetTransaction(), 1);
    wallet.blockConnected(block, 1);
    const uint256 record_hash = MWEB::WalletTxInfo::SpendWithOwnHash(output_id).GetHash();
    BOOST_REQUIRE_EQUAL(wallet.mapWallet.count(record_hash), 1U);
    BOOST_CHECK(wallet.mapWallet.at(record_hash).isConfirmed());
    BOOST_CHECK(wallet.IsSpent(output_id));
    BOOST_CHECK(entry->isConfirmed());
    BOOST_CHECK_EQUAL(entry->m_confirm.hashBlock, genesis_hash);
    BOOST_CHECK_EQUAL(wallet.GetBalance().m_mine_trusted, 0);
    BOOST_CHECK(wallet.GetDatabase().MakeBatch()->Exists(std::make_pair(std::string("mweb_spend"), record_hash)));

    wallet.blockDisconnected(block, 1);
    BOOST_CHECK_EQUAL(wallet.mapWallet.count(record_hash), 0U);
    BOOST_CHECK(!wallet.IsSpent(output_id));
    BOOST_CHECK_EQUAL(wallet.GetBalance().m_mine_trusted, 10'000);
    BOOST_CHECK(!wallet.GetDatabase().MakeBatch()->Exists(std::make_pair(std::string("mweb_spend"), record_hash)));
}

// A wallet that sees one of its MWEB coins for the first time in the block that also spends it, as a wallet restored
// from its seed can while its node catches up, finds the coin with its keychain among the block's outputs and then
// the spend among the block's inputs: the coin ends as spent.
BOOST_AUTO_TEST_CASE(MWEBCoinCreatedAndSpentInOneBlock)
{
    CWallet wallet(m_chain.get(), "", CreateMockWalletDatabase());
    const uint256 genesis_hash = WITH_LOCK(::cs_main, return ::ChainActive().Genesis()->GetBlockHash());
    LOCK(wallet.cs_wallet);
    wallet.SetMinVersion(WalletFeature::FEATURE_HD_SPLIT);
    wallet.SetLastBlockProcessed(0, genesis_hash);
    LegacyScriptPubKeyMan& keyman = *wallet.GetOrCreateLegacyScriptPubKeyMan();
    keyman.SetHDSeed(keyman.GenerateNewSeed());
    keyman.TopUp();
    const mw::Keychain::Ptr keychain = keyman.GetMWEBKeychain();
    BOOST_REQUIRE(keychain != nullptr);

    const test::Tx funding = test::TxBuilder()
        .AddPeginKernel(10'000)
        .AddOutput(10'000, SecretKey::Random(), keychain->GetStealthAddress(2))
        .Build();
    const test::TxOutput& coin = funding.GetOutputs().front();
    const mw::Hash output_id = coin.GetOutputID();
    const test::Tx spend = test::TxBuilder().AddInput(coin).AddOutput(9'000).AddPlainKernel(1'000).Build();
    mw::Coin found;
    BOOST_REQUIRE(!wallet.GetCoin(output_id, found));

    // One block holds the transaction that creates the coin and the one that spends it.
    std::vector<Output> outputs = funding.GetTransaction()->GetOutputs();
    for (const Output& output : spend.GetTransaction()->GetOutputs()) outputs.push_back(output);
    std::vector<Kernel> kernels = funding.GetTransaction()->GetKernels();
    for (const Kernel& kernel : spend.GetTransaction()->GetKernels()) kernels.push_back(kernel);
    const mw::Transaction::CPtr both = mw::Transaction::Create(
        funding.GetKernelOffset(), funding.GetTransaction()->GetStealthOffset(),
        spend.GetTransaction()->GetInputs(), outputs, kernels);
    wallet.blockConnected(MWEBBlock(both, 1), 1);

    BOOST_REQUIRE(wallet.GetCoin(output_id, found));
    BOOST_REQUIRE(wallet.FindWalletTx(output_id) != nullptr);
    BOOST_CHECK(wallet.FindWalletTx(output_id)->isConfirmed());
    BOOST_CHECK(wallet.IsSpent(output_id));
    BOOST_CHECK_EQUAL(wallet.GetBalance().m_mine_trusted, 0);
}

// The record of a spend of an MWEB coin by a transaction that the wallet does not have counts as a spend only while
// a block holds it. A transaction of the wallet that spends the coin counts while it is unconfirmed too.
BOOST_AUTO_TEST_CASE(MWEBSpendRecordCountsInBlockOnly)
{
    CWallet wallet(m_chain.get(), "", CreateMockWalletDatabase());
    const test::Tx funding = test::Tx::CreatePegIn(10'000);
    const mw::Hash spent_id = funding.GetOutputs().front().GetOutputID();
    CMutableTransaction spend;
    spend.mweb_tx = MWEB::Tx{test::TxBuilder()
        .AddInput(funding.GetOutputs().front())
        .AddOutput(9'000)
        .AddPlainKernel(1'000)
        .Build()
        .GetTransaction()};
    const CWalletTx::Confirmation unconfirmed;
    const CWalletTx::Confirmation confirmed{CWalletTx::Status::CONFIRMED, 1, uint256S("01"), 0};
    const CWalletTx::Confirmation conflicted{CWalletTx::Status::CONFLICTED, 1, uint256S("01"), 0};

    LOCK(wallet.cs_wallet);
    wallet.SetLastBlockProcessed(1, uint256S("01"));
    const auto record = [&](const CWalletTx::Confirmation& confirm) {
        BOOST_REQUIRE(wallet.AddToWallet(MakeTransactionRef(), MWEB::WalletTxInfo(spent_id), confirm) != nullptr);
    };
    record(confirmed);
    BOOST_CHECK(wallet.IsSpent(spent_id));
    record(unconfirmed);
    BOOST_CHECK(!wallet.IsSpent(spent_id));
    record(conflicted);
    BOOST_CHECK(!wallet.IsSpent(spent_id));

    BOOST_REQUIRE(wallet.AddToWallet(MakeTransactionRef(std::move(spend)), boost::none, unconfirmed) != nullptr);
    BOOST_CHECK(wallet.IsSpent(spent_id));
}

// An MWEB transaction that creates one coin (the first output of @p funding), and the entry that the wallet makes for
// that coin when it finds the coin in a block without the transaction.
static std::pair<CTransactionRef, MWEB::WalletTxInfo> MWEBTxAndCoinEntry(const test::Tx& funding = test::Tx::CreatePegIn(10'000))
{
    CMutableTransaction mtx;
    mtx.mweb_tx = MWEB::Tx{funding.GetTransaction()};
    mw::Coin coin;
    coin.address_index = 0;
    coin.amount = funding.GetOutputs().front().GetAmount();
    coin.output_id = funding.GetOutputs().front().GetOutputID();
    return {MakeTransactionRef(std::move(mtx)), MWEB::WalletTxInfo(coin)};
}

static bool HasTxRecord(CWallet& wallet, const uint256& hash)
{
    return wallet.GetDatabase().MakeBatch()->Exists(std::make_pair(std::string("tx"), hash));
}

// The transaction that creates a coin, once it is confirmed, takes the place of the entry for the coin, in memory
// and in the wallet file, and becomes the coin's origin. An entry for a spend of the coin under the coin's output ID
// stays.
BOOST_AUTO_TEST_CASE(MWEBCoinEntryReplacedByTx)
{
    CWallet wallet(m_chain.get(), "", CreateMockWalletDatabase());
    const auto tx_and_entry = MWEBTxAndCoinEntry();
    const mw::Hash output_id = *tx_and_entry.first->mweb_tx.GetOutputIDs().begin();
    const uint256 entry_hash = tx_and_entry.second.GetHash();
    const CWalletTx::Confirmation unconfirmed;
    const CWalletTx::Confirmation confirmed{CWalletTx::Status::CONFIRMED, 1, uint256S("01"), 0};
    const CWalletTx::Confirmation confirmed_elsewhere{CWalletTx::Status::CONFIRMED, 2, uint256S("02"), 0};

    LOCK(wallet.cs_wallet);
    BOOST_REQUIRE(wallet.AddToWallet(MakeTransactionRef(), tx_and_entry.second, unconfirmed) != nullptr);
    BOOST_REQUIRE(HasTxRecord(wallet, entry_hash));
    const CWalletTx* tx = wallet.AddToWallet(tx_and_entry.first, boost::none, confirmed);
    BOOST_REQUIRE(tx != nullptr);
    BOOST_CHECK_EQUAL(wallet.mapWallet.count(entry_hash), 0U);
    BOOST_CHECK_EQUAL(wallet.mapWallet.size(), 1U);
    // listtransactions and ComputeTimeSmart() walk wtxOrdered: it must not keep the erased entry.
    BOOST_CHECK_EQUAL(wallet.wtxOrdered.size(), 1U);
    BOOST_CHECK(!HasTxRecord(wallet, entry_hash));
    BOOST_CHECK(wallet.FindWalletTx(output_id) == tx);

    const CWalletTx* spend_entry = wallet.AddToWallet(MakeTransactionRef(), MWEB::WalletTxInfo(output_id), unconfirmed);
    BOOST_REQUIRE(spend_entry != nullptr);
    BOOST_REQUIRE(spend_entry->GetHash() == entry_hash);
    BOOST_REQUIRE(wallet.AddToWallet(tx_and_entry.first, boost::none, confirmed_elsewhere) == tx);
    BOOST_CHECK_EQUAL(wallet.mapWallet.count(entry_hash), 1U);
    BOOST_CHECK(HasTxRecord(wallet, entry_hash));
}

// The entry for a coin stays while the transaction that creates the coin is not confirmed, whether a block holds the
// coin (the entry is confirmed) or that block was disconnected (it is not). Both list the coin, and only one of them,
// the coin's credit owner, counts it: the entry while a block holds the coin. While neither is confirmed nor in the
// memory pool the coin counts in no balance, whichever of the two is its owner. The transaction replaces the entry
// once it is confirmed.
BOOST_AUTO_TEST_CASE(MWEBCoinEntryKeptUntilTxConfirmed)
{
    const auto tx_and_entry = MWEBTxAndCoinEntry();
    const mw::Hash output_id = *tx_and_entry.first->mweb_tx.GetOutputIDs().begin();
    const uint256 entry_hash = tx_and_entry.second.GetHash();
    const CWalletTx::Confirmation unconfirmed;
    const CWalletTx::Confirmation confirmed{CWalletTx::Status::CONFIRMED, 1, uint256S("01"), 0};

    for (const auto& entry_confirm : {confirmed, unconfirmed}) {
        CWallet wallet(m_chain.get(), "", CreateMockWalletDatabase());
        LOCK(wallet.cs_wallet);
        const CWalletTx* entry = wallet.AddToWallet(MakeTransactionRef(), tx_and_entry.second, entry_confirm);
        BOOST_REQUIRE(entry != nullptr);
        const CWalletTx* unconfirmed_tx = wallet.AddToWallet(tx_and_entry.first, boost::none, unconfirmed);
        BOOST_REQUIRE(unconfirmed_tx != nullptr);
        BOOST_CHECK_EQUAL(wallet.mapWallet.count(entry_hash), 1U);
        BOOST_CHECK(HasTxRecord(wallet, entry_hash));
        BOOST_CHECK(wallet.IsMWEBOutputCreditOwner(*entry, output_id) != wallet.IsMWEBOutputCreditOwner(*unconfirmed_tx, output_id));
        if (entry_confirm.status == CWalletTx::Status::CONFIRMED) {
            BOOST_CHECK(wallet.FindWalletTx(output_id) == entry);
        }

        const CWalletTx* tx = wallet.AddToWallet(tx_and_entry.first, boost::none, confirmed);
        BOOST_REQUIRE(tx != nullptr);
        BOOST_CHECK_EQUAL(wallet.mapWallet.count(entry_hash), 0U);
        BOOST_CHECK(!HasTxRecord(wallet, entry_hash));
        BOOST_CHECK(wallet.FindWalletTx(output_id) == tx);
    }
}

// Another transaction that creates the same output as a coin, which a memory pool can accept while a block holds the
// coin, does not take the place of the coin's entry while the coin's block is disconnected, nor when the block is back
// and that transaction is conflicted. The coin is counted once throughout: by one of the two while neither is
// confirmed, and by the entry once its block is back.
BOOST_AUTO_TEST_CASE(MWEBCoinEntryKeptBesideOtherTx)
{
    CWallet wallet(m_chain.get(), "", CreateMockWalletDatabase());
    const auto tx_and_entry = MWEBTxAndCoinEntry();
    const mw::Hash output_id = *tx_and_entry.first->mweb_tx.GetOutputIDs().begin();
    const uint256 entry_hash = tx_and_entry.second.GetHash();
    // The coin's output with the kernel of another transaction.
    const test::Tx other_pegin = test::Tx::CreatePegIn(10'000);
    CMutableTransaction other;
    other.mweb_tx = MWEB::Tx{mw::Transaction::Create(other_pegin.GetTransaction()->GetKernelOffset(),
        other_pegin.GetTransaction()->GetStealthOffset(), {}, tx_and_entry.first->mweb_tx.m_transaction->GetOutputs(),
        other_pegin.GetKernels())};
    const CTransactionRef other_tx = MakeTransactionRef(std::move(other));
    BOOST_REQUIRE(other_tx->GetHash() != tx_and_entry.first->GetHash());
    const CWalletTx::Confirmation unconfirmed;
    const CWalletTx::Confirmation confirmed{CWalletTx::Status::CONFIRMED, 1, uint256S("01"), 0};
    const CWalletTx::Confirmation conflicted{CWalletTx::Status::CONFLICTED, 2, uint256S("02"), 0};

    LOCK(wallet.cs_wallet);
    const CWalletTx* entry = wallet.AddToWallet(MakeTransactionRef(), tx_and_entry.second, unconfirmed);
    BOOST_REQUIRE(entry != nullptr);
    const CWalletTx* other_wtx = wallet.AddToWallet(other_tx, boost::none, unconfirmed);
    BOOST_REQUIRE(other_wtx != nullptr);
    BOOST_CHECK(HasTxRecord(wallet, entry_hash));
    BOOST_CHECK(wallet.IsMWEBOutputCreditOwner(*entry, output_id) != wallet.IsMWEBOutputCreditOwner(*other_wtx, output_id));

    BOOST_REQUIRE(wallet.AddToWallet(MakeTransactionRef(), tx_and_entry.second, confirmed) == entry);
    BOOST_REQUIRE(wallet.AddToWallet(other_tx, boost::none, conflicted) == other_wtx);
    BOOST_CHECK(HasTxRecord(wallet, entry_hash));
    BOOST_CHECK(wallet.FindWalletTx(output_id) == entry);
}

// removeprunedfunds of a coin's entry that stays beside the unconfirmed transaction that creates the coin makes that
// transaction the coin's origin.
BOOST_AUTO_TEST_CASE(MWEBCoinEntryRemovedBesideTx)
{
    CWallet wallet(m_chain.get(), "", CreateMockWalletDatabase());
    const auto tx_and_entry = MWEBTxAndCoinEntry();
    const mw::Hash output_id = *tx_and_entry.first->mweb_tx.GetOutputIDs().begin();
    const CWalletTx::Confirmation unconfirmed;
    const CWalletTx::Confirmation confirmed{CWalletTx::Status::CONFIRMED, 1, uint256S("01"), 0};

    LOCK(wallet.cs_wallet);
    const CWalletTx* entry = wallet.AddToWallet(MakeTransactionRef(), tx_and_entry.second, confirmed);
    BOOST_REQUIRE(entry != nullptr);
    const CWalletTx* tx = wallet.AddToWallet(tx_and_entry.first, boost::none, unconfirmed);
    BOOST_REQUIRE(tx != nullptr);
    BOOST_REQUIRE(wallet.FindWalletTx(output_id) == entry);
    std::vector<uint256> remove{tx_and_entry.second.GetHash()};
    std::vector<uint256> removed;
    BOOST_REQUIRE(wallet.ZapSelectTx(remove, removed) == DBErrors::LOAD_OK);
    BOOST_CHECK_EQUAL(wallet.mapWallet.size(), 1U);
    BOOST_CHECK(wallet.FindWalletTx(output_id) == tx);
}

// A payment of 9'000, with a fee of 1'000, from the first coin of @p funding.
static CTransactionRef MWEBPaymentFrom(const test::Tx& funding)
{
    CMutableTransaction payment;
    payment.mweb_tx = MWEB::Tx{test::TxBuilder()
        .AddInput(funding.GetOutputs().front())
        .AddOutput(9'000)
        .AddPlainKernel(1'000)
        .Build()
        .GetTransaction()};
    return MakeTransactionRef(std::move(payment));
}

// The entry for a coin and the unconfirmed transaction that creates the coin both list the coin, so neither keeps its
// amounts in its cache: the one of them that counts the coin (its credit owner) can change with the state of either,
// here when the transaction comes back through the memory pool. The coin is counted once. A payment from the coin takes
// the coin out of the balance at once, and abandoning the payment brings it back, also where the wallet learned the
// transaction by loading it. A payment from a coin that no other entry lists marks only that coin's entry.
BOOST_AUTO_TEST_CASE(MWEBCoinSpentBesideTx)
{
    const test::Tx funding = test::Tx::CreatePegIn(10'000);
    const auto tx_and_entry = MWEBTxAndCoinEntry(funding);
    const mw::Coin& coin = *tx_and_entry.second.received_coin;
    const CTransactionRef payment = MWEBPaymentFrom(funding);
    // Another coin of the wallet, confirmed: its cached balance shows whether every entry was marked dirty.
    const test::Tx other_funding = test::Tx::CreatePegIn(10'000);
    const auto other_tx_and_entry = MWEBTxAndCoinEntry(other_funding);
    const mw::Coin& other_coin = *other_tx_and_entry.second.received_coin;
    const uint256 genesis_hash = WITH_LOCK(::cs_main, return ::ChainActive().Genesis()->GetBlockHash());
    const CWalletTx::Confirmation unconfirmed;
    const CWalletTx::Confirmation confirmed{CWalletTx::Status::CONFIRMED, 0, genesis_hash, 0};

    for (const bool tx_known : {true, false}) {
        CWallet wallet(m_chain.get(), "", CreateMockWalletDatabase());
        LOCK(wallet.cs_wallet);
        wallet.SetLastBlockProcessed(0, genesis_hash);
        wallet.GetMWWallet()->LoadToWallet(coin);
        wallet.GetMWWallet()->LoadToWallet(other_coin);
        const CWalletTx* other = wallet.AddToWallet(MakeTransactionRef(), other_tx_and_entry.second, confirmed);
        BOOST_REQUIRE(other != nullptr);
        const CWalletTx* entry = wallet.AddToWallet(MakeTransactionRef(), tx_and_entry.second, unconfirmed);
        BOOST_REQUIRE(entry != nullptr);
        if (tx_known) {
            BOOST_REQUIRE(wallet.AddToWallet(tx_and_entry.first, boost::none, unconfirmed) != nullptr);
        } else {
            BOOST_REQUIRE(wallet.LoadToWallet(tx_and_entry.first->GetHash(), [&](CWalletTx& wtx, bool) {
                wtx.SetTx(tx_and_entry.first);
                return true;
            }));
        }
        const CWalletTx& tx = wallet.mapWallet.at(tx_and_entry.first->GetHash());
        BOOST_CHECK(wallet.HasContestedMWEBOutput(tx));
        BOOST_CHECK(wallet.HasContestedMWEBOutput(*entry));
        BOOST_CHECK(!wallet.HasContestedMWEBOutput(*other));
        // As after the transaction came back through the memory pool: the balance counts the coin through it, once.
        tx.fInMempool = true;
        BOOST_CHECK(wallet.FindWalletTx(coin.output_id) == &tx);
        const auto balance = [&] {
            const CWallet::Balance balance = wallet.GetBalance();
            return balance.m_mine_trusted + balance.m_mine_untrusted_pending;
        };
        BOOST_REQUIRE_EQUAL(balance(), other_coin.amount + coin.amount);
        BOOST_REQUIRE(!other->m_is_cache_empty);

        wallet.CommitTransaction(payment, {}, {});
        BOOST_CHECK(!other->m_is_cache_empty);
        BOOST_CHECK_EQUAL(balance(), other_coin.amount);
        BOOST_REQUIRE(wallet.AbandonTransaction(payment->GetHash()));
        BOOST_CHECK_EQUAL(balance(), other_coin.amount + coin.amount);

        wallet.CommitTransaction(MWEBPaymentFrom(other_funding), {}, {});
        BOOST_CHECK(other->m_is_cache_empty);
        BOOST_CHECK_EQUAL(balance(), coin.amount);
    }
}

// The transaction list of the GUI holds a record of each entry that it lists until it handles the notification that
// the wallet erased the entry, which is queued. Such a record keeps the entry's ID and time, and no longer reads the
// entry: it gives the ID and time of the entry that it was made for whatever the memory of that entry holds later,
// and a record whose entry the wallet erased finds no entry to read.
BOOST_AUTO_TEST_CASE(MWEBCoinEntryErasedWhileListed)
{
    CWallet wallet(m_chain.get(), "", CreateMockWalletDatabase());
    const auto tx_and_entry = MWEBTxAndCoinEntry();
    const uint256 entry_hash = tx_and_entry.second.GetHash();
    const uint256 genesis_hash = WITH_LOCK(::cs_main, return ::ChainActive().Genesis()->GetBlockHash());
    const CWalletTx::Confirmation unconfirmed;
    const CWalletTx::Confirmation confirmed{CWalletTx::Status::CONFIRMED, 0, genesis_hash, 0};

    LOCK(wallet.cs_wallet);
    // An entry of the test's own, whose memory then holds another entry, as the memory of an erased entry can.
    CWalletTx held(&wallet, MakeTransactionRef(), tx_and_entry.second);
    held.nTimeReceived = 1;
    const WalletTxRecord held_record(&wallet, &held);
    held.mweb_wtx_info = MWEBTxAndCoinEntry().second;
    held.nTimeReceived = 2;
    BOOST_REQUIRE(held.GetHash() != entry_hash);
    BOOST_CHECK(held_record.GetTxHash() == entry_hash);
    BOOST_CHECK_EQUAL(held_record.GetTxTime(), 1);

    wallet.SetLastBlockProcessed(0, genesis_hash);
    const CWalletTx* entry = wallet.AddToWallet(MakeTransactionRef(), tx_and_entry.second, unconfirmed);
    BOOST_REQUIRE(entry != nullptr);
    WalletTxRecord record(&wallet, entry);
    BOOST_REQUIRE(!record.GetTxString().empty());
    BOOST_REQUIRE(wallet.AddToWallet(tx_and_entry.first, boost::none, confirmed) != nullptr);
    BOOST_REQUIRE_EQUAL(wallet.mapWallet.count(entry_hash), 0U);
    BOOST_CHECK(!record.UpdateStatusIfNeeded(genesis_hash));
    BOOST_CHECK(record.GetTxString().empty());
}

// A wallet file that holds both the entry for a coin and the confirmed transaction that creates it, as earlier
// versions wrote it, keeps the transaction only once the wallet is loaded, also where another record does not load.
// Where the transaction's block is no longer in the chain, the transaction is unconfirmed once loaded, and the entry
// stays. Without a chain, as in the wallet tool, the file and the entries stay as they are.
BOOST_AUTO_TEST_CASE(MWEBCoinEntryRepairedOnLoad)
{
    const auto tx_and_entry = MWEBTxAndCoinEntry();
    const uint256 entry_hash = tx_and_entry.second.GetHash();
    const uint256 tx_hash = tx_and_entry.first->GetHash();
    const uint256 genesis_hash = WITH_LOCK(::cs_main, return ::ChainActive().Genesis()->GetBlockHash());
    const CWalletTx::Confirmation in_chain{CWalletTx::Status::CONFIRMED, 0, genesis_hash, 0};
    const CWalletTx::Confirmation out_of_chain{CWalletTx::Status::CONFIRMED, 1, uint256S("01"), 0};
    const auto write_both = [&](CWallet& wallet, const CWalletTx::Confirmation& tx_confirm, bool with_bad_record) {
        CWalletTx entry(&wallet, MakeTransactionRef(), tx_and_entry.second);
        entry.nOrderPos = 0;
        CWalletTx tx(&wallet, tx_and_entry.first);
        tx.m_confirm = tx_confirm;
        tx.nOrderPos = 1;
        BOOST_REQUIRE(WalletBatch(wallet.GetDatabase()).WriteTx(entry));
        BOOST_REQUIRE(WalletBatch(wallet.GetDatabase()).WriteTx(tx));
        if (with_bad_record) {
            // A spend entry with a hash of its own under another key is refused (see MWEBSpendRecordUnderOtherKey).
            CWalletTx spend(&wallet, MakeTransactionRef(), MWEB::WalletTxInfo::SpendWithOwnHash(mw::Hash{std::vector<uint8_t>(32, 0x5a)}));
            spend.nOrderPos = 2;
            BOOST_REQUIRE(wallet.GetDatabase().MakeBatch()->Write(std::make_pair(std::string("mweb_spend"), uint256::ONE), spend));
        }
    };
    bool first_run;

    for (const bool with_bad_record : {false, true}) {
        CWallet wallet(m_chain.get(), "", CreateMockWalletDatabase());
        write_both(wallet, in_chain, with_bad_record);
        BOOST_CHECK(wallet.LoadWallet(first_run) == (with_bad_record ? DBErrors::NONCRITICAL_ERROR : DBErrors::LOAD_OK));
        LOCK(wallet.cs_wallet);
        BOOST_CHECK_EQUAL(wallet.mapWallet.count(entry_hash), 0U);
        BOOST_CHECK_EQUAL(wallet.mapWallet.count(tx_hash), 1U);
        BOOST_CHECK_EQUAL(wallet.wtxOrdered.size(), 1U);
        BOOST_CHECK(!HasTxRecord(wallet, entry_hash));
        BOOST_CHECK(HasTxRecord(wallet, tx_hash));
    }

    {
        CWallet wallet(m_chain.get(), "", CreateMockWalletDatabase());
        write_both(wallet, out_of_chain, false);
        BOOST_CHECK(wallet.LoadWallet(first_run) == DBErrors::LOAD_OK);
        LOCK(wallet.cs_wallet);
        BOOST_REQUIRE_EQUAL(wallet.mapWallet.count(tx_hash), 1U);
        BOOST_CHECK(!wallet.mapWallet.at(tx_hash).isConfirmed());
        BOOST_CHECK_EQUAL(wallet.mapWallet.count(entry_hash), 1U);
        BOOST_CHECK(HasTxRecord(wallet, entry_hash));
    }

    CWallet tool_wallet(nullptr, "", CreateMockWalletDatabase());
    write_both(tool_wallet, in_chain, false);
    BOOST_CHECK(tool_wallet.LoadWallet(first_run) == DBErrors::LOAD_OK);
    LOCK(tool_wallet.cs_wallet);
    BOOST_CHECK_EQUAL(tool_wallet.mapWallet.count(entry_hash), 1U);
    BOOST_CHECK(HasTxRecord(tool_wallet, entry_hash));
}

BOOST_AUTO_TEST_SUITE_END()
