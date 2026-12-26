// Copyright (c) 2026 The Litecoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <chain.h>
#include <interfaces/chain.h>
#include <key.h>
#include <mw/consensus/Aggregation.h>
#include <mw/models/block/Block.h>
#include <mw/models/block/Header.h>
#include <mw/crypto/Blinds.h>
#include <mw/models/wallet/Coin.h>
#include <mweb/mweb_wallet.h>
#include <script/standard.h>
#include <test/util/setup_common.h>
#include <test_framework/TxBuilder.h>
#include <validation.h>
#include <wallet/scriptpubkeyman.h>
#include <wallet/txlist.h>
#include <wallet/wallet.h>

#include <boost/test/unit_test.hpp>

#include <memory>
#include <numeric>
#include <set>
#include <vector>

namespace {

//! A wallet on top of the 100-block test chain. MWEB coins are recorded
//! directly, as the wallet would after rewinding an output with its keychain.
class MWEBAccountingTestingSetup : public TestChain100Setup
{
public:
    std::unique_ptr<interfaces::Chain> m_chain = interfaces::MakeChain(m_node);
    CWallet m_wallet;

    MWEBAccountingTestingSetup()
        : m_wallet(m_chain.get(), "", CreateMockWalletDatabase())
    {
        bool first_run;
        m_wallet.LoadWallet(first_run);
        {
            LOCK(cs_main);
            m_tip_height = ::ChainActive().Height();
            m_tip_hash = ::ChainActive().Tip()->GetBlockHash();
        }
        WITH_LOCK(m_wallet.cs_wallet, m_wallet.SetLastBlockProcessed(m_tip_height, m_tip_hash));
    }

    //! A confirmation in the active chain, `depth` blocks deep.
    CWalletTx::Confirmation Confirmed(int depth = 1) const
    {
        LOCK(cs_main);
        const int height = ::ChainActive().Height() - depth + 1;
        return {CWalletTx::Status::CONFIRMED, height, ::ChainActive()[height]->GetBlockHash(), 0};
    }

    static CWalletTx::Confirmation Unconfirmed()
    {
        return {CWalletTx::Status::UNCONFIRMED, 0, uint256(), 0};
    }

    static StealthAddress NewMWEBAddress()
    {
        return StealthAddress(PublicKey::From(SecretKey::Random()), PublicKey::From(SecretKey::Random()));
    }

    static CScript ExternalScript()
    {
        CKey key;
        key.MakeNewKey(true);
        return GetScriptForDestination(WitnessV0KeyHash(key.GetPubKey()));
    }

    //! A script that the wallet has the key for.
    CScript OwnScript()
    {
        CKey key;
        key.MakeNewKey(true);
        LegacyScriptPubKeyMan* spk_man = m_wallet.GetOrCreateLegacyScriptPubKeyMan();
        LOCK2(m_wallet.cs_wallet, spk_man->cs_KeyStore);
        BOOST_REQUIRE(spk_man->AddKeyPubKey(key, key.GetPubKey()));
        return GetScriptForDestination(PKHash(key.GetPubKey()));
    }

    mw::Coin SaveMWEBCoin(const mw::Hash& output_id, CAmount amount, const StealthAddress& address)
    {
        mw::Coin coin;
        coin.address_index = 1;
        coin.amount = amount;
        coin.output_id = output_id;
        coin.address = address;
        m_wallet.GetMWWallet()->SaveToWallet({coin});
        return coin;
    }

    CWalletTx& AddPartialReceive(const mw::Hash& output_id, CAmount amount, const StealthAddress& address, const CWalletTx::Confirmation& confirm)
    {
        const mw::Coin coin = SaveMWEBCoin(output_id, amount, address);
        CWalletTx* wtx = m_wallet.AddToWallet(MakeTransactionRef(), boost::make_optional<MWEB::WalletTxInfo>(coin), confirm);
        BOOST_REQUIRE(wtx);
        return *wtx;
    }

    CWalletTx& AddWalletTx(CMutableTransaction tx, const CWalletTx::Confirmation& confirm, bool in_mempool = false)
    {
        CWalletTx* wtx = m_wallet.AddToWallet(MakeTransactionRef(std::move(tx)), boost::none, confirm);
        BOOST_REQUIRE(wtx);
        wtx->fInMempool = in_mempool;
        m_wallet.MarkDirty();
        return *wtx;
    }

    static CMutableTransaction MWEBOnly(const mw::Transaction::CPtr& mweb_tx)
    {
        CMutableTransaction tx;
        tx.mweb_tx = MWEB::Tx{mweb_tx};
        return tx;
    }

    //! A block on top of the test chain carrying `mweb_tx` as its extension
    //! block. The wallet does not validate blocks, so only the parts it reads
    //! are meaningful.
    CBlock BlockWith(const std::vector<CTransactionRef>& txs, const mw::Transaction::CPtr& mweb_tx) const
    {
        CBlock block;
        block.hashPrevBlock = m_tip_hash;
        block.nTime = ++m_next_time;
        block.vtx = txs;
        if (mweb_tx != nullptr) {
            // A block with an extension block always ends with its HogEx transaction, which pays the pegouts.
            CMutableTransaction hogex;
            hogex.m_hogEx = true;
            hogex.vin.emplace_back(COutPoint{m_tip_hash, 1000 + block.nTime});
            hogex.vout.emplace_back(0, CScript() << OP_TRUE);
            for (const Kernel& kernel : mweb_tx->GetKernels()) {
                for (const PegOutCoin& pegout : kernel.GetPegOuts()) {
                    hogex.vout.emplace_back(pegout.GetAmount(), pegout.GetScriptPubKey());
                }
            }
            block.vtx.push_back(MakeTransactionRef(hogex));

            auto header = std::make_shared<mw::Header>(
                m_tip_height + 1, mw::Hash(), mw::Hash(), mw::Hash(),
                mweb_tx->GetKernelOffset(), mweb_tx->GetStealthOffset(), 0, 0);
            block.mweb_block = MWEB::Block{std::make_shared<mw::Block>(header, mweb_tx->GetBody())};
        }
        return block;
    }

    void Connect(const CBlock& block)
    {
        m_wallet.blockConnected(block, m_tip_height + 1);
    }

    CAmount Credit(const CWalletTx& wtx) const
    {
        LOCK(m_wallet.cs_wallet);
        return wtx.GetCredit(ISMINE_SPENDABLE);
    }

    CAmount Available(const CWalletTx& wtx) const
    {
        LOCK(m_wallet.cs_wallet);
        return wtx.GetAvailableCredit(/* fUseCache */ true, ISMINE_SPENDABLE);
    }

    std::vector<WalletTxRecord> History()
    {
        LOCK(m_wallet.cs_wallet);
        return TxList(m_wallet).ListAll(ISMINE_ALL);
    }

    const CWalletTx* FindByOutput(const mw::Hash& output_id) const
    {
        LOCK(m_wallet.cs_wallet);
        return m_wallet.FindWalletTx(output_id);
    }

    uint256 m_tip_hash;
    int m_tip_height{0};
    mutable uint32_t m_next_time{1};
};

} // namespace

BOOST_FIXTURE_TEST_SUITE(mweb_accounting_tests, MWEBAccountingTestingSetup)

// An unmined full transaction sharing a confirmed output cannot take over its block-backed receive row.
BOOST_AUTO_TEST_CASE(UnminedMWEBBodyPreservesConfirmedPartialReceive)
{
    static constexpr CAmount RECEIVE_AMOUNT{6000000};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx full_tx = test::TxBuilder()
        .AddPeginKernel(RECEIVE_AMOUNT)
        .AddOutput(RECEIVE_AMOUNT, SecretKey::Random(), address)
        .Build();
    const mw::Hash output_id = full_tx.GetOutputs().front().GetOutput().GetOutputID();
    CWalletTx& partial = AddPartialReceive(output_id, RECEIVE_AMOUNT, address, Confirmed(6));
    CWalletTx& unmined = AddWalletTx(MWEBOnly(full_tx.GetTransaction()), Unconfirmed(), /* in_mempool */ true);

    BOOST_CHECK(partial.isConfirmed());
    BOOST_CHECK(!unmined.isConfirmed());
    BOOST_CHECK_EQUAL(WITH_LOCK(m_wallet.cs_wallet, return m_wallet.mapWallet.size()), 2U);
    BOOST_CHECK(FindByOutput(output_id) == &partial);
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, RECEIVE_AMOUNT);
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_untrusted_pending, 0);
    const std::vector<WalletTxRecord> history = History();
    BOOST_REQUIRE_EQUAL(history.size(), 1U);
    BOOST_CHECK_EQUAL(history.front().credit, RECEIVE_AMOUNT);
}

// Two stored transactions carrying one MWEB output produce one balance, coin, and receive history entry.
BOOST_AUTO_TEST_CASE(RepeatedMWEBOutputIsCreditedOnceAcrossWalletSurfaces)
{
    static constexpr CAmount RECEIVE_AMOUNT{5000000};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx receive_tx = test::TxBuilder()
        .AddPeginKernel(RECEIVE_AMOUNT)
        .AddOutput(RECEIVE_AMOUNT, SecretKey::Random(), address)
        .Build();
    const mw::Hash output_id = receive_tx.GetOutputs().front().GetOutput().GetOutputID();
    SaveMWEBCoin(output_id, RECEIVE_AMOUNT, address);

    CMutableTransaction first = MWEBOnly(receive_tx.GetTransaction());
    first.vout.emplace_back(1, ExternalScript());
    CMutableTransaction second = first;
    ++second.nLockTime;
    CWalletTx& first_wtx = AddWalletTx(std::move(first), Confirmed(6));
    CWalletTx& second_wtx = AddWalletTx(std::move(second), Confirmed(6));
    BOOST_CHECK(first_wtx.GetHash() != second_wtx.GetHash());

    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, RECEIVE_AMOUNT);
    BOOST_CHECK_EQUAL(Credit(first_wtx) + Credit(second_wtx), RECEIVE_AMOUNT);
    BOOST_CHECK_EQUAL(Available(first_wtx) + Available(second_wtx), RECEIVE_AMOUNT);
    const std::map<CTxDestination, CAmount> balances = m_wallet.GetAddressBalances();
    BOOST_REQUIRE(balances.count(CTxDestination{address}) > 0);
    BOOST_CHECK_EQUAL(balances.at(CTxDestination{address}), RECEIVE_AMOUNT);

    std::vector<COutputCoin> coins;
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.AvailableCoins(coins);
    }
    BOOST_REQUIRE_EQUAL(coins.size(), 1U);
    BOOST_CHECK_EQUAL(coins.front().GetValue(), RECEIVE_AMOUNT);

    std::list<COutputEntry> received, sent;
    CAmount fee;
    size_t receive_entries{0};
    for (const CWalletTx* wtx : {&first_wtx, &second_wtx}) {
        wtx->GetAmounts(received, sent, fee, ISMINE_ALL);
        receive_entries += received.size();
    }
    BOOST_CHECK_EQUAL(receive_entries, 1U);

    const std::vector<WalletTxRecord> history = History();
    BOOST_REQUIRE_EQUAL(history.size(), 1U);
    BOOST_CHECK_EQUAL(history.front().credit, RECEIVE_AMOUNT);
}

// A payment and the entry that a block once left for its coin, both unconfirmed and outside the memory pool: the history
// shows the payment, whichever of the two hashes is lower.
BOOST_AUTO_TEST_CASE(UnconfirmedTransactionListsItsCoinBesideAnEntry)
{
    static constexpr CAmount RECEIVE_AMOUNT{2 * COIN};
    for (int i = 0; i < 12; ++i) {
        const StealthAddress address = NewMWEBAddress();
        const test::Tx payment = test::TxBuilder()
            .AddPeginKernel(RECEIVE_AMOUNT)
            .AddOutput(RECEIVE_AMOUNT, SecretKey::Random(), address)
            .Build();
        const mw::Hash output_id = payment.GetOutputs().front().GetOutput().GetOutputID();
        const CWalletTx& receipt = AddPartialReceive(output_id, RECEIVE_AMOUNT, address, Unconfirmed());
        const CWalletTx& wtx = AddWalletTx(MWEBOnly(payment.GetTransaction()), Unconfirmed());
        BOOST_CHECK_EQUAL(Credit(wtx), RECEIVE_AMOUNT);
        BOOST_CHECK_EQUAL(Credit(receipt), 0);
    }
}

// A sole MWEB claimant caches its credit; a competing claimant invalidates and bypasses the cache.
BOOST_AUTO_TEST_CASE(ContestedMWEBOutputDisablesCreditCaching)
{
    static constexpr CAmount RECEIVE_AMOUNT{7000000};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx receive_tx = test::TxBuilder()
        .AddPeginKernel(RECEIVE_AMOUNT)
        .AddOutput(RECEIVE_AMOUNT, SecretKey::Random(), address)
        .Build();
    SaveMWEBCoin(receive_tx.GetOutputs().front().GetOutput().GetOutputID(), RECEIVE_AMOUNT, address);
    CWalletTx& first_wtx = AddWalletTx(MWEBOnly(receive_tx.GetTransaction()), Confirmed(6));

    {
        LOCK(m_wallet.cs_wallet);
        BOOST_CHECK(!m_wallet.HasContestedMWEBOutput(first_wtx));
        BOOST_CHECK_EQUAL(first_wtx.GetAvailableCredit(true, ISMINE_SPENDABLE), RECEIVE_AMOUNT);
        BOOST_CHECK(first_wtx.m_amounts[CWalletTx::AVAILABLE_CREDIT].m_cached[ISMINE_SPENDABLE]);
    }

    // Add the competing claimant directly: the AddWalletTx helper's wallet-wide
    // MarkDirty would hide the targeted invalidation under test.
    CMutableTransaction second = MWEBOnly(receive_tx.GetTransaction());
    second.vout.emplace_back(1, ExternalScript());
    CWalletTx* second_wtx = m_wallet.AddToWallet(MakeTransactionRef(std::move(second)), boost::none, Confirmed(6));
    BOOST_REQUIRE(second_wtx);

    {
        LOCK(m_wallet.cs_wallet);
        BOOST_CHECK(m_wallet.HasContestedMWEBOutput(first_wtx));
        BOOST_CHECK(m_wallet.HasContestedMWEBOutput(*second_wtx));
        BOOST_CHECK(!first_wtx.m_amounts[CWalletTx::AVAILABLE_CREDIT].m_cached[ISMINE_SPENDABLE]);

        // Contested reads credit the output once and do not repopulate the cache.
        const CAmount total = first_wtx.GetAvailableCredit(true, ISMINE_SPENDABLE) +
                              second_wtx->GetAvailableCredit(true, ISMINE_SPENDABLE);
        BOOST_CHECK_EQUAL(total, RECEIVE_AMOUNT);
        BOOST_CHECK(!first_wtx.m_amounts[CWalletTx::AVAILABLE_CREDIT].m_cached[ISMINE_SPENDABLE]);
        BOOST_CHECK(!second_wtx->m_amounts[CWalletTx::AVAILABLE_CREDIT].m_cached[ISMINE_SPENDABLE]);
        BOOST_CHECK_EQUAL(first_wtx.GetCredit(ISMINE_SPENDABLE) + second_wtx->GetCredit(ISMINE_SPENDABLE), RECEIVE_AMOUNT);
    }

    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, RECEIVE_AMOUNT);
}

// A relayed same-txid MWEB body variant cannot remove the active confirmation or credit of an earlier receive.
BOOST_AUTO_TEST_CASE(RelayedMWEBVariantKeepsActiveConfirmation)
{
    static constexpr CAmount RECEIVE_AMOUNT{3000000};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx receive_tx = test::TxBuilder()
        .AddPeginKernel(RECEIVE_AMOUNT)
        .AddOutput(RECEIVE_AMOUNT, SecretKey::Random(), address)
        .Build();
    SaveMWEBCoin(receive_tx.GetOutputs().front().GetOutput().GetOutputID(), RECEIVE_AMOUNT, address);
    CMutableTransaction original = MWEBOnly(receive_tx.GetTransaction());
    original.vout.emplace_back(RECEIVE_AMOUNT, GetScriptForPegin(receive_tx.GetKernels().front().GetKernelID()));
    CWalletTx& mined = AddWalletTx(original, Confirmed(6));
    const uint256 mined_hash = mined.GetHash();

    // The txid of a transaction with a canonical part does not commit to its MWEB body.
    CMutableTransaction variant = original;
    variant.mweb_tx = MWEB::Tx{test::TxBuilder().AddPeginKernel(RECEIVE_AMOUNT).AddOutput(RECEIVE_AMOUNT).Build().GetTransaction()};
    BOOST_CHECK_EQUAL(MakeTransactionRef(variant)->GetHash(), mined_hash);
    BOOST_REQUIRE(m_wallet.AddToWallet(MakeTransactionRef(variant), boost::none, Unconfirmed()));
    BOOST_CHECK(mined.isConfirmed());
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.transactionAddedToMempool(MakeTransactionRef(variant), /* mempool_sequence */ 0);
        m_wallet.transactionRemovedFromMempool(MakeTransactionRef(variant), MemPoolRemovalReason::CONFLICT, /* mempool_sequence */ 0);
    }
    BOOST_CHECK(mined.isConfirmed());
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, RECEIVE_AMOUNT);

    // Disconnecting the confirming block still removes the confirmation.
    const CWalletTx::Confirmation confirm = mined.m_confirm;
    BOOST_REQUIRE(m_wallet.AddToWallet(MakeTransactionRef(original), boost::none, Unconfirmed(), nullptr, /* fFlushOnClose */ false, /* disconnected_block */ true));
    BOOST_CHECK(!mined.isConfirmed());
    BOOST_REQUIRE(m_wallet.AddToWallet(MakeTransactionRef(original), boost::none, confirm));
    BOOST_CHECK(mined.isConfirmed());
}

// v3.3.0 wrote the block of a coin's spend into the entry of a found coin. A rescan puts the block that holds the coin
// there, so that the coin stays when the block of the spend leaves the chain.
BOOST_AUTO_TEST_CASE(ReceiptNamesTheBlockThatHoldsTheCoin)
{
    static constexpr CAmount RECEIVE_AMOUNT{5 * COIN};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx funding = test::TxBuilder()
        .AddPeginKernel(RECEIVE_AMOUNT)
        .AddOutput(RECEIVE_AMOUNT, SecretKey::Random(), address)
        .Build();
    const mw::Hash output_id = funding.GetOutputs().front().GetOutput().GetOutputID();
    const CWalletTx& receipt = AddPartialReceive(output_id, RECEIVE_AMOUNT, address, Confirmed(3));
    const uint256 other_block = receipt.m_confirm.hashBlock;

    const CBlock block = BlockWith({}, funding.GetTransaction());
    BOOST_REQUIRE(block.GetHash() != other_block);
    Connect(block);
    BOOST_CHECK(receipt.isConfirmed());
    BOOST_CHECK_EQUAL(receipt.m_confirm.hashBlock, block.GetHash());
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, RECEIVE_AMOUNT);
}

// Abandoning or conflicting an unmined output copy leaves its separately mined spend confirmed.
BOOST_AUTO_TEST_CASE(RepeatedOutputAbandonAndConflictPreserveConfirmedSpend)
{
    static constexpr CAmount RECEIVE_AMOUNT{4000000};
    static constexpr CAmount FEE{10000};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx funding = test::TxBuilder()
        .AddPeginKernel(RECEIVE_AMOUNT)
        .AddOutput(RECEIVE_AMOUNT, SecretKey::Random(), address)
        .Build();
    const test::TxOutput& output = funding.GetOutputs().front();
    SaveMWEBCoin(output.GetOutput().GetOutputID(), RECEIVE_AMOUNT, address);
    AddWalletTx(MWEBOnly(funding.GetTransaction()), Confirmed(6));

    const test::Tx spend_tx = test::TxBuilder()
        .AddInput(output)
        .AddOutput(RECEIVE_AMOUNT - FEE)
        .AddPlainKernel(FEE)
        .Build();
    CWalletTx& mined_spend = AddWalletTx(MWEBOnly(spend_tx.GetTransaction()), Confirmed(5));

    CMutableTransaction duplicate = MWEBOnly(funding.GetTransaction());
    duplicate.vin.emplace_back(COutPoint{m_tip_hash, 0});
    duplicate.vout.emplace_back(1, ExternalScript());
    CWalletTx& unmined = AddWalletTx(std::move(duplicate), Unconfirmed());
    BOOST_CHECK(m_wallet.AbandonTransaction(unmined.GetHash()));
    BOOST_CHECK(unmined.isAbandoned());
    BOOST_CHECK(mined_spend.isConfirmed());

    CMutableTransaction winner;
    winner.vin.emplace_back(COutPoint{m_tip_hash, 0});
    winner.vout.emplace_back(2, ExternalScript());
    Connect(BlockWith({MakeTransactionRef(winner)}, nullptr));
    BOOST_CHECK(unmined.isConflicted());
    BOOST_CHECK(mined_spend.isConfirmed());
}

// Two payments out of MWEB that spend one coin and create no MWEB output differ only in their kernel. A block confirms
// the one that it holds, and the other one conflicts with it.
BOOST_AUTO_TEST_CASE(PaymentsOutOfMWEBAreToldApartByTheirKernel)
{
    static constexpr CAmount RECEIVE_AMOUNT{3 * COIN};
    static constexpr CAmount FEE{10000};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx funding = test::TxBuilder()
        .AddPeginKernel(RECEIVE_AMOUNT)
        .AddOutput(RECEIVE_AMOUNT, SecretKey::Random(), address)
        .Build();
    const test::TxOutput& output = funding.GetOutputs().front();
    SaveMWEBCoin(output.GetOutput().GetOutputID(), RECEIVE_AMOUNT, address);
    AddWalletTx(MWEBOnly(funding.GetTransaction()), Confirmed(6));

    const test::Tx mined_tx = test::TxBuilder().AddInput(output).AddPegoutKernel(RECEIVE_AMOUNT - FEE, FEE).Build();
    const test::Tx other_tx = test::TxBuilder().AddInput(output).AddPegoutKernel(RECEIVE_AMOUNT - FEE, FEE).Build();
    CWalletTx& mined = AddWalletTx(MWEBOnly(mined_tx.GetTransaction()), Unconfirmed());
    CWalletTx& other = AddWalletTx(MWEBOnly(other_tx.GetTransaction()), Unconfirmed(), /* in_mempool */ true);
    BOOST_REQUIRE(mined.GetHash() != other.GetHash());

    Connect(BlockWith({}, mined_tx.GetTransaction()));
    BOOST_CHECK(mined.isConfirmed());
    BOOST_CHECK(!other.isConfirmed());
    BOOST_CHECK(other.isConflicted());
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, 0);
}

// A payment can be joined with another MWEB transaction on its way into a block. A block that holds the joined one holds
// all of the payment, so a wallet that has both confirms both. What both pay to the wallet is received once, with the one
// that it had first.
BOOST_AUTO_TEST_CASE(JoinedPaymentIsReceivedOnce)
{
    static constexpr CAmount FEE{10000};
    const CScript script = OwnScript();
    const StealthAddress address = NewMWEBAddress();
    const auto add_or_update = [&](const CMutableTransaction& tx, const CWalletTx::Confirmation& confirm) -> const CWalletTx* {
        const CWalletTx* wtx = m_wallet.AddToWallet(MakeTransactionRef(tx), boost::none, confirm);
        BOOST_REQUIRE(wtx);
        return wtx;
    };
    const auto zap = [&](const uint256& hash) {
        std::vector<uint256> remove{hash}, removed;
        WITH_LOCK(m_wallet.cs_wallet, m_wallet.ZapSelectTx(remove, removed));
        BOOST_REQUIRE_EQUAL(removed.size(), 1U);
    };

    // First the payment has a pegout to the wallet and nothing else does. Then it also has a coin for the wallet inside
    // MWEB, and the transaction it is joined with has a pegout to the wallet as well.
    for (const bool more : {false, true}) {
        const std::multiset<CAmount> payment_amounts = more ? std::multiset<CAmount>{6 * COIN, 2 * COIN} : std::multiset<CAmount>{6 * COIN};
        const std::multiset<CAmount> other_amounts = more ? std::multiset<CAmount>{COIN} : std::multiset<CAmount>{};
        test::TxBuilder builder;
        builder.AddInput((more ? 8 : 6) * COIN + FEE).AddPegoutKernel(PegOutCoin{6 * COIN, script}, FEE);
        if (more) builder.AddOutput(2 * COIN, SecretKey::Random(), address);
        const CMutableTransaction payment = MWEBOnly(builder.Build().GetTransaction());
        for (const mw::Hash& output_id : payment.mweb_tx.GetOutputIDs()) {
            SaveMWEBCoin(output_id, 2 * COIN, address);
        }

        // The ID of a transaction without a transparent part is that of its first kernel. The other transaction pays out
        // less, so its kernel is the first of the joined one. The joined one gets the lower ID here: that must not matter.
        CMutableTransaction joined;
        do {
            const PegOutCoin pegout{COIN, more ? script : ExternalScript()};
            const test::Tx other = test::TxBuilder().AddInput(COIN + FEE).AddPegoutKernel(pegout, FEE).Build();
            joined = MWEBOnly(Aggregation::Aggregate({payment.mweb_tx.m_transaction, other.GetTransaction()}));
        } while (!(joined.GetHash() < payment.GetHash()));

        const auto check_received = [&](const CWalletTx* wtx, const std::multiset<CAmount>& expected) {
            std::multiset<CAmount> entries, rows;
            std::list<COutputEntry> received, sent;
            CAmount fee;
            wtx->GetAmounts(received, sent, fee, ISMINE_ALL);
            for (const COutputEntry& entry : received) entries.insert(entry.amount);
            for (const WalletTxRecord& record : History()) {
                if (&record.GetWTX() == wtx) rows.insert(record.credit);
            }
            BOOST_CHECK(entries == expected);
            BOOST_CHECK(rows == expected);
            BOOST_CHECK_EQUAL(Credit(*wtx), std::accumulate(expected.begin(), expected.end(), CAmount{0}));
        };
        std::multiset<CAmount> all_amounts{payment_amounts};
        all_amounts.insert(other_amounts.begin(), other_amounts.end());

        const CWalletTx* const payment_wtx = add_or_update(payment, Unconfirmed());
        check_received(payment_wtx, payment_amounts);
        const CWalletTx* const joined_wtx = add_or_update(joined, Unconfirmed());
        check_received(payment_wtx, payment_amounts);
        check_received(joined_wtx, other_amounts);

        // A block holds the joined one, and with it all of the payment.
        add_or_update(joined, Confirmed(6));
        check_received(payment_wtx, {});
        check_received(joined_wtx, all_amounts);
        add_or_update(payment, Confirmed(6));
        BOOST_CHECK(joined_wtx->isConfirmed());
        BOOST_CHECK(payment_wtx->isConfirmed());
        check_received(payment_wtx, payment_amounts);
        check_received(joined_wtx, other_amounts);

        // Without the first one, the other one takes its place.
        zap(payment.GetHash());
        check_received(joined_wtx, all_amounts);
        zap(joined.GetHash());
        BOOST_CHECK(History().empty());
    }
}

// The wallet has a payment only as part of a joined transaction, and a block holds the payment without the rest of it. The
// payment is then received with the block's HogEx transaction, and the rest of the joined one is still unconfirmed.
BOOST_AUTO_TEST_CASE(PaymentMinedApartIsReceivedWithTheHogEx)
{
    static constexpr CAmount FEE{10000};
    const CScript script = OwnScript();
    const test::Tx payment = test::TxBuilder().AddInput(6 * COIN + FEE).AddPegoutKernel(PegOutCoin{6 * COIN, script}, FEE).Build();
    const test::Tx other = test::TxBuilder().AddInput(COIN + FEE).AddPegoutKernel(PegOutCoin{COIN, script}, FEE).Build();
    const CWalletTx& joined_wtx = AddWalletTx(
        MWEBOnly(Aggregation::Aggregate({payment.GetTransaction(), other.GetTransaction()})), Unconfirmed(), /* in_mempool */ true);

    // Every payment of the history, with the block that confirms it.
    using Payments = std::multiset<std::pair<CAmount, uint256>>;
    const auto payments = [&] {
        Payments result;
        for (const WalletTxRecord& record : History()) result.emplace(record.credit, record.GetWTX().m_confirm.hashBlock);
        return result;
    };
    const Payments unconfirmed{{6 * COIN, uint256()}, {COIN, uint256()}};
    BOOST_CHECK(payments() == unconfirmed);
    BOOST_CHECK_EQUAL(Credit(joined_wtx), 7 * COIN);

    // The second block takes the place of the first one, whose HogEx transaction stays in the wallet.
    for (int i = 0; i < 2; ++i) {
        const CBlock block = BlockWith({}, payment.GetTransaction());
        Connect(block);
        BOOST_CHECK(!joined_wtx.isConfirmed());
        BOOST_CHECK(payments() == (Payments{{6 * COIN, block.GetHash()}, {COIN, uint256()}}));
        BOOST_CHECK_EQUAL(Credit(joined_wtx), COIN);

        m_wallet.blockDisconnected(block, m_tip_height + 1);
        BOOST_CHECK(payments() == unconfirmed);
        BOOST_CHECK_EQUAL(Credit(joined_wtx), 7 * COIN);
    }

    // A block that holds all of the joined transaction confirms it.
    const CBlock block = BlockWith({}, joined_wtx.tx->mweb_tx.m_transaction);
    Connect(block);
    BOOST_CHECK(joined_wtx.isConfirmed());
    BOOST_CHECK(payments() == (Payments{{6 * COIN, block.GetHash()}, {COIN, block.GetHash()}}));
    BOOST_CHECK_EQUAL(Credit(joined_wtx), 7 * COIN);
}

// A wallet that knows a payment only from a block lists it with the block's HogEx transaction. When it sees the payment's own
// transaction after a reorganisation, the payment is listed with that one, also when the same block returns to the chain.
BOOST_AUTO_TEST_CASE(PaymentIsReceivedWithItsOwnTransactionOnceKnown)
{
    static constexpr CAmount FEE{10000};
    const test::Tx payment = test::TxBuilder().AddInput(6 * COIN + FEE).AddPegoutKernel(PegOutCoin{6 * COIN, OwnScript()}, FEE).Build();
    const CBlock block = BlockWith({}, payment.GetTransaction());
    const auto listed_with = [&] {
        const std::vector<WalletTxRecord> history = History();
        BOOST_REQUIRE_EQUAL(history.size(), 1U);
        BOOST_CHECK_EQUAL(history.front().credit, 6 * COIN);
        return history.front().GetWTX().GetHash();
    };

    Connect(block);
    BOOST_CHECK_EQUAL(listed_with(), block.vtx.back()->GetHash());
    m_wallet.blockDisconnected(block, m_tip_height + 1);
    BOOST_CHECK_EQUAL(listed_with(), block.vtx.back()->GetHash());

    const CWalletTx& wtx = AddWalletTx(MWEBOnly(payment.GetTransaction()), Unconfirmed());
    BOOST_CHECK_EQUAL(listed_with(), wtx.GetHash());
    Connect(block);
    BOOST_CHECK(wtx.isConfirmed());
    BOOST_CHECK_EQUAL(listed_with(), wtx.GetHash());
    BOOST_CHECK_EQUAL(Credit(wtx), 6 * COIN);
}

// A payment to the wallet was joined with a peg-in, and a block holds only the transparent part of the joined transaction.
// The payment is then received with its own transaction again.
BOOST_AUTO_TEST_CASE(PaymentOfAnUnminedMWEBPartIsReceivedWithItsOwnTransaction)
{
    static constexpr CAmount PEGOUT_AMOUNT{6 * COIN};
    static constexpr CAmount PEGIN_AMOUNT{4 * COIN};
    static constexpr CAmount FEE{10000};
    const test::Tx payment = test::TxBuilder().AddInput(PEGOUT_AMOUNT + FEE).AddPegoutKernel(PegOutCoin{PEGOUT_AMOUNT, OwnScript()}, FEE).Build();
    const test::Tx pegin = test::TxBuilder().AddPeginKernel(PEGIN_AMOUNT).AddOutput(PEGIN_AMOUNT).Build();

    CMutableTransaction canonical;
    canonical.vin.emplace_back(COutPoint{m_tip_hash, 0});
    canonical.vout.emplace_back(PEGIN_AMOUNT, GetScriptForPegin(pegin.GetKernels().front().GetKernelID()));
    CMutableTransaction joined = canonical;
    joined.mweb_tx = MWEB::Tx{Aggregation::Aggregate({payment.GetTransaction(), pegin.GetTransaction()})};
    const CWalletTx& joined_wtx = AddWalletTx(joined, Unconfirmed(), /* in_mempool */ true);
    const CWalletTx& payment_wtx = AddWalletTx(MWEBOnly(payment.GetTransaction()), Unconfirmed());
    BOOST_CHECK_EQUAL(Credit(joined_wtx), PEGOUT_AMOUNT);
    BOOST_CHECK_EQUAL(Credit(payment_wtx), 0);

    Connect(BlockWith({MakeTransactionRef(canonical)}, pegin.GetTransaction()));
    BOOST_CHECK(!joined_wtx.tx->HasMWEBTx());
    BOOST_CHECK_EQUAL(Credit(joined_wtx), 0);
    BOOST_CHECK_EQUAL(Credit(payment_wtx), PEGOUT_AMOUNT);
}

// A transaction that an earlier version recorded as confirmed in a block that has only its kernel is not confirmed any
// more once the wallet has looked at that block again.
BOOST_AUTO_TEST_CASE(WrongConfirmationIsTakenBackByItsBlock)
{
    static constexpr CAmount REAL_AMOUNT{4 * COIN};
    static constexpr CAmount FAKE_AMOUNT{50 * COIN};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx real_tx = test::TxBuilder()
        .AddPeginKernel(REAL_AMOUNT)
        .AddOutput(REAL_AMOUNT, SecretKey::Random(), address)
        .Build();
    const test::TxOutput fake_output = test::TxOutput::Create(SecretKey::Random(), address, FAKE_AMOUNT);
    const mw::Transaction::CPtr fake_body = mw::Transaction::Create(
        real_tx.GetKernelOffset(),
        real_tx.GetTransaction()->GetStealthOffset(),
        std::vector<Input>{},
        std::vector<Output>{fake_output.GetOutput()},
        real_tx.GetKernels()
    );
    SaveMWEBCoin(real_tx.GetOutputs().front().GetOutput().GetOutputID(), REAL_AMOUNT, address);
    SaveMWEBCoin(fake_output.GetOutput().GetOutputID(), FAKE_AMOUNT, address);

    const CBlock block = BlockWith({}, real_tx.GetTransaction());
    const CWalletTx& fake_wtx = AddWalletTx(MWEBOnly(fake_body), {CWalletTx::Status::CONFIRMED, m_tip_height + 1, block.GetHash(), 0});
    Connect(block);
    BOOST_CHECK(!fake_wtx.isConfirmed());
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, REAL_AMOUNT);
}

// A kernel that is mined with a different output set does not confirm the stored body.
BOOST_AUTO_TEST_CASE(MinedKernelDoesNotConfirmUnminedMWEBBody)
{
    static constexpr CAmount REAL_AMOUNT{4 * COIN};
    static constexpr CAmount FAKE_AMOUNT{50 * COIN};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx real_tx = test::TxBuilder()
        .AddPeginKernel(REAL_AMOUNT)
        .AddOutput(REAL_AMOUNT, SecretKey::Random(), address)
        .Build();
    const mw::Hash real_output_id = real_tx.GetOutputs().front().GetOutput().GetOutputID();

    // The same kernel over an output that is never mined.
    const test::TxOutput fake_output = test::TxOutput::Create(SecretKey::Random(), address, FAKE_AMOUNT);
    const mw::Hash fake_output_id = fake_output.GetOutput().GetOutputID();
    const mw::Transaction::CPtr fake_body = mw::Transaction::Create(
        real_tx.GetKernelOffset(),
        real_tx.GetTransaction()->GetStealthOffset(),
        std::vector<Input>{},
        std::vector<Output>{fake_output.GetOutput()},
        real_tx.GetKernels()
    );
    SaveMWEBCoin(real_output_id, REAL_AMOUNT, address);
    SaveMWEBCoin(fake_output_id, FAKE_AMOUNT, address);
    CWalletTx& fake_wtx = AddWalletTx(MWEBOnly(fake_body), Unconfirmed(), /* in_mempool */ true);
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_untrusted_pending, FAKE_AMOUNT);

    const CBlock block = BlockWith({}, real_tx.GetTransaction());
    Connect(block);

    BOOST_CHECK(!fake_wtx.isConfirmed());
    BOOST_CHECK(!fake_wtx.InMempool());
    const CWalletTx* real_receive = FindByOutput(real_output_id);
    BOOST_REQUIRE(real_receive);
    BOOST_CHECK(real_receive->IsPartialMWEB());
    BOOST_CHECK(real_receive->isConfirmed());
    BOOST_CHECK_EQUAL(real_receive->m_confirm.hashBlock, block.GetHash());
    const CWallet::Balance balance = m_wallet.GetBalance();
    BOOST_CHECK_EQUAL(balance.m_mine_trusted, REAL_AMOUNT);
    BOOST_CHECK_EQUAL(balance.m_mine_untrusted_pending, 0);

    // A rescan of the block reaches the same result.
    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.blockDisconnected(block, m_tip_height + 1);
    }
    BOOST_CHECK(!real_receive->isConfirmed());
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, 0);
    Connect(block);
    BOOST_CHECK(!fake_wtx.isConfirmed());
    BOOST_CHECK(real_receive->isConfirmed());
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, REAL_AMOUNT);
}

// "The whole transaction" and not a part of it: a block with the kernel and one of the two coins of a stored
// transaction confirms that coin, but not the transaction, whose other coin is in no block.
BOOST_AUTO_TEST_CASE(PartlyMinedMWEBBodyIsNotConfirmed)
{
    static constexpr CAmount MINED_AMOUNT{4 * COIN};
    static constexpr CAmount UNMINED_AMOUNT{50 * COIN};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx mined_tx = test::TxBuilder()
        .AddPeginKernel(MINED_AMOUNT)
        .AddOutput(MINED_AMOUNT, SecretKey::Random(), address)
        .Build();
    const Output mined_output = mined_tx.GetOutputs().front().GetOutput();
    const Output unmined_output = test::TxOutput::Create(SecretKey::Random(), address, UNMINED_AMOUNT).GetOutput();
    const mw::Transaction::CPtr stored_body = mw::Transaction::Create(
        mined_tx.GetKernelOffset(),
        mined_tx.GetTransaction()->GetStealthOffset(),
        std::vector<Input>{},
        std::vector<Output>{mined_output, unmined_output},
        mined_tx.GetKernels()
    );
    SaveMWEBCoin(mined_output.GetOutputID(), MINED_AMOUNT, address);
    SaveMWEBCoin(unmined_output.GetOutputID(), UNMINED_AMOUNT, address);
    CWalletTx& stored_wtx = AddWalletTx(MWEBOnly(stored_body), Unconfirmed(), /* in_mempool */ true);
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_untrusted_pending, MINED_AMOUNT + UNMINED_AMOUNT);

    Connect(BlockWith({}, mined_tx.GetTransaction()));

    BOOST_CHECK(!stored_wtx.isConfirmed());
    const CWalletTx* receipt = FindByOutput(mined_output.GetOutputID());
    BOOST_REQUIRE(receipt);
    BOOST_CHECK(receipt->IsPartialMWEB());
    BOOST_CHECK(receipt->isConfirmed());
    const CWallet::Balance balance = m_wallet.GetBalance();
    BOOST_CHECK_EQUAL(balance.m_mine_trusted, MINED_AMOUNT);
    BOOST_CHECK_EQUAL(balance.m_mine_untrusted_pending, 0);
}

// Every wallet transaction carrying a mined kernel is reconciled with the block, not only the first one stored.
BOOST_AUTO_TEST_CASE(SharedKernelIsReconciledForEveryWalletTransaction)
{
    static constexpr CAmount REAL_AMOUNT{4 * COIN};
    static constexpr CAmount FAKE_AMOUNT{50 * COIN};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx real_tx = test::TxBuilder()
        .AddPeginKernel(REAL_AMOUNT)
        .AddOutput(REAL_AMOUNT, SecretKey::Random(), address)
        .Build();
    SaveMWEBCoin(real_tx.GetOutputs().front().GetOutput().GetOutputID(), REAL_AMOUNT, address);
    CWalletTx& real_wtx = AddWalletTx(MWEBOnly(real_tx.GetTransaction()), Unconfirmed(), /* in_mempool */ true);

    // A second transaction reuses the kernel over an output that is never
    // mined, attached to a canonical part that is never mined either. Only
    // the kernel ties it to the block.
    const test::TxOutput fake_output = test::TxOutput::Create(SecretKey::Random(), address, FAKE_AMOUNT);
    SaveMWEBCoin(fake_output.GetOutput().GetOutputID(), FAKE_AMOUNT, address);
    CMutableTransaction fake = MWEBOnly(mw::Transaction::Create(
        real_tx.GetKernelOffset(),
        real_tx.GetTransaction()->GetStealthOffset(),
        std::vector<Input>{},
        std::vector<Output>{fake_output.GetOutput()},
        real_tx.GetKernels()
    ));
    fake.vin.emplace_back(COutPoint{m_tip_hash, 0});
    fake.vout.emplace_back(REAL_AMOUNT, GetScriptForPegin(real_tx.GetKernels().front().GetKernelID()));
    CWalletTx& fake_wtx = AddWalletTx(fake, Unconfirmed(), /* in_mempool */ true);
    BOOST_CHECK(fake_wtx.GetHash() != real_wtx.GetHash());

    const CBlock block = BlockWith({}, real_tx.GetTransaction());
    Connect(block);

    BOOST_CHECK(real_wtx.isConfirmed());
    BOOST_CHECK_EQUAL(real_wtx.m_confirm.hashBlock, block.GetHash());
    BOOST_CHECK(!fake_wtx.isConfirmed());
    BOOST_CHECK(!fake_wtx.InMempool());
    const CWallet::Balance balance = m_wallet.GetBalance();
    BOOST_CHECK_EQUAL(balance.m_mine_trusted, REAL_AMOUNT);
    BOOST_CHECK_EQUAL(balance.m_mine_untrusted_pending, 0);
}

// A stored transaction sharing a mined MWEB body cannot confirm its unmined canonical payment.
BOOST_AUTO_TEST_CASE(SharedMWEBBodyDoesNotConfirmUnminedCanonicalPayment)
{
    static constexpr CAmount PEGIN_AMOUNT{4 * COIN};
    static constexpr CAmount FAKE_AMOUNT{2 * COIN};
    CKey key;
    key.MakeNewKey(true);
    {
        LegacyScriptPubKeyMan* spk_man = m_wallet.GetOrCreateLegacyScriptPubKeyMan();
        LOCK2(m_wallet.cs_wallet, spk_man->cs_KeyStore);
        BOOST_REQUIRE(spk_man->AddKeyPubKey(key, key.GetPubKey()));
    }
    const CScript my_script = GetScriptForDestination(WitnessV0KeyHash(key.GetPubKey()));

    // The body is mined under the sender's own peg-in ...
    const test::Tx body = test::TxBuilder().AddPeginKernel(PEGIN_AMOUNT).AddOutput(PEGIN_AMOUNT).Build();
    const CScript pegin_script = GetScriptForPegin(body.GetKernels().front().GetKernelID());
    CMutableTransaction mined_pegin;
    mined_pegin.vin.emplace_back(COutPoint{m_tip_hash, 0});
    mined_pegin.vout.emplace_back(PEGIN_AMOUNT, pegin_script);

    // ... while the wallet saw it attached to a payment that is never mined.
    CMutableTransaction fake_payment = mined_pegin;
    fake_payment.vin.front().prevout.n = 1;
    fake_payment.vout.emplace_back(FAKE_AMOUNT, my_script);
    fake_payment.mweb_tx = MWEB::Tx{body.GetTransaction()};
    BOOST_CHECK(MakeTransactionRef(fake_payment)->GetHash() != MakeTransactionRef(mined_pegin)->GetHash());
    CWalletTx& fake_wtx = AddWalletTx(fake_payment, Unconfirmed(), /* in_mempool */ true);
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_untrusted_pending, FAKE_AMOUNT);

    Connect(BlockWith({MakeTransactionRef(mined_pegin)}, body.GetTransaction()));

    BOOST_CHECK(!fake_wtx.isConfirmed());
    BOOST_CHECK(!fake_wtx.InMempool());
    const CWallet::Balance balance = m_wallet.GetBalance();
    BOOST_CHECK_EQUAL(balance.m_mine_trusted, 0);
    BOOST_CHECK_EQUAL(balance.m_mine_untrusted_pending, 0);
}

// A block transaction confirms the canonical part of a stored transaction, not an MWEB body the block lacks.
BOOST_AUTO_TEST_CASE(UnminedMWEBBodyIsStrippedFromMinedCanonicalTransaction)
{
    static constexpr CAmount PEGIN_AMOUNT{4 * COIN};
    static constexpr CAmount FAKE_AMOUNT{30 * COIN};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx mined_body = test::TxBuilder().AddPeginKernel(PEGIN_AMOUNT).AddOutput(PEGIN_AMOUNT).Build();
    const test::Tx fake_body = test::TxBuilder()
        .AddPeginKernel(FAKE_AMOUNT)
        .AddOutput(FAKE_AMOUNT, SecretKey::Random(), address)
        .Build();
    const mw::Hash fake_output_id = fake_body.GetOutputs().front().GetOutput().GetOutputID();
    SaveMWEBCoin(fake_output_id, FAKE_AMOUNT, address);

    CMutableTransaction canonical;
    canonical.vin.emplace_back(COutPoint{m_tip_hash, 0});
    canonical.vout.emplace_back(PEGIN_AMOUNT, GetScriptForPegin(mined_body.GetKernels().front().GetKernelID()));
    CMutableTransaction stored = canonical;
    stored.mweb_tx = MWEB::Tx{fake_body.GetTransaction()};
    BOOST_CHECK_EQUAL(MakeTransactionRef(stored)->GetHash(), MakeTransactionRef(canonical)->GetHash());
    CWalletTx& wtx = AddWalletTx(stored, Unconfirmed(), /* in_mempool */ true);
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_untrusted_pending, FAKE_AMOUNT);

    const CBlock block = BlockWith({MakeTransactionRef(canonical)}, mined_body.GetTransaction());
    Connect(block);

    BOOST_CHECK(wtx.isConfirmed());
    BOOST_CHECK_EQUAL(wtx.m_confirm.hashBlock, block.GetHash());
    BOOST_CHECK(!wtx.tx->HasMWEBTx());
    BOOST_CHECK(FindByOutput(fake_output_id) == nullptr);
    const CWallet::Balance balance = m_wallet.GetBalance();
    BOOST_CHECK_EQUAL(balance.m_mine_trusted, 0);
    BOOST_CHECK_EQUAL(balance.m_mine_untrusted_pending, 0);
}

// The wallet stored a payment with an MWEB part that spends a coin of the wallet, and a block holds only the transparent
// part of it: the coin is unspent again, and nothing that the unmined part created is counted.
BOOST_AUTO_TEST_CASE(CoinsOfAnUnminedMWEBPartAreUnspentAgain)
{
    static constexpr CAmount COIN_AMOUNT{3 * COIN};
    static constexpr CAmount PEGIN_AMOUNT{1 * COIN};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx funding = test::TxBuilder()
        .AddPeginKernel(COIN_AMOUNT)
        .AddOutput(COIN_AMOUNT, SecretKey::Random(), address)
        .Build();
    const test::TxOutput& coin = funding.GetOutputs().front();
    SaveMWEBCoin(coin.GetOutput().GetOutputID(), COIN_AMOUNT, address);
    AddWalletTx(MWEBOnly(funding.GetTransaction()), Confirmed(6));

    const test::Tx body = test::TxBuilder()
        .AddInput(coin)
        .AddPeginKernel(PEGIN_AMOUNT)
        .AddOutput(COIN_AMOUNT + PEGIN_AMOUNT, SecretKey::Random(), address)
        .Build();
    SaveMWEBCoin(body.GetOutputs().front().GetOutput().GetOutputID(), COIN_AMOUNT + PEGIN_AMOUNT, address);
    CMutableTransaction pegin = MWEBOnly(body.GetTransaction());
    pegin.vin.emplace_back(COutPoint{m_tip_hash, 0});
    pegin.vout.emplace_back(PEGIN_AMOUNT, GetScriptForPegin(body.GetKernels().front().GetKernelID()));
    const CWalletTx& wtx = AddWalletTx(pegin, Unconfirmed(), /* in_mempool */ true);
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, 0);
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_untrusted_pending, COIN_AMOUNT + PEGIN_AMOUNT);

    CMutableTransaction canonical = pegin;
    canonical.mweb_tx = MWEB::Tx{};
    const test::Tx unrelated = test::TxBuilder().AddPeginKernel(1000).AddOutput(1000).Build();
    Connect(BlockWith({MakeTransactionRef(canonical)}, unrelated.GetTransaction()));
    BOOST_CHECK(wtx.isConfirmed());
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, COIN_AMOUNT);
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_untrusted_pending, 0);
}

// The payment that created a coin was removed from the wallet, and the record of the coin's spend, which the wallet wrote
// while it had the payment, stayed. When the blocks are connected again, the coin and its spend have an entry each, and
// each names the block that holds it.
BOOST_AUTO_TEST_CASE(CoinOfARemovedPaymentIsFoundBesideItsSpend)
{
    static constexpr CAmount RECEIVE_AMOUNT{5 * COIN};
    static constexpr CAmount FEE{10000};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx funding = test::TxBuilder()
        .AddPeginKernel(RECEIVE_AMOUNT)
        .AddOutput(RECEIVE_AMOUNT, SecretKey::Random(), address)
        .Build();
    const test::TxOutput& coin = funding.GetOutputs().front();
    const mw::Hash output_id = coin.GetOutput().GetOutputID();
    SaveMWEBCoin(output_id, RECEIVE_AMOUNT, address);
    BOOST_REQUIRE(m_wallet.AddToWallet(MakeTransactionRef(), boost::make_optional<MWEB::WalletTxInfo>(output_id), Unconfirmed()));

    Connect(BlockWith({}, funding.GetTransaction()));
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, RECEIVE_AMOUNT);

    const test::Tx spend = test::TxBuilder().AddInput(coin).AddPegoutKernel(RECEIVE_AMOUNT - FEE, FEE).Build();
    const CBlock block = BlockWith({}, spend.GetTransaction());
    m_wallet.blockConnected(block, m_tip_height + 2);
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, 0);
    {
        LOCK(m_wallet.cs_wallet);
        size_t records{0};
        for (const auto& entry : m_wallet.mapWallet) {
            if (!entry.second.IsPartialMWEB() || !entry.second.mweb_wtx_info->spent_input) continue;
            ++records;
            BOOST_CHECK_EQUAL(entry.second.m_confirm.hashBlock, block.GetHash());
        }
        BOOST_CHECK_EQUAL(records, 1U);
    }

    m_wallet.blockDisconnected(block, m_tip_height + 2);
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, RECEIVE_AMOUNT);
}

// A block holds a payment without its MWEB part. When the payment leaves the block and is relayed again, the wallet has
// all of it: the MWEB coin that it creates is pending.
BOOST_AUTO_TEST_CASE(RelayedTransactionGetsItsMWEBPartBack)
{
    static constexpr CAmount RECEIVE_AMOUNT{4 * COIN};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx receive_tx = test::TxBuilder()
        .AddPeginKernel(RECEIVE_AMOUNT)
        .AddOutput(RECEIVE_AMOUNT, SecretKey::Random(), address)
        .Build();
    const mw::Hash output_id = receive_tx.GetOutputs().front().GetOutput().GetOutputID();
    SaveMWEBCoin(output_id, RECEIVE_AMOUNT, address);

    CMutableTransaction pegin = MWEBOnly(receive_tx.GetTransaction());
    pegin.vin.emplace_back(COutPoint{m_tip_hash, 0});
    pegin.vout.emplace_back(RECEIVE_AMOUNT, GetScriptForPegin(receive_tx.GetKernels().front().GetKernelID()));
    CMutableTransaction canonical = pegin;
    canonical.mweb_tx = MWEB::Tx{};
    AddWalletTx(canonical, Unconfirmed());
    CWalletTx& wtx = AddWalletTx(pegin, Unconfirmed(), /* in_mempool */ true);
    BOOST_CHECK(wtx.tx->HasMWEBTx());
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_untrusted_pending, RECEIVE_AMOUNT);
}

// A fully mined MWEB transaction is confirmed as a whole, without a separate receive row.
BOOST_AUTO_TEST_CASE(FullyMinedMWEBTransactionIsConfirmedOnce)
{
    static constexpr CAmount RECEIVE_AMOUNT{4 * COIN};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx receive_tx = test::TxBuilder()
        .AddPeginKernel(RECEIVE_AMOUNT)
        .AddOutput(RECEIVE_AMOUNT, SecretKey::Random(), address)
        .Build();
    const mw::Hash output_id = receive_tx.GetOutputs().front().GetOutput().GetOutputID();
    SaveMWEBCoin(output_id, RECEIVE_AMOUNT, address);

    CMutableTransaction pegin = MWEBOnly(receive_tx.GetTransaction());
    pegin.vin.emplace_back(COutPoint{m_tip_hash, 0});
    pegin.vout.emplace_back(RECEIVE_AMOUNT, GetScriptForPegin(receive_tx.GetKernels().front().GetKernelID()));
    CWalletTx& wtx = AddWalletTx(pegin, Unconfirmed(), /* in_mempool */ true);

    CMutableTransaction canonical = pegin;
    canonical.mweb_tx = MWEB::Tx{};
    CMutableTransaction other;
    other.vin.emplace_back(COutPoint{m_tip_hash, 7});
    other.vout.emplace_back(1, ExternalScript());
    const CBlock block = BlockWith({MakeTransactionRef(other), MakeTransactionRef(canonical)}, receive_tx.GetTransaction());
    Connect(block);

    BOOST_CHECK(wtx.isConfirmed());
    BOOST_CHECK_EQUAL(wtx.m_confirm.hashBlock, block.GetHash());
    BOOST_CHECK_EQUAL(wtx.m_confirm.nIndex, 1);
    BOOST_CHECK(wtx.tx->HasMWEBTx());
    BOOST_CHECK(FindByOutput(output_id) == &wtx);
    BOOST_CHECK_EQUAL(WITH_LOCK(m_wallet.cs_wallet, return m_wallet.mapWallet.size()), 1U);
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, RECEIVE_AMOUNT);

    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.blockDisconnected(block, m_tip_height + 1);
    }
    BOOST_CHECK(!wtx.isConfirmed());
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, 0);
}

// A spend the wallet only learns about from a block disappears with that block, releasing the coin it spent.
BOOST_AUTO_TEST_CASE(DisconnectedPartialMWEBSpendIsErased)
{
    static constexpr CAmount RECEIVE_AMOUNT{3 * COIN};
    static constexpr CAmount FEE{10000};
    const StealthAddress address = NewMWEBAddress();
    const test::Tx funding = test::TxBuilder()
        .AddPeginKernel(RECEIVE_AMOUNT)
        .AddOutput(RECEIVE_AMOUNT, SecretKey::Random(), address)
        .Build();
    const test::TxOutput& output = funding.GetOutputs().front();
    const mw::Hash output_id = output.GetOutput().GetOutputID();
    SaveMWEBCoin(output_id, RECEIVE_AMOUNT, address);
    AddWalletTx(MWEBOnly(funding.GetTransaction()), Confirmed(6));
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, RECEIVE_AMOUNT);
    const size_t wallet_txs = WITH_LOCK(m_wallet.cs_wallet, return m_wallet.mapWallet.size());

    // The coin is spent by a transaction this wallet never saw, to an address it does not own.
    const test::Tx spend_tx = test::TxBuilder()
        .AddInput(output)
        .AddOutput(RECEIVE_AMOUNT - FEE)
        .AddPlainKernel(FEE)
        .Build();
    const CBlock block = BlockWith({}, spend_tx.GetTransaction());
    Connect(block);

    BOOST_CHECK(WITH_LOCK(m_wallet.cs_wallet, return m_wallet.IsSpent(output_id)));
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, 0);
    BOOST_CHECK_EQUAL(WITH_LOCK(m_wallet.cs_wallet, return m_wallet.mapWallet.size()), wallet_txs + 1);

    {
        LOCK(m_wallet.cs_wallet);
        m_wallet.blockDisconnected(block, m_tip_height + 1);
    }
    BOOST_CHECK(!WITH_LOCK(m_wallet.cs_wallet, return m_wallet.IsSpent(output_id)));
    BOOST_CHECK_EQUAL(WITH_LOCK(m_wallet.cs_wallet, return m_wallet.mapWallet.size()), wallet_txs);
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, RECEIVE_AMOUNT);

    // Reconnecting the block records the spend again.
    Connect(block);
    BOOST_CHECK(WITH_LOCK(m_wallet.cs_wallet, return m_wallet.IsSpent(output_id)));
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_trusted, 0);
}

// The cases MinedKernelDoesNotConfirmUnminedMWEBBody and UnminedMWEBBodyIsStrippedFromMinedCanonicalTransaction
// with two valid MWEB transactions: each passes the checks that a node makes of a transaction on its own
// (signatures, range proofs, the kernel sum and the stealth sum). A kernel commits to neither the inputs nor the
// outputs of its transaction, so two valid transactions can share one; the wallet counts only the one that a block
// holds.
static mw::Transaction::CPtr SameKernelOtherOutput(const test::Tx& mined, const SecretKey& mined_sender, const SecretKey& other_sender, const test::TxOutput& other_output)
{
    const BlindingFactor kernel_offset = Blinds()
        .Add(mined.GetKernelOffset())
        .Sub(mined.GetOutputs().front().GetBlind())
        .Add(other_output.GetBlind())
        .Total();
    const BlindingFactor stealth_offset = Blinds()
        .Add(mined.GetStealthOffset())
        .Sub(mined_sender)
        .Add(other_sender)
        .Total();
    return mw::Transaction::Create(
        kernel_offset,
        stealth_offset,
        mined.GetTransaction()->GetInputs(),
        std::vector<Output>{other_output.GetOutput()},
        mined.GetKernels()
    );
}

// Two transactions inside MWEB with one input and one kernel: the wallet has the one that pays it, and the block
// holds the other one.
BOOST_AUTO_TEST_CASE(ValidTransactionSharingMinedKernelIsNotConfirmed)
{
    static constexpr CAmount AMOUNT{4 * COIN};
    static constexpr CAmount FEE{10000};
    const StealthAddress wallet_address = NewMWEBAddress();
    const SecretKey mined_sender = SecretKey::Random();
    const test::Tx mined_tx = test::TxBuilder()
        .AddInput(AMOUNT + FEE)
        .AddOutput(AMOUNT, mined_sender, NewMWEBAddress())
        .AddPlainKernel(FEE)
        .Build();
    const SecretKey shown_sender = SecretKey::Random();
    const test::TxOutput shown_output = test::TxOutput::Create(shown_sender, wallet_address, AMOUNT);
    const mw::Transaction::CPtr shown_body = SameKernelOtherOutput(mined_tx, mined_sender, shown_sender, shown_output);

    // Both are valid on their own, and they are two transactions with one kernel and one input.
    BOOST_REQUIRE_NO_THROW(mined_tx.GetTransaction()->Validate());
    BOOST_REQUIRE_NO_THROW(shown_body->Validate());
    const MWEB::Tx mined_mweb{mined_tx.GetTransaction()};
    const MWEB::Tx shown_mweb{shown_body};
    BOOST_REQUIRE(mined_mweb.GetKernelIDs() == shown_mweb.GetKernelIDs());
    BOOST_REQUIRE(mined_mweb.GetSpentIDs() == shown_mweb.GetSpentIDs());
    BOOST_REQUIRE(mined_mweb.GetOutputIDs() != shown_mweb.GetOutputIDs());

    SaveMWEBCoin(shown_output.GetOutputID(), AMOUNT, wallet_address);
    CWalletTx& shown_wtx = AddWalletTx(MWEBOnly(shown_body), Unconfirmed(), /* in_mempool */ true);
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_untrusted_pending, AMOUNT);

    Connect(BlockWith({}, mined_tx.GetTransaction()));

    // The block does not hold the output that pays the wallet.
    BOOST_CHECK(!shown_wtx.isConfirmed());
    const CWallet::Balance balance = m_wallet.GetBalance();
    BOOST_CHECK_EQUAL(balance.m_mine_trusted, 0);
    BOOST_CHECK_EQUAL(balance.m_mine_untrusted_pending, 0);
}

// A peg-in: both transactions have the same transparent part, and so the same transaction id.
BOOST_AUTO_TEST_CASE(ValidPeginSharingMinedKernelIsNotCredited)
{
    static constexpr CAmount AMOUNT{4 * COIN};
    const StealthAddress wallet_address = NewMWEBAddress();
    const SecretKey mined_sender = SecretKey::Random();
    const test::Tx mined_body = test::TxBuilder()
        .AddPeginKernel(AMOUNT)
        .AddOutput(AMOUNT, mined_sender, NewMWEBAddress())
        .Build();
    const SecretKey shown_sender = SecretKey::Random();
    const test::TxOutput shown_output = test::TxOutput::Create(shown_sender, wallet_address, AMOUNT);
    const mw::Transaction::CPtr shown_body = SameKernelOtherOutput(mined_body, mined_sender, shown_sender, shown_output);
    BOOST_REQUIRE_NO_THROW(mined_body.GetTransaction()->Validate());
    BOOST_REQUIRE_NO_THROW(shown_body->Validate());

    CMutableTransaction canonical;
    canonical.vin.emplace_back(COutPoint{m_tip_hash, 0});
    canonical.vout.emplace_back(AMOUNT, GetScriptForPegin(mined_body.GetKernels().front().GetKernelID()));
    CMutableTransaction shown = canonical;
    shown.mweb_tx = MWEB::Tx{shown_body};
    CMutableTransaction mined = canonical;
    mined.mweb_tx = MWEB::Tx{mined_body.GetTransaction()};
    BOOST_REQUIRE_EQUAL(MakeTransactionRef(shown)->GetHash(), MakeTransactionRef(mined)->GetHash());

    SaveMWEBCoin(shown_output.GetOutputID(), AMOUNT, wallet_address);
    AddWalletTx(shown, Unconfirmed(), /* in_mempool */ true);
    BOOST_CHECK_EQUAL(m_wallet.GetBalance().m_mine_untrusted_pending, AMOUNT);

    Connect(BlockWith({MakeTransactionRef(canonical)}, mined_body.GetTransaction()));

    // The wallet's coin is not in the block: nothing may be counted as confirmed.
    const CWallet::Balance balance = m_wallet.GetBalance();
    BOOST_CHECK_EQUAL(balance.m_mine_trusted, 0);
    BOOST_CHECK_EQUAL(balance.m_mine_untrusted_pending, 0);
}

BOOST_AUTO_TEST_SUITE_END()
