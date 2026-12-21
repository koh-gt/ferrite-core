// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <coins.h>
#include <consensus/validation.h>
#include <key.h>
#include <miner.h>
#include <mweb/mweb_node.h>
#include <pow.h>
#include <script/interpreter.h>
#include <script/standard.h>
#include <test/util/setup_common.h>
#include <txmempool.h>
#include <util/time.h>
#include <validation.h>

#include <test_framework/TxBuilder.h>

#include <boost/test/unit_test.hpp>

#include <string>
#include <utility>
#include <vector>

namespace {

struct MWEBMiningSetup : public TestChain100Setup {
    static constexpr CAmount FEE{COIN / 100};

    CScript m_script{CScript() << ToByteVector(coinbaseKey.GetPubKey()) << OP_CHECKSIG};

    //! A transaction without a transparent part.
    static CTransactionRef MWEBOnly(const mw::Transaction::CPtr& tx)
    {
        CMutableTransaction mtx;
        mtx.nVersion = 2;
        mtx.mweb_tx = MWEB::Tx{tx};
        return MakeTransactionRef(std::move(mtx));
    }

    //! Pays an input of a mined MWEB coin to a script.
    static test::Tx PegOutTo(const test::TxOutput& coin, const CScript& script)
    {
        return test::TxBuilder().AddInput(coin).AddPegoutKernel(PegOutCoin(coin.GetAmount() - FEE, script), FEE).Build();
    }

    //! Pegs in the first mature coinbase, as `coins` equal MWEB coins; the transparent part pays the fee.
    CTransactionRef PegIn(int coins, CAmount value, std::vector<test::TxOutput>& outputs)
    {
        test::TxBuilder builder;
        builder.AddPeginKernel(coins * value);
        for (int i = 0; i < coins; ++i) builder.AddOutput(value);
        const test::Tx pegin = builder.Build();
        outputs = pegin.GetOutputs();
        return Spend(m_coinbase_txns.at(0), 0, FEE, &pegin, coins * value);
    }

    //! Spends output `n` of `from`, which pays to m_script, and pays what is left after the fee to m_script again. With
    //! `pegin`, that is the MWEB part, and `amount` goes to its pegin kernel.
    CTransactionRef Spend(const CTransactionRef& from, uint32_t n, CAmount fee, const test::Tx* pegin = nullptr, CAmount amount = 0)
    {
        CMutableTransaction tx;
        tx.nVersion = 2;
        tx.vin.emplace_back(COutPoint(from->GetHash(), n));
        tx.vout.emplace_back(from->vout.at(n).nValue - amount - fee, m_script);
        if (pegin) {
            tx.vout.emplace_back(amount, GetScriptForPegin(pegin->GetKernels().front().GetKernelID()));
            tx.mweb_tx = MWEB::Tx{pegin->GetTransaction()};
        }
        std::vector<unsigned char> signature;
        BOOST_REQUIRE(coinbaseKey.Sign(SignatureHash(m_script, tx, 0, SIGHASH_ALL, 0, SigVersion::BASE), signature));
        signature.push_back((unsigned char)SIGHASH_ALL);
        tx.vin[0].scriptSig = CScript() << signature;
        return MakeTransactionRef(std::move(tx));
    }

    TxValidationState Accept(const CTransactionRef& tx)
    {
        LOCK(cs_main);
        TxValidationState state;
        AcceptToMemoryPool(*m_node.mempool, state, tx, nullptr /* plTxnReplaced */, true /* bypass_limits */);
        return state;
    }

    //! The block that the memory pool gives a miner.
    CBlock Template() { return BlockAssembler(*m_node.mempool, Params()).CreateNewBlock(m_script)->block; }

    //! Mines that block, or the one of an earlier moment, and makes it the tip.
    CBlock Mine() { return Mine(Template()); }
    CBlock Mine(CBlock block)
    {
        unsigned int extra_nonce = 0;
        WITH_LOCK(cs_main, IncrementExtraNonce(&block, ::ChainActive().Tip(), extra_nonce));
        while (!CheckProofOfWork(block.GetPoWHash(), block.nBits, Params().GetConsensus())) ++block.nNonce;
        BOOST_REQUIRE(m_node.chainman->ProcessNewBlock(Params(), std::make_shared<const CBlock>(block), true, nullptr));
        BOOST_REQUIRE(WITH_LOCK(cs_main, return ::ChainActive().Tip()->GetBlockHash()) == block.GetHash());
        return block;
    }

    //! Brings the chain to its first MWEB block, which pegs in `coins` MWEB coins of one coin each.
    std::vector<test::TxOutput> MineCoins(int coins)
    {
        while (WITH_LOCK(cs_main, return ::ChainActive().Height()) < 431) CreateAndProcessBlock({}, m_script);
        std::vector<test::TxOutput> outputs;
        BOOST_REQUIRE_EQUAL(Accept(PegIn(coins, COIN, outputs)).ToString(), "Valid");
        Mine();
        BOOST_REQUIRE_EQUAL(m_node.mempool->size(), 0U);
        return outputs;
    }
};

constexpr CAmount MWEBMiningSetup::FEE;

} // namespace

BOOST_FIXTURE_TEST_SUITE(mweb_mining_tests, MWEBMiningSetup)

// A pegout to a pegin script fits in no block: the block's HogEx would have a pegin output. The mempool refuses it, and
// a block template that finds one all the same is made without it.
BOOST_AUTO_TEST_CASE(pegout_to_pegin_script)
{
    const std::vector<test::TxOutput> coins = MineCoins(2);
    const std::vector<unsigned char> program(32, 0x07);
    const CScript pegin_script = CScript() << OP_9 << program;
    const CTransactionRef bad = MWEBOnly(PegOutTo(coins[0], pegin_script).GetTransaction());
    const TxValidationState state = Accept(bad);
    BOOST_CHECK_EQUAL(state.GetRejectReason(), "mweb-pegout-pegin-script");
    // Not a result that punishes the peer (MaybePunishNodeForTx): earlier versions accept and relay the transaction.
    BOOST_CHECK(state.GetResult() == TxValidationResult::TX_RECENT_CONSENSUS_CHANGE);
    BOOST_CHECK_EQUAL(m_node.mempool->size(), 0U);

    // The script is looked at before the signatures and range proofs, which cost much more to check: a transaction
    // that would fail them is refused for its script, while one with another script is refused for its sums.
    const auto with_wrong_offset = [](const test::Tx& tx) {
        const mw::Transaction::CPtr& mweb = tx.GetTransaction();
        return MWEBOnly(mw::Transaction::Create(BlindingFactor::Random(), mweb->GetStealthOffset(), mweb->GetInputs(), mweb->GetOutputs(), mweb->GetKernels()));
    };
    BOOST_CHECK_EQUAL(Accept(with_wrong_offset(PegOutTo(coins[0], pegin_script))).GetRejectReason(), "mweb-pegout-pegin-script");
    BOOST_CHECK_EQUAL(Accept(with_wrong_offset(PegOutTo(coins[0], m_script))).GetRejectReason(), "bad-mweb-txn");

    // Other scripts are paid, among them the one nearest to a pegin's.
    const CScript other_script = CScript() << OP_9 << std::vector<unsigned char>(31, 0x07);
    const CTransactionRef good = MWEBOnly(PegOutTo(coins[1], other_script).GetTransaction());
    BOOST_CHECK_EQUAL(Accept(good).ToString(), "Valid");

    // Put into the mempool past the check, the transaction is left out of the block, and the other one is in it.
    {
        LOCK2(cs_main, m_node.mempool->cs);
        TestMemPoolEntryHelper entry;
        m_node.mempool->addUnchecked(entry.Fee(FEE).Time(GetTime()).FromTx(bad));
    }
    const CBlock block = Mine();
    BOOST_REQUIRE(block.vtx.back()->IsHogEx());
    BOOST_REQUIRE_EQUAL(block.vtx.back()->vout.size(), 2U);
    BOOST_CHECK(block.vtx.back()->vout[1].scriptPubKey == other_script);
    BOOST_CHECK(!m_node.mempool->exists(good->GetHash()));
}

// The other script form that MWEB reserves, that of the HogEx's first output (witness version 8, 32 bytes), is no
// obstacle as a pegout script: only the first output of a HogEx is read as the MWEB's balance, and the next HogEx
// spends only that one. The pegout is mined as an ordinary pegout output.
BOOST_AUTO_TEST_CASE(pegout_to_hogaddr_script)
{
    const std::vector<test::TxOutput> coins = MineCoins(1);
    const CScript hogaddr_form = CScript() << OP_8 << std::vector<unsigned char>(32, 0x07);
    BOOST_REQUIRE(hogaddr_form.IsMWEBHogAddr(nullptr));
    BOOST_CHECK_EQUAL(Accept(MWEBOnly(PegOutTo(coins[0], hogaddr_form).GetTransaction())).ToString(), "Valid");

    const CBlock block = Mine();
    BOOST_CHECK_EQUAL(m_node.mempool->size(), 0U);
    const CTransactionRef& hogex = block.vtx.back();
    BOOST_REQUIRE(hogex->IsHogEx());
    BOOST_REQUIRE_EQUAL(hogex->vout.size(), 2U);
    BOOST_CHECK(hogex->vout[0].scriptPubKey.IsMWEBHogAddr(nullptr));
    BOOST_CHECK(hogex->vout[0].scriptPubKey != hogaddr_form);
    BOOST_CHECK(hogex->vout[1].scriptPubKey == hogaddr_form);
    BOOST_CHECK_EQUAL(hogex->vout[1].nValue, COIN - FEE);

    // The next block's HogEx spends the first output, and the pegout stays in the coin set as a pegout.
    const CBlock next = Mine();
    BOOST_REQUIRE(next.vtx.back()->IsHogEx());
    BOOST_REQUIRE_EQUAL(next.vtx.back()->vin.size(), 1U);
    BOOST_CHECK(next.vtx.back()->vin[0].prevout == COutPoint(hogex->GetHash(), 0));
    LOCK(cs_main);
    const Coin& coin = ::ChainstateActive().CoinsTip().AccessCoin(COutPoint(hogex->GetHash(), 1));
    BOOST_CHECK(!coin.IsSpent());
    BOOST_CHECK(coin.IsPegout());
    BOOST_CHECK(coin.out.scriptPubKey == hogaddr_form);
}

BOOST_AUTO_TEST_SUITE_END()
