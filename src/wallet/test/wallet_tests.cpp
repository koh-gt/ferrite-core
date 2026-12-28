// Copyright (c) 2012-2020 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <wallet/wallet.h>

#include <algorithm>
#include <future>
#include <memory>
#include <new>
#include <stdint.h>
#include <vector>

#include <chainparams.h>
#include <consensus/consensus.h>
#include <core_io.h>
#include <interfaces/chain.h>
#include <interfaces/wallet.h>
#include <mw/consensus/Aggregation.h>
#include <mw/models/block/Block.h>
#include <mw/models/block/Header.h>
#include <node/context.h>
#include <key_io.h>
#include <merkleblock.h>
#include <policy/policy.h>
#include <rpc/server.h>
#include <script/descriptor.h>
#include <test/util/logging.h>
#include <test/util/setup_common.h>
#include <test_framework/TxBuilder.h>
#include <util/bip32.h>
#include <util/ref.h>
#include <util/translation.h>
#include <validation.h>
#include <validationinterface.h>
#include <wallet/coincontrol.h>
#include <wallet/rpcwallet.h>
#include <wallet/test/wallet_test_fixture.h>
#include <wallet/txlist.h>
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
        {
            LOCK(wallet->cs_wallet);
            wallet->SetupLegacyScriptPubKeyMan();
            wallet->SetLastBlockProcessed(::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash());
        }

        util::Ref context;
        JSONRPCRequest request(context);
        request.params.setArray();
        request.params.push_back(backup_file);
        AddWallet(wallet);
        // The RPC waits for the wallet to catch up with the chain, so it is called as the RPC server calls it:
        // without the wallet's lock.
        ::importwallet().HandleRequest(request);
        RemoveWallet(wallet, nullopt);

        LOCK(wallet->cs_wallet);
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

/** A wallet as it is between its load on a chain without a tip (the first start of a data directory, a start with
 *  -reindex) and the arrival of its first block: it has no last block, and its transactions are unconfirmed, as
 *  LoadToWallet() makes every transaction whose block is not in the active chain. The wallet holds a coinbase and a
 *  payment that spends it; both pay a key of the wallet. */
struct WalletBeforeFirstBlock {
    std::shared_ptr<CWallet> wallet;
    std::unique_ptr<interfaces::Wallet> wallet_interface;
    uint256 coinbase_hash;
    uint256 payment_hash;

    explicit WalletBeforeFirstBlock(interfaces::Chain& chain)
        : wallet(std::make_shared<CWallet>(&chain, "", CreateMockWalletDatabase())),
          wallet_interface(interfaces::MakeWallet(wallet))
    {
        CKey key;
        key.MakeNewKey(true);
        const CScript own_script = GetScriptForRawPubKey(key.GetPubKey());
        {
            auto spk_man = wallet->GetOrCreateLegacyScriptPubKeyMan();
            LOCK2(wallet->cs_wallet, spk_man->cs_KeyStore);
            BOOST_REQUIRE(spk_man->AddKeyPubKey(key, key.GetPubKey()));
        }

        CMutableTransaction coinbase;
        coinbase.vin.resize(1);
        coinbase.vout.emplace_back(50 * COIN, own_script);
        BOOST_REQUIRE(CTransaction(coinbase).IsCoinBase());
        coinbase_hash = coinbase.GetHash();
        CMutableTransaction payment;
        payment.vin.emplace_back(COutPoint(coinbase_hash, 0));
        payment.vout.emplace_back(40 * COIN, own_script);
        payment.vout.emplace_back(9 * COIN, CScript() << OP_TRUE);
        payment_hash = payment.GetHash();

        // The wallet file says that both are in a block, which the node does not have in its chain.
        LOCK(wallet->cs_wallet);
        for (const CMutableTransaction& tx : {coinbase, payment}) {
            BOOST_REQUIRE(wallet->LoadToWallet(tx.GetHash(), [&](CWalletTx& wtx, bool) {
                wtx.SetTx(MakeTransactionRef(tx));
                wtx.m_confirm = {CWalletTx::Status::CONFIRMED, 7, uint256S("07"), 0};
                return true;
            }));
            BOOST_REQUIRE(wallet->mapWallet.at(tx.GetHash()).isUnconfirmed());
        }
        BOOST_REQUIRE(!wallet->HasLastBlock());
    }
};

/** Depth, maturity, balances, coins and the transaction list of a wallet that has not been given a block yet: every
 *  one of them answers, nothing is in a block, and the coinbase counts as created in the first block, which the
 *  wallet still awaits. With the first block the answers are those of a wallet that has a block. */
static void CheckCoinbaseBeforeFirstBlock(interfaces::Chain& chain, int maturity_confirmations)
{
    WalletBeforeFirstBlock before(chain);
    CWallet& wallet = *before.wallet;
    const uint256 genesis = Params().GenesisBlock().GetHash();
    {
        LOCK(wallet.cs_wallet);
        const CWalletTx& coinbase = wallet.mapWallet.at(before.coinbase_hash);
        const CWalletTx& payment = wallet.mapWallet.at(before.payment_hash);
        BOOST_CHECK_EQUAL(coinbase.GetDepthInMainChain(), 0);
        BOOST_CHECK(!coinbase.IsInMainChain());
        BOOST_CHECK_EQUAL(coinbase.GetCoinbaseMaturityConfirmations(), maturity_confirmations);
        BOOST_CHECK_EQUAL(coinbase.GetBlocksToMaturity(), maturity_confirmations);
        BOOST_CHECK(coinbase.IsImmature());
        BOOST_CHECK(!coinbase.IsTrusted());
        BOOST_CHECK_EQUAL(coinbase.GetCredit(ISMINE_ALL), 0);
        BOOST_CHECK_EQUAL(coinbase.GetAvailableCredit(), 0);
        // The immature balance counts the coinbases of the chain only.
        BOOST_CHECK_EQUAL(coinbase.GetImmatureCredit(), 0);
        BOOST_CHECK_EQUAL(payment.GetDepthInMainChain(), 0);
        BOOST_CHECK_EQUAL(payment.GetBlocksToMaturity(), 0);
        BOOST_CHECK(!payment.IsTrusted());

        std::vector<COutputCoin> coins;
        wallet.AvailableCoins(coins, /* fOnlySafe */ false);
        BOOST_CHECK(coins.empty());
        BOOST_CHECK(wallet.ListCoins().empty());
        BOOST_CHECK_EQUAL(TxList(wallet).ListAll(ISMINE_ALL).size(), 2U);
    }
    const CWallet::Balance balance = wallet.GetBalance();
    BOOST_CHECK_EQUAL(balance.m_mine_trusted, 0);
    BOOST_CHECK_EQUAL(balance.m_mine_untrusted_pending, 0);
    BOOST_CHECK_EQUAL(balance.m_mine_immature, 0);
    BOOST_CHECK_EQUAL(wallet.GetAvailableBalance(), 0);
    // What the GUI reads when it opens the wallet.
    BOOST_CHECK_EQUAL(before.wallet_interface->getWalletTxs().size(), 2U);
    BOOST_CHECK_EQUAL(before.wallet_interface->getWalletTx(before.coinbase_hash).size(), 1U);
    const interfaces::WalletBalances gui_balances = before.wallet_interface->getBalances();
    BOOST_CHECK_EQUAL(gui_balances.balance, 0);
    BOOST_CHECK_EQUAL(gui_balances.unconfirmed_balance, 0);
    BOOST_CHECK_EQUAL(gui_balances.immature_balance, 0);
    BOOST_CHECK(before.wallet_interface->listCoins().empty());

    // The first block, the genesis block, reaches the wallet. A coinbase outside the chain now counts as created
    // in the block after it, and one in the genesis block has one confirmation.
    LOCK(wallet.cs_wallet);
    CWalletTx& coinbase = wallet.mapWallet.at(before.coinbase_hash);
    wallet.SetLastBlockProcessed(0, genesis);
    BOOST_CHECK(wallet.HasLastBlock());
    BOOST_CHECK_EQUAL(coinbase.GetDepthInMainChain(), 0);
    BOOST_CHECK_EQUAL(coinbase.GetBlocksToMaturity(), maturity_confirmations);
    coinbase.m_confirm = {CWalletTx::Status::CONFIRMED, 0, genesis, 0};
    BOOST_CHECK_EQUAL(coinbase.GetDepthInMainChain(), 1);
    BOOST_CHECK_EQUAL(coinbase.GetBlocksToMaturity(), maturity_confirmations - 1);
}

BOOST_FIXTURE_TEST_CASE(coinbase_before_first_block_without_rule, RegTestingSetup)
{
    CheckCoinbaseBeforeFirstBlock(*m_node.chain, COINBASE_MATURITY + 1);
}

BOOST_FIXTURE_TEST_CASE(coinbase_before_first_block_with_rule, CoinbaseMaturityTestingSetup)
{
    // The deployment applies from height 0, the height of the first block.
    CheckCoinbaseBeforeFirstBlock(*m_node.chain, COINBASE_MATURITY_EXTENDED + 1);
}

/** A transaction that is marked as confirmed or as conflicted in a wallet that has no block. Loading on a chain
 *  leaves no such transaction; a wallet without a chain, as the wallet tool makes, keeps the marks of its file. Such
 *  a transaction is in no block of a chain that the wallet knows, and in conflict with none, until the wallet has a
 *  block. */
BOOST_FIXTURE_TEST_CASE(marked_transactions_before_first_block, RegTestingSetup)
{
    WalletBeforeFirstBlock before(*m_node.chain);
    CWallet& wallet = *before.wallet;
    const uint256 genesis = Params().GenesisBlock().GetHash();
    LOCK(wallet.cs_wallet);
    CWalletTx& coinbase = wallet.mapWallet.at(before.coinbase_hash);
    CWalletTx& payment = wallet.mapWallet.at(before.payment_hash);
    coinbase.m_confirm = {CWalletTx::Status::CONFIRMED, 0, genesis, 0};
    BOOST_CHECK_EQUAL(coinbase.GetDepthInMainChain(), 0);
    BOOST_CHECK_EQUAL(coinbase.GetBlocksToMaturity(), COINBASE_MATURITY + 1);
    payment.m_confirm = {CWalletTx::Status::CONFLICTED, 0, genesis, 0};
    BOOST_CHECK_EQUAL(payment.GetDepthInMainChain(), 0);

    wallet.SetLastBlockProcessed(0, genesis);
    BOOST_CHECK_EQUAL(coinbase.GetDepthInMainChain(), 1);
    BOOST_CHECK_EQUAL(coinbase.GetBlocksToMaturity(), COINBASE_MATURITY);
    BOOST_CHECK_EQUAL(payment.GetDepthInMainChain(), -1);
}

/** The status of each listed transaction, which the GUI asks for as soon as the node's start-up has finished. That
 *  can be before the wallet has been given a block: the status then says what the wallet knows, and it is worked out
 *  again at the next call, by which time the wallet may have its block. */
BOOST_FIXTURE_TEST_CASE(transaction_status_before_first_block, RegTestingSetup)
{
    WalletBeforeFirstBlock before(*m_node.chain);
    // The node's tip, which the GUI gives when it asks for a status.
    const uint256 genesis = Params().GenesisBlock().GetHash();

    std::vector<WalletTxRecord> records = before.wallet_interface->getWalletTxs();
    BOOST_REQUIRE_EQUAL(records.size(), 2U);
    for (WalletTxRecord& record : records) {
        const bool is_coinbase = record.GetTxHash() == before.coinbase_hash;
        BOOST_CHECK(record.UpdateStatusIfNeeded(genesis));
        BOOST_CHECK_EQUAL(record.status.depth, 0);
        BOOST_CHECK(!record.status.countsForBalance);
        // Coins that were generated in a block the wallet does not know, and a payment in no block.
        BOOST_CHECK(record.status.status == (is_coinbase ? WalletTxStatus::NotAccepted : WalletTxStatus::Unconfirmed));
        // The status is worked out again at the next call, although the node's tip is the same.
        BOOST_CHECK(record.status.needsUpdate);
        BOOST_CHECK(record.UpdateStatusIfNeeded(genesis));
    }

    // With the first block the status is final for that block.
    WITH_LOCK(before.wallet->cs_wallet, before.wallet->SetLastBlockProcessed(0, genesis));
    for (WalletTxRecord& record : records) {
        BOOST_CHECK(record.UpdateStatusIfNeeded(genesis));
        BOOST_CHECK(!record.status.needsUpdate);
        BOOST_CHECK(!record.UpdateStatusIfNeeded(genesis));
    }
}

/** The details of a transaction, as the GUI shows them, of a wallet that has not been given a block yet: the height
 *  of the wallet's last block is given as -1. */
BOOST_FIXTURE_TEST_CASE(transaction_details_before_first_block, RegTestingSetup)
{
    WalletBeforeFirstBlock before(*m_node.chain);
    interfaces::WalletTxStatus status;
    interfaces::WalletOrderForm order_form;
    bool in_mempool = true;
    int num_blocks = 0;
    before.wallet_interface->getWalletTxDetails(before.coinbase_hash, status, order_form, in_mempool, num_blocks);
    BOOST_CHECK_EQUAL(num_blocks, -1);
    BOOST_CHECK(!in_mempool);
    BOOST_CHECK_EQUAL(status.depth_in_main_chain, 0);
    BOOST_CHECK(!status.is_in_main_chain);
    BOOST_CHECK_EQUAL(status.blocks_to_maturity, COINBASE_MATURITY + 1);
    BOOST_CHECK_EQUAL(status.coinbase_maturity_confirmations, COINBASE_MATURITY + 1);

    const uint256 genesis = Params().GenesisBlock().GetHash();
    WITH_LOCK(before.wallet->cs_wallet, before.wallet->SetLastBlockProcessed(0, genesis));
    before.wallet_interface->getWalletTxDetails(before.coinbase_hash, status, order_form, in_mempool, num_blocks);
    BOOST_CHECK_EQUAL(num_blocks, 0);
}

/** The balances that the GUI polls come with the hash of the wallet's last block, by which the GUI knows when to
 *  refresh what it shows. For a wallet that has not been given a block yet that hash is null. */
BOOST_FIXTURE_TEST_CASE(balance_poll_before_first_block, RegTestingSetup)
{
    WalletBeforeFirstBlock before(*m_node.chain);
    const uint256 genesis = Params().GenesisBlock().GetHash();
    interfaces::WalletBalances balances;
    uint256 block_hash = genesis;
    BOOST_CHECK(before.wallet_interface->tryGetBalances(balances, block_hash));
    BOOST_CHECK(block_hash.IsNull());
    BOOST_CHECK_EQUAL(balances.balance, 0);
    BOOST_CHECK_EQUAL(balances.unconfirmed_balance, 0);
    BOOST_CHECK_EQUAL(balances.immature_balance, 0);

    WITH_LOCK(before.wallet->cs_wallet, before.wallet->SetLastBlockProcessed(0, genesis));
    BOOST_CHECK(before.wallet_interface->tryGetBalances(balances, block_hash));
    BOOST_CHECK(block_hash == genesis);
}

/** A new transaction of a wallet that has not been given a block yet cannot be paid for: nothing of the wallet is
 *  confirmed, and its payment is not in the memory pool. The attempt ends with that answer. */
BOOST_FIXTURE_TEST_CASE(new_transaction_before_first_block, RegTestingSetup)
{
    WalletBeforeFirstBlock before(*m_node.chain);
    CTransactionRef tx;
    CAmount fee;
    int change_pos = -1;
    bilingual_str error;
    CCoinControl coin_control;
    FeeCalculation fee_calc;
    BOOST_CHECK(!before.wallet->CreateTransaction({{CScript() << OP_TRUE, 1 * COIN, false}}, tx, fee, change_pos, error, coin_control, fee_calc));
    BOOST_CHECK_EQUAL(error.original, "Insufficient funds");
}

/** Calls a wallet RPC on the one loaded wallet, as the RPC server does. */
static UniValue CallWalletRPC(const std::string& method, const UniValue& params)
{
    for (const CRPCCommand& command : GetWalletRPCCommands()) {
        if (command.name != method) continue;
        util::Ref context;
        JSONRPCRequest request(context);
        request.strMethod = method;
        request.params = params;
        UniValue result;
        command.actor(request, result, /* last_handler */ true);
        return result;
    }
    throw std::runtime_error("no wallet RPC " + method);
}

static UniValue RPCParams(std::initializer_list<UniValue> values)
{
    UniValue params(UniValue::VARR);
    for (const UniValue& value : values) params.push_back(value);
    return params;
}

/** The RPCs that read the wallet's last block wait for a wallet that has not been given one. Such a wallet is loaded
 *  while the node's chain has no tip; its first block is a notification, which can still be in the queue when the
 *  RPC server begins to answer. Here the queue is held, as it is behind any work of the scheduler thread, with the
 *  notification of a block behind it. The RPC must wait for that notification and then answer. */
struct RPCBeforeFirstBlockSetup : public TestChain100Setup {
    //! A key that the wallets of the tests do not have, and its address.
    CKey other_key;
    std::string other_address;

    RPCBeforeFirstBlockSetup()
    {
        other_key.MakeNewKey(true);
        other_address = EncodeDestination(PKHash(other_key.GetPubKey()));
        // Deliver the notifications of the blocks that exist already: a wallet must not get its last block from them.
        SyncWithValidationInterfaceQueue();
    }

    //! The RPC's result, and the wallet after the call in wallet_out.
    UniValue CallWhileFirstBlockIsQueued(const std::string& method, const UniValue& params, std::shared_ptr<CWallet>& wallet_out, bool descriptor_wallet = false)
    {
        // A wallet as CWallet::Create() leaves it on a chain without a tip: it follows the notifications of the
        // chain and has no last block.
        auto wallet = std::make_shared<CWallet>(m_node.chain.get(), "", CreateMockWalletDatabase());
        {
            LOCK(wallet->cs_wallet);
            if (descriptor_wallet) {
                wallet->SetWalletFlag(WALLET_FLAG_DESCRIPTORS);
                wallet->SetWalletFlag(WALLET_FLAG_DISABLE_PRIVATE_KEYS);
            } else {
                auto spk_man = wallet->GetOrCreateLegacyScriptPubKeyMan();
                LOCK(spk_man->cs_KeyStore);
                BOOST_REQUIRE(spk_man->AddKeyPubKey(coinbaseKey, coinbaseKey.GetPubKey()));
            }
            BOOST_REQUIRE(!wallet->HasLastBlock());
        }
        wallet->m_chain_notifications_handler = m_node.chain->handleNotifications(wallet);
        AddWallet(wallet);

        std::promise<void> queue_held;
        std::promise<void> release_queue;
        CallFunctionInValidationInterfaceQueue([&] {
            queue_held.set_value();
            release_queue.get_future().wait();
        });
        queue_held.get_future().wait();
        CreateAndProcessBlock({}, GetScriptForRawPubKey(coinbaseKey.GetPubKey()));
        const int height = WITH_LOCK(cs_main, return ::ChainActive().Height());

        std::future<UniValue> answer = std::async(std::launch::async, [&] { return CallWalletRPC(method, params); });
        // The RPC cannot answer while the wallet's first block is in the queue: it waits.
        BOOST_CHECK(answer.wait_for(std::chrono::milliseconds(200)) == std::future_status::timeout);
        BOOST_CHECK(WITH_LOCK(wallet->cs_wallet, return !wallet->HasLastBlock()));
        release_queue.set_value();
        UniValue result;
        try {
            result = answer.get();
        } catch (const UniValue& error) {
            BOOST_ERROR(method + ": " + error.write());
        }
        BOOST_CHECK_EQUAL(WITH_LOCK(wallet->cs_wallet, return wallet->GetLastBlockHeight()), height);

        SyncWithValidationInterfaceQueue();
        wallet->m_chain_notifications_handler.reset();
        RemoveWallet(wallet, nullopt);
        wallet_out = wallet;
        return result;
    }
};

BOOST_FIXTURE_TEST_CASE(rescanblockchain_waits_for_first_block, RPCBeforeFirstBlockSetup)
{
    std::shared_ptr<CWallet> wallet;
    const UniValue result = CallWhileFirstBlockIsQueued("rescanblockchain", RPCParams({}), wallet);
    const int height = WITH_LOCK(cs_main, return ::ChainActive().Height());
    BOOST_CHECK_EQUAL(result["start_height"].get_int(), 0);
    BOOST_CHECK_EQUAL(result["stop_height"].get_int(), height);
    // The coinbases of the chain, which pay the wallet's key.
    BOOST_CHECK_EQUAL(WITH_LOCK(wallet->cs_wallet, return wallet->mapWallet.size()), (size_t)height);
}

BOOST_FIXTURE_TEST_CASE(importprivkey_waits_for_first_block, RPCBeforeFirstBlockSetup)
{
    std::shared_ptr<CWallet> wallet;
    BOOST_CHECK(CallWhileFirstBlockIsQueued("importprivkey", RPCParams({EncodeSecret(other_key)}), wallet).isNull());
}

BOOST_FIXTURE_TEST_CASE(importaddress_waits_for_first_block, RPCBeforeFirstBlockSetup)
{
    std::shared_ptr<CWallet> wallet;
    BOOST_CHECK(CallWhileFirstBlockIsQueued("importaddress", RPCParams({other_address}), wallet).isNull());
}

BOOST_FIXTURE_TEST_CASE(importpubkey_waits_for_first_block, RPCBeforeFirstBlockSetup)
{
    std::shared_ptr<CWallet> wallet;
    BOOST_CHECK(CallWhileFirstBlockIsQueued("importpubkey", RPCParams({HexStr(other_key.GetPubKey())}), wallet).isNull());
}

BOOST_FIXTURE_TEST_CASE(importmulti_waits_for_first_block, RPCBeforeFirstBlockSetup)
{
    UniValue script(UniValue::VOBJ);
    script.pushKV("address", other_address);
    UniValue request(UniValue::VOBJ);
    request.pushKV("scriptPubKey", script);
    request.pushKV("timestamp", 0);
    request.pushKV("watchonly", true);
    std::shared_ptr<CWallet> wallet;
    const UniValue result = CallWhileFirstBlockIsQueued("importmulti", RPCParams({RPCParams({request})}), wallet);
    BOOST_CHECK_MESSAGE(result[0]["success"].get_bool(), result.write());
}

BOOST_FIXTURE_TEST_CASE(importdescriptors_waits_for_first_block, RPCBeforeFirstBlockSetup)
{
    UniValue request(UniValue::VOBJ);
    request.pushKV("desc", InferDescriptor(GetScriptForDestination(DecodeDestination(other_address)), FlatSigningProvider())->ToString());
    request.pushKV("timestamp", 0);
    std::shared_ptr<CWallet> wallet;
    const UniValue result = CallWhileFirstBlockIsQueued("importdescriptors", RPCParams({RPCParams({request})}), wallet, /* descriptor_wallet */ true);
    BOOST_CHECK_MESSAGE(result[0]["success"].get_bool(), result.write());
}

BOOST_FIXTURE_TEST_CASE(importwallet_waits_for_first_block, RPCBeforeFirstBlockSetup)
{
    // A dump file, made by a wallet that is up to date.
    const std::string dump_file = (GetDataDir() / "wallet.dump").string();
    {
        auto dumped = std::make_shared<CWallet>(m_node.chain.get(), "", CreateDummyWalletDatabase());
        {
            auto spk_man = dumped->GetOrCreateLegacyScriptPubKeyMan();
            LOCK2(dumped->cs_wallet, spk_man->cs_KeyStore);
            BOOST_REQUIRE(spk_man->AddKeyPubKey(other_key, other_key.GetPubKey()));
            dumped->SetLastBlockProcessed(::ChainActive().Height(), ::ChainActive().Tip()->GetBlockHash());
        }
        AddWallet(dumped);
        CallWalletRPC("dumpwallet", RPCParams({dump_file}));
        RemoveWallet(dumped, nullopt);
    }
    std::shared_ptr<CWallet> wallet;
    BOOST_CHECK(CallWhileFirstBlockIsQueued("importwallet", RPCParams({dump_file}), wallet).isNull());
}

BOOST_FIXTURE_TEST_CASE(importprunedfunds_waits_for_first_block, RPCBeforeFirstBlockSetup)
{
    // A transaction that pays the wallet's key, with the proof that it is in its block.
    CBlock block;
    BOOST_REQUIRE(ReadBlockFromDisk(block, WITH_LOCK(cs_main, return ::ChainActive()[1]), Params().GetConsensus()));
    const CTransactionRef funds = block.vtx[0];
    CDataStream proof(SER_NETWORK, PROTOCOL_VERSION);
    proof << CMerkleBlock(block, std::set<uint256>{funds->GetHash()});
    std::shared_ptr<CWallet> wallet;
    BOOST_CHECK(CallWhileFirstBlockIsQueued("importprunedfunds", RPCParams({EncodeHexTx(*funds), HexStr(proof)}), wallet).isNull());
    BOOST_CHECK_EQUAL(WITH_LOCK(wallet->cs_wallet, return wallet->mapWallet.count(funds->GetHash())), 1U);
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

//! A database that, as on a full disk, does not take a master key while m_full is set.
class FullDatabase : public DummyDatabase
{
    class Batch : public DummyBatch
    {
        const bool& m_full;
        bool WriteKey(CDataStream&& key, CDataStream&& value, bool overwrite) override
        {
            std::string type;
            key >> type;
            return !m_full || type != DBKeys::MASTER_KEY;
        }

    public:
        explicit Batch(const bool& full) : m_full(full) {}
    };
    const bool& m_full;

public:
    explicit FullDatabase(const bool& full) : m_full(full) {}
    std::unique_ptr<DatabaseBatch> MakeBatch(bool flush_on_close) override { return MakeUnique<Batch>(m_full); }
};

// A wallet that is loaded again only knows the passphrase and the master key that its file has. So if they cannot be saved,
// the wallet is not encrypted, and its passphrase does not change.
BOOST_AUTO_TEST_CASE(passphrase_that_is_not_saved_is_not_used)
{
    bool full{true};
    CWallet wallet(m_chain.get(), "", MakeUnique<FullDatabase>(full));
    CKey key;
    key.MakeNewKey(true);
    AddKey(wallet, key);
    const auto has_key = [&] {
        CKey found;
        return wallet.GetLegacyScriptPubKeyMan()->GetKey(key.GetPubKey().GetID(), found) && found == key;
    };

    BOOST_CHECK(!wallet.EncryptWallet("first"));
    BOOST_CHECK(!wallet.IsCrypted());
    BOOST_CHECK(has_key());
    full = false;
    BOOST_CHECK(wallet.EncryptWallet("first"));
    BOOST_CHECK(wallet.IsCrypted());

    for (const bool locked : {true, false}) {
        BOOST_CHECK(locked ? wallet.IsLocked() : wallet.Unlock("first"));
        full = true;
        BOOST_CHECK(!wallet.ChangeWalletPassphrase("wrong", "second"));
        BOOST_CHECK(locked || wallet.Unlock("first"));
        BOOST_CHECK_THROW(wallet.ChangeWalletPassphrase("first", "second"), std::runtime_error);
        BOOST_CHECK_EQUAL(wallet.IsLocked(), locked);
        BOOST_CHECK_EQUAL(has_key(), !locked);
        BOOST_CHECK(!wallet.Unlock("second"));
        BOOST_CHECK(wallet.Unlock("first"));
        BOOST_CHECK(has_key());
        wallet.Lock();
    }
    full = false;
    BOOST_CHECK(wallet.ChangeWalletPassphrase("first", "second"));
    BOOST_CHECK(!wallet.Unlock("first"));
    BOOST_CHECK(wallet.Unlock("second"));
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

// The transaction list of the GUI lists a record before it has read the record's status: it reads the status only
// when it gets the wallet's lock (WalletTxRecord::UpdateStatusIfNeeded), and shows the status that a record starts
// with until then. That is the status of an unconfirmed transaction, whatever the record's memory held before.
BOOST_AUTO_TEST_CASE(TxRecordStatusStartsUnconfirmed)
{
    // Memory that was used before, as a stack or a heap in use is: every byte of it is set. The bytes are written
    // through a volatile pointer, so that the compiler keeps the writes although an object is made there next.
    alignas(WalletTxStatus) unsigned char memory[sizeof(WalletTxStatus)];
    volatile unsigned char* const bytes = memory;
    for (size_t i = 0; i < sizeof(memory); ++i) bytes[i] = 0xa5;

    WalletTxStatus* const status = new (memory) WalletTxStatus;
    BOOST_CHECK(status->status == WalletTxStatus::Unconfirmed);
    BOOST_CHECK_EQUAL(status->depth, 0);
    BOOST_CHECK_EQUAL(status->matures_in, 0);
    BOOST_CHECK_EQUAL(status->open_for, 0);
    // The two flags are compared as the bytes that hold them. A flag that was never set holds the memory's byte,
    // which is neither true nor false, and code that tests such a flag may take it for either.
    const auto byte_of = [](const bool& flag) { return int(*reinterpret_cast<const unsigned char*>(&flag)); };
    BOOST_CHECK_EQUAL(byte_of(status->countsForBalance), 0);
    BOOST_CHECK_EQUAL(byte_of(status->needsUpdate), 0);
    BOOST_CHECK(status->sortKey.empty());
    BOOST_CHECK(status->m_cur_block_hash.IsNull());
    status->~WalletTxStatus();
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

// A key that is derived after keys that the wallet had already gets a key origin with its own path only: the paths of
// the skipped keys are not stored in front of it. Checked for the external, the internal and the MWEB chain.
BOOST_AUTO_TEST_CASE(KeyOriginAfterSkippedKeys)
{
    CWallet wallet(m_chain.get(), "", CreateMockWalletDatabase());
    wallet.SetMinVersion(FEATURE_LATEST);
    LegacyScriptPubKeyMan& keyman = *wallet.GetOrCreateLegacyScriptPubKeyMan();
    LOCK2(wallet.cs_wallet, keyman.cs_KeyStore);

    // The wallet holds the first two external keys and the first internal key of a seed before it is given the seed,
    // as after it imported the dump of another wallet with that seed.
    constexpr uint32_t hardened{0x80000000};
    CKey seed;
    seed.MakeNewKey(true);
    CExtKey master, account, chain, child;
    master.SetSeed(seed.begin(), seed.size());
    BOOST_REQUIRE(master.Derive(account, hardened));
    for (const auto& chain_and_index : std::vector<std::pair<uint32_t, uint32_t>>{{0, 0}, {0, 1}, {1, 0}}) {
        BOOST_REQUIRE(account.Derive(chain, hardened | chain_and_index.first));
        BOOST_REQUIRE(chain.Derive(child, hardened | chain_and_index.second));
        BOOST_REQUIRE(keyman.AddKeyPubKey(child.key, child.key.GetPubKey()));
    }
    keyman.SetHDSeed(keyman.DeriveNewSeed(seed));
    // The seed's MWEB keys 0 and 1 are derived with the seed (change and peg-in). The wallet holds the next one too.
    const mw::Keychain::Ptr mweb_keychain = keyman.GetMWEBKeychain();
    BOOST_REQUIRE(mweb_keychain != nullptr);
    const SecretKey mweb_spend_key = mweb_keychain->GetSpendKey(2);
    CKey mweb_key;
    mweb_key.Set(mweb_spend_key.vec().begin(), mweb_spend_key.vec().end(), true);
    BOOST_REQUIRE(keyman.AddKeyPubKey(mweb_key, mweb_key.GetPubKey()));

    // Two more keys of each chain, derived after the keys that the wallet holds.
    BOOST_REQUIRE(keyman.TopUp(2));
    BOOST_CHECK_EQUAL(keyman.GetHDChain().nExternalChainCounter, 4U);
    BOOST_CHECK_EQUAL(keyman.GetHDChain().nInternalChainCounter, 3U);
    BOOST_CHECK_EQUAL(keyman.GetHDChain().nMWEBIndexCounter, 5U);

    size_t derived{0};
    for (const auto& entry : keyman.mapKeyMetadata) {
        const CKeyMetadata& meta = entry.second;
        // Without a key origin: the seed, and the keys that the wallet held before.
        if (!meta.has_key_origin) continue;
        ++derived;
        std::vector<uint32_t> path;
        if (meta.mweb_index) {
            path.push_back(*meta.mweb_index);
        } else {
            BOOST_REQUIRE(ParseHDKeypath(meta.hdKeypath, path));
        }
        BOOST_CHECK_MESSAGE(meta.key_origin.path == path,
                            meta.hdKeypath << " has a key origin of " << meta.key_origin.path.size() << " elements");
    }
    // Two external keys, two internal keys, and four MWEB keys.
    BOOST_CHECK_EQUAL(derived, 8U);
}

// The key metadata record that the wallet file holds for a public key.
static CKeyMetadata StoredKeyMetadata(CWallet& wallet, const CPubKey& pubkey)
{
    CKeyMetadata meta;
    BOOST_REQUIRE(wallet.GetDatabase().MakeBatch()->Read(std::make_pair(std::string("keymeta"), pubkey), meta));
    return meta;
}

// A key origin that holds the paths of skipped keys in front of the path of the key itself, as earlier versions
// stored it, is corrected when the wallet is loaded, in memory and in the wallet file. The wallet is then loaded as
// any other: without a warning, and with its MWEB keys.
BOOST_FIXTURE_TEST_CASE(RepeatedPathInKeyOrigin, TestChain100Setup)
{
    NodeContext node;
    auto chain = interfaces::MakeChain(node);
    constexpr uint32_t hardened{0x80000000};

    auto wallet = TestLoadWallet(*chain);
    // The third external key of the wallet's seed.
    CTxDestination dest;
    std::string error;
    for (int i = 0; i < 3; ++i) {
        BOOST_REQUIRE(wallet->GetNewDestination(OutputType::BECH32, "", dest, error));
    }
    CPubKey pubkey;
    BOOST_REQUIRE(wallet->GetLegacyScriptPubKeyMan()->GetPubKey(ToKeyID(boost::get<WitnessV0KeyHash>(dest)), pubkey));
    const CKeyMetadata right = StoredKeyMetadata(*wallet, pubkey);
    BOOST_REQUIRE_EQUAL(right.hdKeypath, "m/0'/0'/2'");
    BOOST_REQUIRE(right.key_origin.path == (std::vector<uint32_t>{hardened, hardened, hardened | 2}));

    // As stored by a version that skipped the two keys before it.
    CKeyMetadata repeated = right;
    repeated.key_origin.path = {hardened, hardened, hardened,
                                hardened, hardened, hardened | 1,
                                hardened, hardened, hardened | 2};
    BOOST_REQUIRE(WalletBatch(wallet->GetDatabase()).WriteKeyMetadata(repeated, pubkey, /* overwrite= */ true));
    TestUnloadWallet(std::move(wallet));

    bool logged{false};
    {
        // The helper that asserts a log line would end the test where the line is missing; this one only notes it.
        DebugLogHelper log_line("Corrected the derivation path of 1 keys", [&logged](const std::string* line) {
            logged = logged || line != nullptr;
            return false;
        });
        wallet = TestLoadWallet(*chain);
    }
    BOOST_CHECK(logged);
    {
        const LegacyScriptPubKeyMan& keyman = *wallet->GetLegacyScriptPubKeyMan();
        LOCK(keyman.cs_KeyStore);
        BOOST_CHECK(keyman.GetMWEBKeychain() != nullptr);
        BOOST_CHECK(keyman.mapKeyMetadata.at(pubkey.GetID()).key_origin.path == right.key_origin.path);
    }
    BOOST_CHECK(wallet->GetNewDestination(OutputType::MWEB, "", dest, error));
    const CKeyMetadata corrected = StoredKeyMetadata(*wallet, pubkey);
    BOOST_CHECK(corrected.key_origin.path == right.key_origin.path);
    // Nothing else of the record changed.
    BOOST_CHECK_EQUAL(corrected.hdKeypath, right.hdKeypath);
    BOOST_CHECK(corrected.hd_seed_id == right.hd_seed_id);
    BOOST_CHECK(std::equal(std::begin(corrected.key_origin.fingerprint), std::end(corrected.key_origin.fingerprint),
                           std::begin(right.key_origin.fingerprint)));
    BOOST_CHECK_EQUAL(corrected.nCreateTime, right.nCreateTime);
    BOOST_CHECK_EQUAL(corrected.nVersion, right.nVersion);
    TestUnloadWallet(std::move(wallet));
}

// Loading a wallet changes a key origin only if it has exactly the form that earlier versions stored by mistake: the
// paths of consecutive keys of one chain of the seed, the last of which is the path of the key itself. Every other
// key origin stays as it is, in memory and in the wallet file: one that was imported, of whatever length, that of an
// MWEB key, and one that the wallet has no explanation for. A wallet that is read with an error is not written to,
// so a correction then stays in memory.
BOOST_AUTO_TEST_CASE(OtherKeyOriginsKept)
{
    constexpr uint32_t h{0x80000000};
    CKey seed;
    seed.MakeNewKey(true);
    const CKeyID seed_id = seed.GetPubKey().GetID();

    struct Record {
        const char* what;
        std::string keypath;                //!< The path string of the record
        std::vector<uint32_t> origin;       //!< The key origin of the record
        bool of_seed;                       //!< Whether the record names the seed that the key was derived from
        boost::optional<uint32_t> mweb;     //!< The index of an MWEB key
        std::vector<uint32_t> corrected;    //!< The key origin that the wallet corrects it to; empty if it is kept
    };
    const auto load_and_check = [&](const std::vector<Record>& records, DBErrors expected_result, bool expect_stored) {
        CWallet wallet(m_chain.get(), "", CreateMockWalletDatabase());
        std::vector<CPubKey> pubkeys;
        for (const Record& record : records) {
            CKey key;
            key.MakeNewKey(true);
            pubkeys.push_back(key.GetPubKey());
            CKeyMetadata meta(1);
            meta.hdKeypath = record.keypath;
            meta.key_origin.path = record.origin;
            // Every record of the table has a key origin but the record of the seed itself.
            meta.has_key_origin = !record.origin.empty();
            if (record.of_seed) meta.hd_seed_id = seed_id;
            meta.mweb_index = record.mweb;
            BOOST_REQUIRE(WalletBatch(wallet.GetDatabase()).WriteKeyMetadata(meta, pubkeys.back(), /* overwrite= */ true));
        }
        bool first_run;
        BOOST_CHECK(wallet.LoadWallet(first_run) == expected_result);
        LegacyScriptPubKeyMan* keyman = wallet.GetLegacyScriptPubKeyMan();
        BOOST_REQUIRE(keyman != nullptr);
        LOCK(keyman->cs_KeyStore);
        for (size_t i = 0; i < records.size(); ++i) {
            const Record& record = records[i];
            const std::vector<uint32_t>& expected = record.corrected.empty() ? record.origin : record.corrected;
            const std::vector<uint32_t>& in_memory = keyman->mapKeyMetadata.at(pubkeys[i].GetID()).key_origin.path;
            BOOST_CHECK_MESSAGE(in_memory == expected, record.what << ": in memory " << WriteHDKeypath(in_memory));
            const CKeyMetadata stored = StoredKeyMetadata(wallet, pubkeys[i]);
            BOOST_CHECK_MESSAGE(stored.key_origin.path == (expect_stored ? expected : record.origin),
                                record.what << ": in the wallet file " << WriteHDKeypath(stored.key_origin.path));
            BOOST_CHECK_MESSAGE(stored.hdKeypath == record.keypath, record.what << ": path string " << stored.hdKeypath);
        }
    };
    const boost::optional<uint32_t> no_mweb;

    // Records that the wallet reads without an error. The two of the mistaken form are corrected and stored.
    load_and_check({
        {"two keys skipped", "m/0'/0'/9'", {h, h, h | 7, h, h, h | 8, h, h, h | 9}, true, no_mweb, {h, h, h | 9}},
        {"internal chain, every key before it skipped", "m/0'/1'/3'",
            {h, h | 1, h, h, h | 1, h | 1, h, h | 1, h | 2, h, h | 1, h | 3}, true, no_mweb, {h, h | 1, h | 3}},
        {"right record", "m/0'/1'/4'", {h, h | 1, h | 4}, true, no_mweb, {}},
        {"the seed itself", "s", {}, true, no_mweb, {}},
        {"imported, six elements", "m/0'/0'/8'/0'/0'/9'", {h, h, h | 8, h, h, h | 9}, false, no_mweb, {}},
        {"imported, nine elements", "m/48'/0'/0'/2'/0/5/1/2/3", {h | 48, h, h, h | 2, 0, 5, 1, 2, 3}, false, no_mweb, {}},
        {"imported, one element", "m/7", {7}, false, no_mweb, {}},
        {"the mistaken form for a key of no seed", "m/0'/0'/9'", {h, h, h | 8, h, h, h | 9}, false, no_mweb, {}},
        {"MWEB key after a skipped one", "x/3", {2, 3}, true, 3, {}},
        {"MWEB key with the path string of another key", "m/0'/0'/9'", {h, h, h | 8, h, h, h | 9}, true, 9, {}},
    }, DBErrors::LOAD_OK, /* expect_stored= */ true);

    // Records of keys of the seed that the wallet refuses, as before. None of them is changed. The record of the
    // mistaken form beside them is corrected in memory only.
    load_and_check({
        {"two keys skipped", "m/0'/0'/9'", {h, h, h | 7, h, h, h | 8, h, h, h | 9}, true, no_mweb, {h, h, h | 9}},
        {"imported for a key of the seed", "m/0'/0'/8'/0'/0'/9'", {h, h, h | 8, h, h, h | 9}, true, no_mweb, {}},
        {"not the key before it", "m/0'/0'/9'", {h, h, h | 7, h, h, h | 9}, true, no_mweb, {}},
        {"key of the other chain in front", "m/0'/0'/9'", {h, h | 1, h | 8, h, h, h | 9}, true, no_mweb, {}},
        {"ends with another key", "m/0'/0'/9'", {h, h, h | 9, h, h, h | 10}, true, no_mweb, {}},
        {"more keys in front than its index", "m/0'/0'/1'", {h, h, h - 1, h, h, h, h, h, h | 1}, true, no_mweb, {}},
        {"not hardened", "m/0'/0'/9", {h, h, 8, h, h, 9}, true, no_mweb, {}},
        {"part of a path in front", "m/0'/0'/9'", {h, h | 8, h, h, h | 9}, true, no_mweb, {}},
        {"another account", "m/1'/0'/9'", {h | 1, h, h | 8, h | 1, h, h | 9}, true, no_mweb, {}},
        {"neither the external nor the internal chain", "m/0'/100'/9'",
            {h, h | 100, h | 8, h, h | 100, h | 9}, true, no_mweb, {}},
    }, DBErrors::NONCRITICAL_ERROR, /* expect_stored= */ false);
}

// A seed that is set in a blank wallet starts the wallet's MWEB keychain at once: the wallet gives out MWEB addresses
// without being loaded again.
BOOST_AUTO_TEST_CASE(SeedOfBlankWalletStartsMWEB)
{
    CWallet wallet(m_chain.get(), "", CreateMockWalletDatabase());
    wallet.SetMinVersion(FEATURE_LATEST);
    wallet.SetWalletFlag(WALLET_FLAG_BLANK_WALLET);
    LegacyScriptPubKeyMan& keyman = *wallet.GetOrCreateLegacyScriptPubKeyMan();
    LOCK(wallet.cs_wallet);
    BOOST_REQUIRE(keyman.GetMWEBKeychain() == nullptr);

    keyman.SetHDSeed(keyman.GenerateNewSeed());
    BOOST_CHECK(!wallet.IsWalletFlagSet(WALLET_FLAG_BLANK_WALLET));
    BOOST_CHECK(keyman.GetMWEBKeychain() != nullptr);
    CTxDestination dest;
    std::string error;
    BOOST_CHECK_MESSAGE(wallet.GetNewDestination(OutputType::MWEB, "", dest, error), error);
}

// A wallet transaction with nothing but the given MWEB transaction.
static CTransactionRef MWEBOnlyTx(const test::Tx& tx)
{
    CMutableTransaction mtx;
    mtx.mweb_tx = MWEB::Tx{tx.GetTransaction()};
    return MakeTransactionRef(std::move(mtx));
}

// A block whose MWEB part joins the given transactions as a miner joins them: every input, output and kernel
// stays, also an output that another transaction of the same block spends. Of a block the wallet reads its
// transactions and the inputs, outputs and kernels of its MWEB part, so the rest is left empty.
static CBlock BlockWithMWEBTxs(const std::vector<test::Tx>& txs)
{
    std::vector<mw::Transaction::CPtr> transactions;
    for (const test::Tx& tx : txs) {
        transactions.push_back(tx.GetTransaction());
    }
    const mw::Transaction::CPtr joined = Aggregation::Aggregate(transactions);
    const auto header = std::make_shared<mw::Header>(1, mw::Hash{}, mw::Hash{}, mw::Hash{}, joined->GetKernelOffset(),
        joined->GetStealthOffset(), joined->GetOutputs().size(), joined->GetKernels().size());
    CBlock block;
    block.mweb_block = MWEB::Block{std::make_shared<mw::Block>(header, joined->GetBody())};
    // The last transaction of a block with an MWEB part moves the coins into and out of that part.
    CMutableTransaction integrating;
    integrating.vin.emplace_back(COutPoint(uint256::ONE, 0));
    integrating.vout.emplace_back(0, CScript() << OP_TRUE);
    integrating.m_hogEx = true;
    block.vtx.push_back(MakeTransactionRef(std::move(integrating)));
    return block;
}

// One block can hold the transaction that creates one of the wallet's MWEB coins and the transaction that spends it:
// two payments in a row, the second from the change of the first. A wallet that follows the chain must end up with
// the coins that are left, whether it had the block's transactions before or learns of them from the block: a copy
// of the wallet that did not make the payments sees a coin and its spend for the first time in the same block.
BOOST_AUTO_TEST_CASE(MWEBCoinSpentInItsBlock)
{
    const CAmount fee{1'000};
    // The wallets of this test are copies of one wallet: they have the same seed.
    CKey seed;
    seed.MakeNewKey(true);
    const auto copy_of_wallet = [&](CWallet& wallet) {
        wallet.SetMinVersion(FEATURE_LATEST);
        LegacyScriptPubKeyMan& keyman = *wallet.GetOrCreateLegacyScriptPubKeyMan();
        LOCK(wallet.cs_wallet);
        keyman.SetHDSeed(keyman.DeriveNewSeed(seed));
        BOOST_REQUIRE(keyman.GetMWEBKeychain() != nullptr);
        // The address that takes the wallet's MWEB change.
        return keyman.GetMWEBKeychain()->GetStealthAddress(mw::CHANGE_INDEX);
    };
    const auto trusted_balance = [](CWallet& wallet) { return wallet.GetBalance().m_mine_trusted; };
    const auto is_spent = [](CWallet& wallet, const test::Tx& tx) {
        LOCK(wallet.cs_wallet);
        return wallet.IsSpent(tx.GetOutputs().front().GetOutputID());
    };

    CWallet late_copy(m_chain.get(), "", CreateMockWalletDatabase());
    const StealthAddress change_address = copy_of_wallet(late_copy);

    // Three payments in a row. Each pays its fee and returns the rest to the wallet as change, and the next one
    // spends that change. The coin that the first one spends is not the wallet's.
    const test::Tx first = test::TxBuilder().AddInput(10 * fee)
        .AddOutput(9 * fee, SecretKey::Random(), change_address).AddPlainKernel(fee).Build();
    const test::Tx second = test::TxBuilder().AddInput(first.GetOutputs().front())
        .AddOutput(8 * fee, SecretKey::Random(), change_address).AddPlainKernel(fee).Build();
    const test::Tx third = test::TxBuilder().AddInput(second.GetOutputs().front())
        .AddOutput(7 * fee, SecretKey::Random(), change_address).AddPlainKernel(fee).Build();
    const CBlock block = BlockWithMWEBTxs({first, second, third});
    const int height{1};

    // This copy has none of the transactions. It finds three coins in the block, and the spends of two of them.
    late_copy.blockConnected(block, height);
    BOOST_CHECK(is_spent(late_copy, first));
    BOOST_CHECK(is_spent(late_copy, second));
    BOOST_CHECK(!is_spent(late_copy, third));
    BOOST_CHECK_EQUAL(trusted_balance(late_copy), 7 * fee);
    // An entry for each coin, and for each spend an entry with a hash of its own beside the entry of its coin.
    const auto entries = [](CWallet& wallet) { return WITH_LOCK(wallet.cs_wallet, return wallet.mapWallet.size()); };
    BOOST_CHECK_EQUAL(entries(late_copy), 5U);
    for (const test::Tx& tx : {first, second}) {
        const uint256 spend_hash = MWEB::WalletTxInfo::SpendWithOwnHash(tx.GetOutputs().front().GetOutputID()).GetHash();
        const size_t spend_entries = WITH_LOCK(late_copy.cs_wallet, return late_copy.mapWallet.count(spend_hash));
        BOOST_CHECK_EQUAL(spend_entries, 1U);
    }
    // Without the block the wallet has none of the coins, and with it again the last one only.
    late_copy.blockDisconnected(block, height);
    BOOST_CHECK_EQUAL(trusted_balance(late_copy), 0);
    BOOST_CHECK(!is_spent(late_copy, first));
    late_copy.blockConnected(block, height);
    BOOST_CHECK(is_spent(late_copy, first));
    BOOST_CHECK(is_spent(late_copy, second));
    BOOST_CHECK_EQUAL(trusted_balance(late_copy), 7 * fee);
    BOOST_CHECK_EQUAL(entries(late_copy), 5U);

    // This copy has the first payment, and a payment of its own from the change of the first, which the block does
    // not hold: the block's second payment takes its place. The spend of the first change is recorded although the
    // wallet has no transaction of the block that spends it, and the wallet's own payment conflicts with the block.
    {
        CWallet copy(m_chain.get(), "", CreateMockWalletDatabase());
        copy_of_wallet(copy);
        const test::Tx own = test::TxBuilder().AddInput(first.GetOutputs().front())
            .AddOutput(6 * fee, SecretKey::Random(), change_address).AddPlainKernel(3 * fee).Build();
        copy.transactionAddedToMempool(MWEBOnlyTx(first), 0);
        copy.transactionAddedToMempool(MWEBOnlyTx(own), 0);
        BOOST_REQUIRE_EQUAL(entries(copy), 2U);
        copy.blockConnected(block, height);
        LOCK(copy.cs_wallet);
        BOOST_CHECK(copy.mapWallet.at(MWEBOnlyTx(first)->GetHash()).isConfirmed());
        BOOST_CHECK(copy.mapWallet.at(MWEBOnlyTx(own)->GetHash()).isConflicted());
        BOOST_CHECK(copy.IsSpent(first.GetOutputs().front().GetOutputID()));
        BOOST_CHECK(copy.IsSpent(second.GetOutputs().front().GetOutputID()));
        BOOST_CHECK(!copy.IsSpent(third.GetOutputs().front().GetOutputID()));
        BOOST_CHECK_EQUAL(copy.GetBalance().m_mine_trusted, 7 * fee);
    }

    // This copy has all three payments, as the wallet that made them: the block confirms them, and the wallet
    // needs no entry beside them.
    {
        CWallet copy(m_chain.get(), "", CreateMockWalletDatabase());
        copy_of_wallet(copy);
        for (const test::Tx& tx : {first, second, third}) {
            copy.transactionAddedToMempool(MWEBOnlyTx(tx), 0);
        }
        copy.blockConnected(block, height);
        LOCK(copy.cs_wallet);
        BOOST_CHECK_EQUAL(copy.mapWallet.size(), 3U);
        for (const test::Tx& tx : {first, second, third}) {
            BOOST_CHECK(copy.mapWallet.at(MWEBOnlyTx(tx)->GetHash()).isConfirmed());
        }
        BOOST_CHECK(copy.IsSpent(first.GetOutputs().front().GetOutputID()));
        BOOST_CHECK(copy.IsSpent(second.GetOutputs().front().GetOutputID()));
        BOOST_CHECK(!copy.IsSpent(third.GetOutputs().front().GetOutputID()));
        BOOST_CHECK_EQUAL(copy.GetBalance().m_mine_trusted, 7 * fee);
    }
}

BOOST_AUTO_TEST_SUITE_END()
