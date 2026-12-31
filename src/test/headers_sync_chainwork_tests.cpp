// Copyright (c) 2022 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <arith_uint256.h>
#include <chain.h>
#include <chainparams.h>
#include <consensus/params.h>
#include <headerssync.h>
#include <pow.h>
#include <test/util/setup_common.h>
#include <util/time.h>
#include <validation.h>

#include <deque>
#include <functional>
#include <memory>
#include <vector>

#include <boost/test/unit_test.hpp>

namespace {

/** A chain of headers made with the consensus difficulty function, with its own block index
 *  entries (not stored anywhere), for feeding to HeadersSyncState. */
struct GeneratedChain {
    std::deque<uint256> hashes;
    std::deque<CBlockIndex> index; //!< index[0] is the genesis block
    std::vector<CBlockHeader> headers; //!< the headers after genesis

    const CBlockIndex* Start() const { return &index.front(); }
    const CBlockIndex* Tip() const { return &index.back(); }

    explicit GeneratedChain(const CBlockHeader& genesis)
    {
        Add(genesis, nullptr);
    }

    void Add(const CBlockHeader& header, CBlockIndex* prev)
    {
        hashes.push_back(header.GetHash());
        index.emplace_back(header);
        CBlockIndex& entry = index.back();
        entry.phashBlock = &hashes.back();
        entry.pprev = prev;
        entry.nHeight = prev ? prev->nHeight + 1 : 0;
        entry.nChainWork = (prev ? prev->nChainWork : arith_uint256(0)) + GetBlockProof(entry);
        entry.BuildSkip();
    }

    /** Add count headers. next_time gives the time of the next header from the one before it. */
    void Extend(const Consensus::Params& consensus, int count, uint32_t merkle_seed,
                const std::function<uint32_t(const CBlockIndex&)>& next_time)
    {
        for (int i = 0; i < count; ++i) {
            CBlockIndex* prev = &index.back();
            CBlockHeader header;
            header.nVersion = 0x20000000;
            header.hashPrevBlock = prev->GetBlockHash();
            header.hashMerkleRoot = ArithToUint256(arith_uint256(merkle_seed) << 32 | arith_uint256(prev->nHeight + 1));
            header.nTime = next_time(*prev);
            header.nBits = GetNextWorkRequired(prev, &header, consensus);
            header.nNonce = 0;
            headers.push_back(header);
            Add(header, prev);
        }
    }
};

/** Times that keep the difficulty well above the minimum: fast blocks while the target is above
 *  powLimit >> 16, slow ones once it is below powLimit >> 24, normal ones in between, with a step
 *  back in time now and then. */
std::function<uint32_t(const CBlockIndex&)> BandedTimes(const Consensus::Params& consensus)
{
    const arith_uint256 pow_limit = UintToArith256(consensus.powLimit);
    return [pow_limit](const CBlockIndex& prev) -> uint32_t {
        arith_uint256 target;
        target.SetCompact(prev.nBits);
        uint32_t spacing = 60;
        if (target > (pow_limit >> 16)) spacing = 15;
        if (target < (pow_limit >> 24)) spacing = 240;
        if (prev.nHeight % 97 == 50) return prev.nTime - 30;
        return prev.nTime + spacing + (prev.nHeight % 7);
    };
}

std::unique_ptr<HeadersSyncState> NewSync(const Consensus::Params& consensus, const CBlockIndex* start, const arith_uint256& work)
{
    return std::make_unique<HeadersSyncState>(0, consensus, start, work);
}

/** Feed headers in messages of 2000, as a peer does, until the phase in progress ends. Return
 *  false if a message fails; add the headers released for acceptance to released. */
bool Feed(HeadersSyncState& sync, const std::vector<CBlockHeader>& headers, std::vector<CBlockHeader>& released)
{
    for (size_t pos = 0; pos < headers.size(); pos += 2000) {
        const auto before = sync.GetState();
        if (before == HeadersSyncState::State::FINAL) break;
        const size_t end = std::min(headers.size(), pos + 2000);
        const std::vector<CBlockHeader> message(headers.begin() + pos, headers.begin() + end);
        const bool continued = sync.IsContinuedBy(message.front());
        const auto result = sync.ProcessNextHeaders(message, /* full_headers_message= */ true);
        BOOST_CHECK(continued || !result.success);
        released.insert(released.end(), result.pow_validated_headers.begin(), result.pow_validated_headers.end());
        if (!result.success) return false;
        // On reaching the work, the sync starts again from the chain start.
        if (before == HeadersSyncState::State::PRESYNC && sync.GetState() != HeadersSyncState::State::PRESYNC) break;
    }
    return true;
}

/** The headers of the chain after the given height. */
std::vector<CBlockHeader> HeadersAfter(const GeneratedChain& chain, int height)
{
    return std::vector<CBlockHeader>(chain.headers.begin() + height, chain.headers.end());
}

/** Run a whole sync of the chain from the given height, both phases, and check that every header
 *  after it is released. */
void CheckWholeSync(const Consensus::Params& consensus, const GeneratedChain& chain, int start_height)
{
    const std::vector<CBlockHeader> headers = HeadersAfter(chain, start_height);
    auto sync = NewSync(consensus, &chain.index[start_height], chain.Tip()->nChainWork);
    std::vector<CBlockHeader> released;
    BOOST_REQUIRE(Feed(*sync, headers, released));
    BOOST_REQUIRE(sync->GetState() == HeadersSyncState::State::REDOWNLOAD);
    BOOST_CHECK(released.empty());
    BOOST_REQUIRE(Feed(*sync, headers, released));
    BOOST_CHECK(sync->GetState() == HeadersSyncState::State::FINAL);
    BOOST_REQUIRE_EQUAL(released.size(), headers.size());
    for (size_t i = 0; i < released.size(); ++i) {
        if (released[i].GetHash() != headers[i].GetHash()) {
            BOOST_ERROR("released header " << i << " differs");
            break;
        }
    }
}

/** A copy of the headers with the target of the header at the given position halved (twice the
 *  difficulty) and the headers after it linked to it again, so that only its difficulty is wrong. */
std::vector<CBlockHeader> WithChangedBits(std::vector<CBlockHeader> headers, size_t pos)
{
    arith_uint256 target;
    target.SetCompact(headers[pos].nBits);
    target >>= 1;
    headers[pos].nBits = target.GetCompact();
    for (size_t i = pos + 1; i < headers.size(); ++i) {
        headers[i].hashPrevBlock = headers[i - 1].GetHash();
    }
    return headers;
}

/** Check that a presync from the given height stops at the header at pos (counted from the
 *  start), whose difficulty is changed, and releases nothing. */
void CheckPresyncRefuses(const Consensus::Params& consensus, const GeneratedChain& chain, int start_height, size_t pos)
{
    const std::vector<CBlockHeader> headers = WithChangedBits(HeadersAfter(chain, start_height), pos);
    auto sync = NewSync(consensus, &chain.index[start_height], chain.Tip()->nChainWork);
    std::vector<CBlockHeader> released;
    BOOST_CHECK_MESSAGE(!Feed(*sync, headers, released), "presync from " << start_height << ", header " << pos);
    BOOST_CHECK(released.empty());
    BOOST_CHECK(sync->GetState() == HeadersSyncState::State::FINAL);
    BOOST_CHECK(sync->GetPresyncHeight() == 0); // the state was cleared
}

/** Check that, after an honest presync from the given height, a redownload whose header at pos
 *  has a changed difficulty stops there, and that nothing at or above it was released. */
void CheckRedownloadRefuses(const Consensus::Params& consensus, const GeneratedChain& chain, int start_height, size_t pos)
{
    const std::vector<CBlockHeader> headers = HeadersAfter(chain, start_height);
    auto sync = NewSync(consensus, &chain.index[start_height], chain.Tip()->nChainWork);
    std::vector<CBlockHeader> released;
    BOOST_REQUIRE(Feed(*sync, headers, released));
    BOOST_REQUIRE(sync->GetState() == HeadersSyncState::State::REDOWNLOAD);
    BOOST_CHECK_MESSAGE(!Feed(*sync, WithChangedBits(headers, pos), released), "redownload from " << start_height << ", header " << pos);
    BOOST_CHECK(sync->GetState() == HeadersSyncState::State::FINAL);
    BOOST_CHECK(released.size() <= pos);
    for (size_t i = 0; i < released.size(); ++i) {
        if (released[i].GetHash() != headers[i].GetHash()) {
            BOOST_ERROR("released header " << i << " differs");
            break;
        }
    }
}

} // namespace

BOOST_FIXTURE_TEST_SUITE(headers_sync_chainwork_tests, BasicTestingSetup)

// In this test, we construct two sets of headers from genesis, one with
// sufficient proof of work and one without.
// 1. We deliver the first set of headers and verify that the headers sync state
//    updates to the REDOWNLOAD phase successfully.
// 2. Then we deliver the second set of headers and verify that they fail
//    processing (presumably due to commitments not matching).
// 3. Finally, we verify that repeating with the first set of headers in both
//    phases is successful.
BOOST_AUTO_TEST_CASE(headers_sync_state)
{
    const auto chainparams = CreateChainParams(*m_node.args, CBaseChainParams::REGTEST);
    const Consensus::Params& consensus = chainparams->GetConsensus();
    const auto one_second = [](const CBlockIndex& prev) -> uint32_t { return prev.nTime + 1; };

    const int target_blocks = 15000;
    GeneratedChain first(chainparams->GenesisBlock());
    first.Extend(consensus, target_blocks - 1, 0, one_second);
    GeneratedChain second(chainparams->GenesisBlock());
    second.Extend(consensus, target_blocks - 2, 1, one_second);
    const std::vector<CBlockHeader>& first_chain = first.headers;
    const std::vector<CBlockHeader>& second_chain = second.headers;
    const arith_uint256 chain_work = first.Tip()->nChainWork;
    BOOST_REQUIRE(second.Tip()->nChainWork < chain_work);

    std::vector<CBlockHeader> headers_batch;

    // Feed the first chain to HeadersSyncState, by delivering 1 header
    // initially and then the rest.
    headers_batch.insert(headers_batch.end(), std::next(first_chain.begin()), first_chain.end());

    auto hss = NewSync(consensus, first.Start(), chain_work);
    (void)hss->ProcessNextHeaders({first_chain.front()}, true);
    // Pretend the first header is still "full", so we don't abort.
    auto result = hss->ProcessNextHeaders(headers_batch, true);

    // This chain should look valid, and we should have met the proof-of-work
    // requirement.
    BOOST_CHECK(result.success);
    BOOST_CHECK(result.request_more);
    BOOST_CHECK(hss->GetState() == HeadersSyncState::State::REDOWNLOAD);

    // Try to sneakily feed back the second chain.
    result = hss->ProcessNextHeaders(second_chain, true);
    BOOST_CHECK(!result.success); // foiled!
    BOOST_CHECK(hss->GetState() == HeadersSyncState::State::FINAL);
    BOOST_CHECK(!hss->IsContinuedBy(first_chain.front()));

    // Now try again, this time feeding the first chain twice.
    hss = NewSync(consensus, first.Start(), chain_work);
    (void)hss->ProcessNextHeaders(first_chain, true);
    BOOST_CHECK(hss->GetState() == HeadersSyncState::State::REDOWNLOAD);
    // The second pass goes on from the chain start.
    BOOST_CHECK(hss->IsContinuedBy(first_chain.front()));
    BOOST_CHECK(!hss->IsContinuedBy(first_chain.back()));

    result = hss->ProcessNextHeaders(first_chain, true);
    BOOST_CHECK(result.success);
    BOOST_CHECK(!result.request_more);
    // All headers should be ready for acceptance:
    BOOST_CHECK(result.pow_validated_headers.size() == first_chain.size());
    // Nothing left for the sync logic to do:
    BOOST_CHECK(hss->GetState() == HeadersSyncState::State::FINAL);

    // Finally, verify that just trying to process the second chain would not
    // succeed (too little work)
    hss = NewSync(consensus, first.Start(), chain_work);
    BOOST_CHECK(hss->GetState() == HeadersSyncState::State::PRESYNC);
    BOOST_CHECK(hss->IsContinuedBy(second_chain[0]));
    BOOST_CHECK(!hss->IsContinuedBy(second_chain[1]));
     // Pretend just the first message is "full", so we don't abort.
    (void)hss->ProcessNextHeaders({second_chain.front()}, true);
    BOOST_CHECK(hss->GetState() == HeadersSyncState::State::PRESYNC);
    BOOST_CHECK(!hss->IsContinuedBy(second_chain[0]));
    BOOST_CHECK(hss->IsContinuedBy(second_chain[1]));

    headers_batch.clear();
    headers_batch.insert(headers_batch.end(), std::next(second_chain.begin(), 1), second_chain.end());
    // Tell the sync logic that the headers message was not full, implying no
    // more headers can be requested. For a low-work-chain, this should causes
    // the sync to end with no headers for acceptance.
    result = hss->ProcessNextHeaders(headers_batch, false);
    BOOST_CHECK(hss->GetState() == HeadersSyncState::State::FINAL);
    BOOST_CHECK(result.pow_validated_headers.empty());
    BOOST_CHECK(!result.request_more);
    // Nevertheless, no validation errors should have been detected with the
    // chain:
    BOOST_CHECK(result.success);
}

// The window covers what the difficulty functions read on every network: Ferrite's 10-block
// retarget, KGW's 70 blocks and DGW's 24.
BOOST_AUTO_TEST_CASE(difficulty_window_size)
{
    for (const auto& name : {CBaseChainParams::MAIN, CBaseChainParams::TESTNET, CBaseChainParams::SIGNET, CBaseChainParams::REGTEST}) {
        const auto chainparams = CreateChainParams(*m_node.args, name);
        const Consensus::Params& consensus = chainparams->GetConsensus();
        const int lookback = GetNextWorkRequiredLookback(consensus);
        BOOST_CHECK_EQUAL(lookback, 70);
        BOOST_CHECK_GE(lookback, consensus.DifficultyAdjustmentInterval());
        BOOST_CHECK_GE(lookback, 24 - 1);
    }
}

// The window keeps the newest entries linked to each other, the oldest one linked to the chain
// start until it is full, and no link to a dropped entry.
BOOST_AUTO_TEST_CASE(difficulty_window_links)
{
    const auto chainparams = CreateChainParams(*m_node.args, CBaseChainParams::MAIN);
    const Consensus::Params& consensus = chainparams->GetConsensus();
    GeneratedChain chain(chainparams->GenesisBlock());
    chain.Extend(consensus, 200, 0, BandedTimes(consensus));

    const size_t size = GetNextWorkRequiredLookback(consensus) + 1;
    HeadersDifficultyWindow window(chain.Start(), size);
    BOOST_CHECK_EQUAL(window.Tip(), chain.Start());
    for (size_t n = 1; n <= chain.headers.size(); ++n) {
        window.Push(chain.headers[n - 1]);
        const CBlockIndex* tip = window.Tip();
        BOOST_CHECK_EQUAL(tip->GetBlockHash(), chain.headers[n - 1].GetHash());
        BOOST_CHECK_EQUAL(tip->nHeight, int(n));
        BOOST_CHECK_EQUAL(window.Size(), std::min(n, size));
        // Walk back through the window.
        size_t steps = 0;
        const CBlockIndex* walk = tip;
        while (walk->pprev && walk != chain.Start()) {
            BOOST_CHECK_EQUAL(walk->pprev->nHeight, walk->nHeight - 1);
            walk = walk->pprev;
            ++steps;
        }
        if (n < size + 1) {
            BOOST_CHECK_EQUAL(walk, chain.Start());
            BOOST_CHECK_EQUAL(steps, n);
        } else {
            BOOST_CHECK(walk->pprev == nullptr);
            BOOST_CHECK_EQUAL(steps, size - 1);
        }
    }
    window.Clear();
    BOOST_CHECK_EQUAL(window.Tip(), chain.Start());
}

// A mainnet chain across both difficulty eras (the 10-block retarget below 250,000 and DGW from
// it), with the difficulty kept far from the minimum, passes both phases. One changed difficulty
// stops either phase, in each era and at the change between them.
BOOST_AUTO_TEST_CASE(presync_difficulty_mainnet)
{
    const auto chainparams = CreateChainParams(*m_node.args, CBaseChainParams::MAIN);
    const Consensus::Params& consensus = chainparams->GetConsensus();
    BOOST_REQUIRE_EQUAL(consensus.nPowDGWHeight, 250000);
    GeneratedChain chain(chainparams->GenesisBlock());
    chain.Extend(consensus, 252000, 0, BandedTimes(consensus));
    SetMockTime(chain.Tip()->nTime + 600);

    // The difficulty is far from the minimum, so that a window that fell back to powLimit would be
    // seen.
    const arith_uint256 pow_limit = UintToArith256(consensus.powLimit);
    for (const int height : {1000, 100000, 249990, 250000, 250001, 250030, 251999}) {
        arith_uint256 target;
        target.SetCompact(chain.index[height].nBits);
        BOOST_CHECK_MESSAGE(target < (pow_limit >> 12), "height " << height);
    }

    CheckWholeSync(consensus, chain, 0);

    // From genesis: the first header, a retarget and the header after it.
    for (const size_t pos : {size_t{0}, size_t{8}, size_t{9}, size_t{10}, size_t{1234}}) {
        CheckPresyncRefuses(consensus, chain, 0, pos);
    }
    // From a start below 250,000, as for a node that has the chain up to there: the headers
    // around the change to DGW (heights 249,999, 250,000 and 250,001), and one inside DGW.
    const int start = 238000;
    CheckWholeSync(consensus, chain, start);
    for (const int height : {249999, 250000, 250001, 250024, 251500}) {
        const size_t pos = height - start - 1;
        CheckPresyncRefuses(consensus, chain, start, pos);
        CheckRedownloadRefuses(consensus, chain, start, pos);
    }
    // A start right after the change, so that the window begins in the block index.
    CheckWholeSync(consensus, chain, 250010);
    CheckPresyncRefuses(consensus, chain, 250010, 0);
    CheckPresyncRefuses(consensus, chain, 250010, 30);
    SetMockTime(0);
}

// Testnet: the minimum-difficulty rules that depend on the time of the header, in both eras
// (testnet's DGW starts at height 26).
BOOST_AUTO_TEST_CASE(presync_difficulty_testnet)
{
    const auto chainparams = CreateChainParams(*m_node.args, CBaseChainParams::TESTNET);
    const Consensus::Params& consensus = chainparams->GetConsensus();
    BOOST_REQUIRE(consensus.fPowAllowMinDifficultyBlocks);
    const auto banded = BandedTimes(consensus);
    const auto with_gaps = [&banded](const CBlockIndex& prev) -> uint32_t {
        // A gap of more than two minutes (minimum difficulty in the first era), of more than four
        // (ten times easier with DGW) and of more than two hours (minimum difficulty with DGW).
        if (prev.nHeight == 5 || prev.nHeight % 211 == 100) return prev.nTime + 3 * 60;
        if (prev.nHeight % 211 == 150) return prev.nTime + 5 * 60;
        if (prev.nHeight % 211 == 200) return prev.nTime + 3 * 60 * 60;
        return banded(prev);
    };
    GeneratedChain chain(chainparams->GenesisBlock());
    chain.Extend(consensus, 6000, 0, with_gaps);
    SetMockTime(chain.Tip()->nTime + 600);
    // The rules were used: some headers at the minimum difficulty and some ten times easier than
    // the one before.
    int at_limit = 0, ten_times = 0;
    const uint32_t limit_bits = UintToArith256(consensus.powLimit).GetCompact();
    for (int h = 30; h < 6000; ++h) {
        if (chain.index[h].nBits == limit_bits) ++at_limit;
        arith_uint256 easier;
        easier.SetCompact(chain.index[h - 1].nBits);
        easier *= 10;
        if (chain.index[h].nBits != limit_bits && chain.index[h].nBits == easier.GetCompact()) ++ten_times;
    }
    BOOST_CHECK_GT(at_limit, 10);
    BOOST_CHECK_GT(ten_times, 10);

    CheckWholeSync(consensus, chain, 0);
    for (const size_t pos : {size_t{4}, size_t{5}, size_t{24}, size_t{25}, size_t{100}, size_t{150}, size_t{200}, size_t{3000}}) {
        CheckPresyncRefuses(consensus, chain, 0, pos);
    }
    CheckRedownloadRefuses(consensus, chain, 0, 200);
    SetMockTime(0);
}

// Regtest keeps nBits, or returns powLimit from height 26.
BOOST_AUTO_TEST_CASE(presync_difficulty_regtest)
{
    const auto chainparams = CreateChainParams(*m_node.args, CBaseChainParams::REGTEST);
    const Consensus::Params& consensus = chainparams->GetConsensus();
    GeneratedChain chain(chainparams->GenesisBlock());
    chain.Extend(consensus, 3000, 0, BandedTimes(consensus));
    SetMockTime(chain.Tip()->nTime + 600);
    CheckWholeSync(consensus, chain, 0);
    CheckPresyncRefuses(consensus, chain, 0, 40);
    SetMockTime(0);
}

// Before a headers message reaches the headers sync, the proof of work of each of its headers is checked against
// the target that it claims, with the scrypt hash, on every network.
BOOST_AUTO_TEST_CASE(headers_proof_of_work)
{
    const auto main_params = CreateChainParams(*m_node.args, CBaseChainParams::MAIN);
    const Consensus::Params& main = main_params->GetConsensus();
    BOOST_CHECK(HasValidProofOfWork({}, main));

    // The genesis block and the header of mainnet block 1,149,000 (see ChainParams_MAIN_last_checkpoint).
    const CBlockHeader genesis = main_params->GenesisBlock();
    CBlockHeader block;
    block.nVersion = 0x20000000;
    block.hashPrevBlock = uint256S("0xc4e32b2d23b336b108f3ed9f4125f59ba2bc10a6c0cee129c8e1fb7da465e8c2");
    block.hashMerkleRoot = uint256S("0xa7a15567abed27bedd357ac107ed7e8ea5260d7c962631711c9b3f2386841631");
    block.nTime = 1798186064;
    block.nBits = 0x1c27561b;
    block.nNonce = 2099578903;
    BOOST_CHECK(HasValidProofOfWork({genesis, block}, main));
    // It is the scrypt hash that counts: the hash that names the block does not meet the target.
    BOOST_CHECK(!CheckProofOfWork(block.GetHash(), block.nBits, main));

    // One wrong header is enough, wherever it stands, and whatever field is wrong.
    CBlockHeader other_nonce = block, other_time = block, harder = block;
    other_nonce.nNonce ^= 1;
    other_time.nTime += 1;
    harder.nBits = 0x1b27561b;
    for (const CBlockHeader& wrong : {other_nonce, other_time, harder}) {
        BOOST_CHECK(!HasValidProofOfWork({wrong}, main));
        BOOST_CHECK(!HasValidProofOfWork({wrong, genesis, block}, main));
        BOOST_CHECK(!HasValidProofOfWork({genesis, wrong, block}, main));
        BOOST_CHECK(!HasValidProofOfWork({genesis, block, wrong}, main));
    }

    const auto testnet_params = CreateChainParams(*m_node.args, CBaseChainParams::TESTNET);
    BOOST_CHECK(HasValidProofOfWork({testnet_params->GenesisBlock()}, testnet_params->GetConsensus()));

    // Headers mined on regtest, and the work that they add up to.
    const auto regtest_params = CreateChainParams(*m_node.args, CBaseChainParams::REGTEST);
    const Consensus::Params& regtest = regtest_params->GetConsensus();
    GeneratedChain chain(regtest_params->GenesisBlock());
    std::vector<CBlockHeader> mined;
    uint256 previous = chain.Start()->GetBlockHash();
    for (int i = 0; i < 20; ++i) {
        CBlockHeader header;
        header.nVersion = 0x20000000;
        header.hashPrevBlock = previous;
        header.nTime = chain.Start()->nTime + 60 * (i + 1);
        header.nBits = chain.Start()->nBits;
        while (!CheckProofOfWork(header.GetPoWHash(), header.nBits, regtest)) ++header.nNonce;
        mined.push_back(header);
        previous = header.GetHash();
    }
    BOOST_CHECK(HasValidProofOfWork(mined, regtest));
    BOOST_CHECK(CalculateHeadersWork(mined) == 20 * GetBlockProof(*chain.Start()));
    BOOST_CHECK(CalculateHeadersWork({}) == 0);
    while (CheckProofOfWork(mined[10].GetPoWHash(), mined[10].nBits, regtest)) ++mined[10].nNonce;
    BOOST_CHECK(!HasValidProofOfWork(mined, regtest));
}

BOOST_AUTO_TEST_SUITE_END()
