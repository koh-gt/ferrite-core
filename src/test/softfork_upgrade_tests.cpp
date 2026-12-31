// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Tests of the warning at start for blocks that a version without the rules of an active soft fork connected
// (softfork_upgrade.h): the status bits that ConnectBlock sets, the walk over the active chain, the texts and the
// warning's place among the other warnings.

#include <arith_uint256.h>
#include <chain.h>
#include <chainparams.h>
#include <chainparamsbase.h>
#include <clientversion.h>
#include <consensus/merkle.h>
#include <consensus/params.h>
#include <consensus/validation.h>
#include <miner.h>
#include <mw/models/block/Header.h>
#include <pow.h>
#include <primitives/block.h>
#include <script/script.h>
#include <softfork_upgrade.h>
#include <streams.h>
#include <sync.h>
#include <test/util/setup_common.h>
#include <txdb.h>
#include <uint256.h>
#include <util/time.h>
#include <util/translation.h>
#include <validation.h>
#include <versionbits.h>
#include <versionbitsinfo.h>
#include <warnings.h>

#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <boost/test/unit_test.hpp>

namespace {

constexpr uint32_t BOTH_BITS{BLOCK_CHECKED_P2MR | BLOCK_CHECKED_COINBASE_MATURITY};

/** First height of a deployment that -vbparams=<name>:0:0 sets on regtest: it starts with the second window of 144
 *  blocks, is locked in by the timeout at the end of it and active one window later (softfork_params_tests). */
constexpr int SIGNALLED_ACTIVATION_HEIGHT{432};

/** A regtest node with the given arguments, whose blocks the test mines one by one through ProcessNewBlock. */
struct UpgradeChainSetup : public TestingSetup {
    explicit UpgradeChainSetup(const std::vector<const char*>& extra_args)
        : TestingSetup(CBaseChainParams::REGTEST, extra_args) {}

    ~UpgradeChainSetup() { SetMockTime(0); }

    const CBlockIndex* Tip()
    {
        LOCK(cs_main);
        return ::ChainActive().Tip();
    }

    /** The entry of the active chain at this height. */
    CBlockIndex* At(int height)
    {
        LOCK(cs_main);
        return ::ChainActive()[height];
    }

    uint32_t Bits(int height)
    {
        LOCK(cs_main);
        return ::ChainActive()[height]->nStatus & BOTH_BITS;
    }

    void ClearBits(int height, uint32_t bits)
    {
        LOCK(cs_main);
        ::ChainActive()[height]->nStatus &= ~bits;
    }

    /** A block template for the next block, with its merkle root (CreateNewBlock checks it with TestBlockValidity). */
    CBlock Template()
    {
        CBlock block = BlockAssembler(*m_node.mempool, Params()).CreateNewBlock(CScript() << OP_TRUE)->block;
        block.hashMerkleRoot = BlockMerkleRoot(block);
        return block;
    }

    void Solve(CBlockHeader& header)
    {
        while (!CheckProofOfWork(header.GetPoWHash(), header.nBits, Params().GetConsensus())) ++header.nNonce;
    }

    /** Whether the block was stored (connected or not). */
    bool Process(const CBlock& block)
    {
        bool new_block{false};
        Assert(m_node.chainman)->ProcessNewBlock(Params(), std::make_shared<const CBlock>(block), true, /* min_pow_checked= */ true, &new_block);
        LOCK(cs_main);
        const CBlockIndex* index = LookupBlockIndex(block.GetHash());
        return index != nullptr && (index->nStatus & BLOCK_HAVE_DATA);
    }

    /** Mine blocks on the tip until it is at this height; stops the test if one is not connected. */
    void MineTo(int height)
    {
        while (Tip()->nHeight < height) {
            CBlock block = Template();
            Solve(block);
            Process(block);
            BOOST_REQUIRE_MESSAGE(Tip()->GetBlockHash() == block.GetHash(), strprintf("block %d not connected", Tip()->nHeight + 1));
        }
    }

    /** A block on the tip from a template, stamped with the given time; with the given version if it is not 0. */
    CBlock BlockAt(int64_t time, int32_t version = 0)
    {
        CBlock block = Template();
        block.nTime = time;
        if (version != 0) block.nVersion = version;
        {
            LOCK(cs_main);
            block.nBits = GetNextWorkRequired(::ChainActive().Tip(), &block, Params().GetConsensus());
        }
        Solve(block);
        return block;
    }

    /** Mine one block on the tip with the given time; stops the test if it is not connected. */
    void MineAt(int64_t time, int32_t version = 0)
    {
        const CBlock block = BlockAt(time, version);
        Process(block);
        BOOST_REQUIRE_MESSAGE(Tip()->GetBlockHash() == block.GetHash(), strprintf("block %d not connected", Tip()->nHeight + 1));
    }

    /** Store a solved header on prev with the given time and a random merkle root, without its block; stops the
     *  test if the header is refused. Returns its entry. */
    CBlockIndex* StoreHeader(const CBlockIndex* prev, int64_t time)
    {
        CBlockHeader header;
        header.nVersion = VERSIONBITS_TOP_BITS;
        header.hashPrevBlock = prev->GetBlockHash();
        header.hashMerkleRoot = InsecureRand256();
        header.nTime = time;
        header.nBits = GetNextWorkRequired(prev, &header, Params().GetConsensus());
        Solve(header);
        BlockValidationState state;
        Assert(m_node.chainman)->ProcessNewBlockHeaders({header}, /* min_pow_checked= */ true, state, Params());
        BOOST_REQUIRE_MESSAGE(state.IsValid(), state.ToString());
        LOCK(cs_main);
        return LookupBlockIndex(header.GetHash());
    }

    std::vector<SoftForkUpgradeFinding> Check(const CBlockIndex* tip)
    {
        LOCK(cs_main);
        return CheckSoftForkUpgrade(tip, m_node.chainman->BlockIndex(), Params().GetConsensus());
    }

    /** Write every changed block index entry (as at shutdown), then read the stored entries back: their status by
     *  block hash. */
    std::map<uint256, uint32_t> StoredStatuses()
    {
        ::ChainstateActive().ForceFlushStateToDisk();
        std::map<uint256, std::unique_ptr<CBlockIndex>> entries;
        const auto insert = [&entries](const uint256& hash) -> CBlockIndex* {
            if (hash.IsNull()) return nullptr;
            std::unique_ptr<CBlockIndex>& entry = entries[hash];
            if (!entry) entry = std::make_unique<CBlockIndex>();
            return entry.get();
        };
        BOOST_REQUIRE(pblocktree->LoadBlockIndexGuts(Params().GetConsensus(), insert));
        std::map<uint256, uint32_t> statuses;
        for (const auto& entry : entries) statuses[entry.first] = entry.second->nStatus;
        return statuses;
    }
};

/** A chain of block index entries, heights 0 to count - 1, each with the given status. */
std::vector<std::unique_ptr<CBlockIndex>> IndexChain(int count, uint32_t status)
{
    std::vector<std::unique_ptr<CBlockIndex>> chain;
    for (int height = 0; height < count; ++height) {
        chain.push_back(std::make_unique<CBlockIndex>());
        CBlockIndex& index = *chain.back();
        index.nHeight = height;
        index.pprev = height > 0 ? chain[height - 1].get() : nullptr;
        index.nStatus = status;
        index.BuildSkip();
    }
    return chain;
}

void CheckFinding(const SoftForkUpgradeFinding& finding, int count, int lowest_height, int highest_height, const std::string& context)
{
    BOOST_CHECK_MESSAGE(finding.count == count, strprintf("%s: count %d, expected %d", context, finding.count, count));
    BOOST_CHECK_MESSAGE(finding.lowest_height == lowest_height, strprintf("%s: lowest height %d, expected %d", context, finding.lowest_height, lowest_height));
    BOOST_CHECK_MESSAGE(finding.highest_height == highest_height, strprintf("%s: highest height %d, expected %d", context, finding.highest_height, highest_height));
}

SoftForkUpgradeFinding Finding(Consensus::DeploymentPos deployment, int count, int lowest_height, int highest_height)
{
    SoftForkUpgradeFinding finding;
    finding.deployment = deployment;
    finding.count = count;
    finding.lowest_height = lowest_height;
    finding.highest_height = highest_height;
    return finding;
}

const std::string WARNING_START{"Warning: an older version was used on this data directory after a soft fork became active ("};
const std::string WARNING_END{"). The blocks it accepted were not checked against the new rules, so this node may be on a "
                              "chain that other nodes reject, and blocks mined on such a chain are lost. Restart once with "
                              "-reindex."};
const std::string PRUNED_SENTENCE{" This node is pruned, so -reindex will download the whole chain again."};

} // namespace

BOOST_AUTO_TEST_SUITE(softfork_upgrade_tests)

BOOST_FIXTURE_TEST_CASE(status_bits, BasicTestingSetup)
{
    // The two bits are single bits and differ from each other.
    BOOST_CHECK_EQUAL(BLOCK_CHECKED_P2MR, 1U << 27);
    BOOST_CHECK_EQUAL(BLOCK_CHECKED_COINBASE_MATURITY, 1U << 26);
    // They share no bit with the other status values, nor with the bits up to 256 that Bitcoin Core uses or has
    // taken since (an entry written by a later port must not be read as checked).
    const uint32_t others = BLOCK_VALID_MASK | BLOCK_HAVE_MASK | BLOCK_FAILED_MASK | BLOCK_OPT_WITNESS | 256 |
                            BLOCK_HAVE_MWEB | BLOCK_DISCARDED_MUTATED_DATA;
    BOOST_CHECK_EQUAL(BOTH_BITS & others, 0U);

    // Stored and read back with the rest of the entry, by the existing serialisation.
    CBlockIndex index;
    index.nHeight = 1300080;
    index.nStatus = BLOCK_VALID_SCRIPTS | BLOCK_HAVE_DATA | BLOCK_HAVE_UNDO | BLOCK_HAVE_MWEB | BOTH_BITS;
    index.nFile = 3;
    index.nDataPos = 1000;
    index.nUndoPos = 2000;
    index.mweb_header = std::make_shared<mw::Header>(1300080, mw::Hash{}, mw::Hash{}, mw::Hash{}, BlindingFactor{}, BlindingFactor{}, 5, 6);
    index.hogex_hash = uint256S("0x0102");
    index.mweb_amount = 12345;
    index.nTime = 1700000000;
    const uint256 hash = uint256S("0x0a0b");
    index.phashBlock = &hash;
    CDataStream stream(SER_DISK, CLIENT_VERSION);
    stream << CDiskBlockIndex(&index);
    const size_t size_with_bits = stream.size();
    CDiskBlockIndex read;
    stream >> read;
    BOOST_CHECK_EQUAL(read.nStatus, index.nStatus);
    BOOST_CHECK_EQUAL(read.nHeight, index.nHeight);
    BOOST_CHECK_EQUAL(read.nFile, index.nFile);
    BOOST_CHECK_EQUAL(read.nDataPos, index.nDataPos);
    BOOST_CHECK_EQUAL(read.nUndoPos, index.nUndoPos);
    BOOST_CHECK(read.mweb_header->GetHash() == index.mweb_header->GetHash());
    BOOST_CHECK(read.hogex_hash == index.hogex_hash);
    BOOST_CHECK_EQUAL(read.mweb_amount, index.mweb_amount);
    BOOST_CHECK_EQUAL(read.nTime, index.nTime);
    // What the bits cost on disk: the status is stored as a variable-length integer, which takes four bytes for
    // bit 28 (MWEB) and the low bits, and five with bit 26 or 27 as well. So the entry of a block connected with a
    // tracked rule in force is one byte longer; with every deployment inactive no entry changes.
    index.nStatus &= ~BOTH_BITS;
    CDataStream without_bits(SER_DISK, CLIENT_VERSION);
    without_bits << CDiskBlockIndex(&index);
    BOOST_CHECK_EQUAL(size_with_bits, without_bits.size() + 1);
}

BOOST_FIXTURE_TEST_CASE(find_unchecked_blocks, BasicTestingSetup)
{
    LOCK(cs_main);
    const auto chain = IndexChain(200, BLOCK_VALID_SCRIPTS | BLOCK_CHECKED_P2MR);
    const CBlockIndex* tip = chain.back().get();

    // Every block has the bit.
    CheckFinding(FindUncheckedBlocks(tip, 1, BLOCK_CHECKED_P2MR), 0, -1, -1, "all marked");
    // Every block lacks the other bit; the genesis block is never counted.
    CheckFinding(FindUncheckedBlocks(tip, 1, BLOCK_CHECKED_COINBASE_MATURITY), 199, 1, 199, "none marked");
    CheckFinding(FindUncheckedBlocks(tip, 0, BLOCK_CHECKED_COINBASE_MATURITY), 199, 1, 199, "none marked, from height 0");
    CheckFinding(FindUncheckedBlocks(tip, -5, BLOCK_CHECKED_COINBASE_MATURITY), 199, 1, 199, "none marked, from height -5");

    // A gap in the middle: marked blocks above and below it do not hide it, and the count is that of the unmarked
    // blocks, not of the span.
    for (int height : {60, 61, 62, 100, 150}) chain[height]->nStatus &= ~BLOCK_CHECKED_P2MR;
    CheckFinding(FindUncheckedBlocks(tip, 1, BLOCK_CHECKED_P2MR), 5, 60, 150, "gap");
    CheckFinding(FindUncheckedBlocks(tip, 0, BLOCK_CHECKED_P2MR), 5, 60, 150, "gap, from height 0");
    // The walk ends at from_height, which is included.
    CheckFinding(FindUncheckedBlocks(tip, 62, BLOCK_CHECKED_P2MR), 3, 62, 150, "from height 62");
    CheckFinding(FindUncheckedBlocks(tip, 63, BLOCK_CHECKED_P2MR), 2, 100, 150, "from height 63");
    // From the tip's height: one block; from one above: none.
    chain[199]->nStatus &= ~BLOCK_CHECKED_P2MR;
    CheckFinding(FindUncheckedBlocks(tip, 199, BLOCK_CHECKED_P2MR), 1, 199, 199, "from the tip's height");
    CheckFinding(FindUncheckedBlocks(tip, 200, BLOCK_CHECKED_P2MR), 0, -1, -1, "from above the tip");
    // A walk from another tip of the chain.
    CheckFinding(FindUncheckedBlocks(chain[100].get(), 1, BLOCK_CHECKED_P2MR), 4, 60, 100, "from block 100");

    // The genesis block, with or without bits, is never looked at.
    chain[0]->nStatus &= ~BOTH_BITS;
    CheckFinding(FindUncheckedBlocks(chain[0].get(), 0, BLOCK_CHECKED_P2MR), 0, -1, -1, "genesis block only");
    // No chain.
    CheckFinding(FindUncheckedBlocks(nullptr, 0, BLOCK_CHECKED_P2MR), 0, -1, -1, "no tip");
}

BOOST_AUTO_TEST_CASE(connect_block_sets_bits)
{
    // Default parameters (the deployments are never active on regtest): no block carries either bit.
    {
        UpgradeChainSetup setup({});
        setup.MineTo(20);
        for (int height = 0; height <= 20; ++height) BOOST_CHECK_MESSAGE(setup.Bits(height) == 0, strprintf("default parameters, block %d", height));
        for (const auto& stored : setup.StoredStatuses()) BOOST_CHECK_EQUAL(stored.second & BOTH_BITS, 0U);
    }
    // p2mr always active: every block from height 1 carries its bit, and only that one; the genesis block, which
    // is not connected through ConnectBlock, carries none.
    {
        UpgradeChainSetup setup({"-vbparams=p2mr:-1:0"});
        setup.MineTo(20);
        BOOST_CHECK_EQUAL(setup.Bits(0), 0U);
        for (int height = 1; height <= 20; ++height) BOOST_CHECK_MESSAGE(setup.Bits(height) == BLOCK_CHECKED_P2MR, strprintf("p2mr, block %d", height));
        // The bits reach the stored entries.
        const std::map<uint256, uint32_t> stored = setup.StoredStatuses();
        BOOST_CHECK_EQUAL(stored.size(), 21U);
        for (int height = 1; height <= 20; ++height) BOOST_CHECK_EQUAL(stored.at(setup.At(height)->GetBlockHash()) & BOTH_BITS, BLOCK_CHECKED_P2MR);

        // A block template is checked by ConnectBlock on a temporary index entry (TestBlockValidity), which must
        // not be noted for writing: there, the bits would leave the address of the gone entry in the set of
        // entries to write, and this flush would read it. The stored entries stay as they are.
        const CBlock block = setup.Template();
        BOOST_CHECK(setup.StoredStatuses() == stored);
        {
            LOCK(cs_main);
            BOOST_CHECK(LookupBlockIndex(block.GetHash()) == nullptr);
        }
    }
    // coinbasematurity from block 432: block 431 has no bit, blocks 432 and 433 have it. (MWEB is switched off,
    // because its first block needs a peg-in transaction.)
    {
        UpgradeChainSetup setup({"-vbparams=coinbasematurity:0:0", "-vbparams=mweb:-2:0"});
        setup.MineTo(SIGNALLED_ACTIVATION_HEIGHT + 1);
        for (int height = 0; height < SIGNALLED_ACTIVATION_HEIGHT; ++height) {
            BOOST_CHECK_MESSAGE(setup.Bits(height) == 0, strprintf("coinbasematurity, block %d", height));
        }
        BOOST_CHECK_EQUAL(setup.Bits(SIGNALLED_ACTIVATION_HEIGHT), BLOCK_CHECKED_COINBASE_MATURITY);
        BOOST_CHECK_EQUAL(setup.Bits(SIGNALLED_ACTIVATION_HEIGHT + 1), BLOCK_CHECKED_COINBASE_MATURITY);
    }
    // Both rules always active: both bits.
    {
        UpgradeChainSetup setup({"-vbparams=p2mr:-1:0", "-vbparams=coinbasematurity:-1:0"});
        setup.MineTo(20);
        BOOST_CHECK_EQUAL(setup.Bits(0), 0U);
        for (int height = 1; height <= 20; ++height) BOOST_CHECK_MESSAGE(setup.Bits(height) == BOTH_BITS, strprintf("both, block %d", height));
    }
}

BOOST_AUTO_TEST_CASE(check_finds_what_another_version_connected)
{
    // p2mr always active, from height 0: the walk covers blocks 1 to the tip.
    {
        UpgradeChainSetup setup({"-vbparams=p2mr:-1:0"});
        setup.MineTo(20);
        BOOST_CHECK(setup.Check(setup.Tip()).empty());
        // Blocks 7 and 9 as a version without the rule leaves them.
        setup.ClearBits(7, BLOCK_CHECKED_P2MR);
        setup.ClearBits(9, BLOCK_CHECKED_P2MR);
        const std::vector<SoftForkUpgradeFinding> findings = setup.Check(setup.Tip());
        BOOST_REQUIRE_EQUAL(findings.size(), 1U);
        BOOST_CHECK_EQUAL(findings[0].deployment, Consensus::DEPLOYMENT_P2MR);
        CheckFinding(findings[0], 2, 7, 9, "p2mr, blocks 7 and 9");
        // No chain loaded (-reindex, -reindex-chainstate): nothing.
        BOOST_CHECK(setup.Check(nullptr).empty());
    }
    // coinbasematurity from block 432 (start height 0, so the deployment is started from 144 and locked in from
    // 288): only blocks from 432 count.
    {
        UpgradeChainSetup setup({"-vbparams=coinbasematurity:0:0", "-vbparams=mweb:-2:0"});
        setup.MineTo(SIGNALLED_ACTIVATION_HEIGHT + 1);
        BOOST_CHECK(setup.Check(setup.Tip()).empty());
        // Below the activation height: not counted, also where the deployment was started or locked in.
        setup.ClearBits(SIGNALLED_ACTIVATION_HEIGHT - 1, BLOCK_CHECKED_COINBASE_MATURITY);
        setup.ClearBits(300, BLOCK_CHECKED_COINBASE_MATURITY);
        setup.ClearBits(200, BLOCK_CHECKED_COINBASE_MATURITY);
        BOOST_CHECK(setup.Check(setup.Tip()).empty());
        // The activation block itself counts.
        setup.ClearBits(SIGNALLED_ACTIVATION_HEIGHT, BLOCK_CHECKED_COINBASE_MATURITY);
        const std::vector<SoftForkUpgradeFinding> findings = setup.Check(setup.Tip());
        BOOST_REQUIRE_EQUAL(findings.size(), 1U);
        BOOST_CHECK_EQUAL(findings[0].deployment, Consensus::DEPLOYMENT_COINBASE_MATURITY);
        CheckFinding(findings[0], 1, SIGNALLED_ACTIVATION_HEIGHT, SIGNALLED_ACTIVATION_HEIGHT, "coinbasematurity, block 432");
        // With block 431 as the tip the next block would be the first under the rule: nothing, whatever the bits.
        for (int height = 0; height <= SIGNALLED_ACTIVATION_HEIGHT + 1; ++height) setup.ClearBits(height, BOTH_BITS);
        BOOST_CHECK(setup.Check(setup.At(SIGNALLED_ACTIVATION_HEIGHT - 1)).empty());
        // The same chain with the default parameters, on which the deployment is never active: nothing.
        LOCK(cs_main);
        versionbitscache.Clear();
        BOOST_CHECK(CheckSoftForkUpgrade(::ChainActive().Tip(), setup.m_node.chainman->BlockIndex(), CreateChainParams(ArgsManager{}, CBaseChainParams::REGTEST)->GetConsensus()).empty());
        versionbitscache.Clear();
    }
}

BOOST_AUTO_TEST_CASE(deployment_order_and_names)
{
    UpgradeChainSetup setup({"-vbparams=p2mr:-1:0", "-vbparams=coinbasematurity:-1:0"});
    setup.MineTo(10);
    setup.ClearBits(3, BLOCK_CHECKED_P2MR);
    setup.ClearBits(5, BLOCK_CHECKED_COINBASE_MATURITY);
    setup.ClearBits(6, BLOCK_CHECKED_COINBASE_MATURITY);
    const std::vector<SoftForkUpgradeFinding> findings = setup.Check(setup.Tip());
    BOOST_REQUIRE_EQUAL(findings.size(), 2U);
    // In the order of Consensus::DeploymentPos, each with its own bit.
    BOOST_CHECK_EQUAL(findings[0].deployment, Consensus::DEPLOYMENT_P2MR);
    CheckFinding(findings[0], 1, 3, 3, "p2mr");
    BOOST_CHECK_EQUAL(findings[1].deployment, Consensus::DEPLOYMENT_COINBASE_MATURITY);
    CheckFinding(findings[1], 2, 5, 6, "coinbasematurity");
    // Named as getblockchaininfo names them.
    BOOST_CHECK_EQUAL(std::string{VersionBitsDeploymentInfo[Consensus::DEPLOYMENT_P2MR].name}, "p2mr");
    BOOST_CHECK_EQUAL(std::string{VersionBitsDeploymentInfo[Consensus::DEPLOYMENT_COINBASE_MATURITY].name}, "coinbasematurity");
    BOOST_CHECK_EQUAL(SoftForkUpgradeWarning(findings, false).original, WARNING_START + "p2mr, coinbasematurity" + WARNING_END);
    BOOST_CHECK(SoftForkUpgradeLogLine(findings[0]).rfind("Soft fork p2mr: 1 block of the active chain (height 3) was ", 0) == 0);
    BOOST_CHECK(SoftForkUpgradeLogLine(findings[1]).rfind("Soft fork coinbasematurity: 2 blocks of the active chain (heights 5 to 6) were ", 0) == 0);
}

BOOST_AUTO_TEST_CASE(headers_below_time_floor)
{
    // A node with the default parameters, on which the block time rules are never active, stores headers as a
    // version without the rules does. The check then looks at what it stored with the parameters of
    // -vbparams=timewarp:-1:0.
    UpgradeChainSetup setup({});
    ArgsManager args;
    args.ForceSetArg("-vbparams", "timewarp:-1:0");
    const std::unique_ptr<const CChainParams> active_params = CreateChainParams(args, CBaseChainParams::REGTEST);
    const Consensus::Params& active = active_params->GetConsensus();
    const auto floor = [&active](const CBlockIndex* prev) {
        LOCK(cs_main);
        return GetMinimumBlockTime(prev, active);
    };

    const int64_t base = setup.Tip()->GetBlockTime();
    SetMockTime(base + 100000);
    // Block 1 a second after the genesis block. Blocks 2, 8 and 9 are stamped more than an hour ahead, and the other
    // blocks up to 23 at the median plus one: the blocks 23 above the three, at heights 25, 31 and 32, then have a
    // floor above the median. Below height 24 the rules do not apply.
    setup.MineAt(base + 1);
    for (int height = 2; height <= 23; ++height) {
        if (height == 2 || height == 8 || height == 9) {
            setup.MineAt(base + 5000 + 100 * height);
        } else {
            setup.MineAt(setup.Tip()->GetMedianTimePast() + 1);
        }
    }
    // Block 24 exactly at the floor, which is the median plus one here: not counted.
    BOOST_REQUIRE_EQUAL(floor(setup.Tip()), setup.Tip()->GetMedianTimePast() + 1);
    setup.MineAt(floor(setup.Tip()));
    // Block 25 one second below the floor, and a block 25 of a side branch two seconds below it, stored with its
    // data: both counted.
    const int64_t floor_25 = floor(setup.Tip());
    BOOST_REQUIRE_EQUAL(floor_25, setup.At(2)->GetBlockTime() + TIMEWARP_MIN_SPAN);
    BOOST_REQUIRE_GT(floor_25 - 2, setup.Tip()->GetMedianTimePast());
    const CBlock block_25 = setup.BlockAt(floor_25 - 1);
    const CBlock side_25 = setup.BlockAt(floor_25 - 2);
    BOOST_REQUIRE(setup.Process(block_25));
    BOOST_REQUIRE(setup.Process(side_25));
    BOOST_REQUIRE(setup.Tip()->GetBlockHash() == block_25.GetHash());
    // Blocks 26 to 30 at the floor.
    while (setup.Tip()->nHeight < 30) setup.MineAt(floor(setup.Tip()));
    // A header without its block, on the tip, one second below the floor: counted.
    BOOST_REQUIRE_EQUAL(floor(setup.Tip()), setup.At(8)->GetBlockTime() + TIMEWARP_MIN_SPAN);
    BOOST_REQUIRE_GT(floor(setup.Tip()) - 5, setup.Tip()->GetMedianTimePast());
    CBlockIndex* header_31 = setup.StoreHeader(setup.Tip(), floor(setup.Tip()) - 1);
    // Another header on the tip below the floor, with a child below its own floor, both marked invalid as the next
    // start finds them after invalidateblock (the load marks every descendant of an entry marked invalid): not
    // counted, since the node never follows them.
    CBlockIndex* invalid_31 = setup.StoreHeader(setup.Tip(), floor(setup.Tip()) - 5);
    BOOST_REQUIRE_EQUAL(floor(invalid_31), setup.At(9)->GetBlockTime() + TIMEWARP_MIN_SPAN);
    CBlockIndex* child_32 = setup.StoreHeader(invalid_31, floor(invalid_31) - 1);
    {
        LOCK(cs_main);
        invalid_31->nStatus |= BLOCK_FAILED_VALID;
        child_32->nStatus |= BLOCK_FAILED_CHILD;
    }
    // Of the two at height 25, the one with the smaller hash is named.
    const uint256 lowest_hash = UintToArith256(block_25.GetHash()) < UintToArith256(side_25.GetHash()) ? block_25.GetHash() : side_25.GetHash();

    LOCK(cs_main);
    const BlockMap& block_index = setup.m_node.chainman->BlockIndex();
    // The version bits cache holds the states of one set of parameters; it is cleared around the use of others.
    versionbitscache.Clear();
    const SoftForkUpgradeFinding finding = FindHeadersBelowTimeFloor(block_index, active);
    BOOST_CHECK_EQUAL(finding.deployment, Consensus::DEPLOYMENT_TIMEWARP);
    BOOST_CHECK(finding.kind == SoftForkUpgradeFinding::Kind::HEADERS_BREAK_RULE);
    BOOST_CHECK_EQUAL(finding.count, 3);
    BOOST_CHECK_EQUAL(finding.lowest_height, 25);
    BOOST_CHECK_EQUAL(finding.lowest_hash, lowest_hash);
    // The same through CheckSoftForkUpgrade, with the tip and without one (as during -reindex-chainstate).
    for (const CBlockIndex* tip : {static_cast<const CBlockIndex*>(::ChainActive().Tip()), static_cast<const CBlockIndex*>(nullptr)}) {
        const std::vector<SoftForkUpgradeFinding> findings = CheckSoftForkUpgrade(tip, block_index, active);
        BOOST_REQUIRE_EQUAL(findings.size(), 1U);
        BOOST_CHECK_EQUAL(findings[0].count, 3);
        BOOST_CHECK_EQUAL(SoftForkUpgradeLogLine(findings[0]),
                          strprintf("Soft fork timewarp: 3 stored block headers break its rules (the lowest is %s at height "
                                    "25). Only -reindex removes them: -reindex-chainstate does not check block headers.",
                                    lowest_hash.GetHex()));
    }
    versionbitscache.Clear();

    // With the default parameters the deployment is never active, and the index is not looked at: not even an entry
    // whose time is not after the median of the 11 before it, which no version stores, is counted.
    const uint32_t time_31 = header_31->nTime;
    header_31->nTime = header_31->pprev->GetMedianTimePast();
    BOOST_CHECK_EQUAL(FindHeadersBelowTimeFloor(block_index, Params().GetConsensus()).count, 0);
    BOOST_CHECK(CheckSoftForkUpgrade(::ChainActive().Tip(), block_index, Params().GetConsensus()).empty());

    // Scheduled by height, as on the main network: the rules are not in force below the start height on any branch,
    // so an entry below it is not looked at either. One at the start height is, and this one, at height 31, is then
    // counted, because its time is below the least that any header may have.
    const std::vector<std::pair<int, int>> start_heights{{32, 0}, {31, 1}};
    for (const std::pair<int, int>& start : start_heights) {
        ArgsManager by_height;
        by_height.ForceSetArg("-vbparams", strprintf("timewarp:0:0:%d:99999999", start.first));
        const std::unique_ptr<const CChainParams> scheduled = CreateChainParams(by_height, CBaseChainParams::REGTEST);
        versionbitscache.Clear();
        BOOST_CHECK_EQUAL(FindHeadersBelowTimeFloor(block_index, scheduled->GetConsensus()).count, start.second);
    }
    // Only a schedule by height leaves entries out, whatever start height the parameters carry. Always active:
    // every entry is under the rules, and the three of above are counted. A schedule by time that has run out: the
    // rules are in force nowhere, and the entry at height 31 is counted for its time alone.
    const std::vector<std::pair<std::string, int>> other_forms{{"timewarp:-1:0:500:99999999", 3}, {"timewarp:0:1:500:99999999", 1}};
    for (const std::pair<std::string, int>& form : other_forms) {
        ArgsManager other;
        other.ForceSetArg("-vbparams", form.first);
        const std::unique_ptr<const CChainParams> other_params = CreateChainParams(other, CBaseChainParams::REGTEST);
        versionbitscache.Clear();
        BOOST_CHECK_EQUAL(FindHeadersBelowTimeFloor(block_index, other_params->GetConsensus()).count, form.second);
    }
    versionbitscache.Clear();
    header_31->nTime = time_31;
}

BOOST_AUTO_TEST_CASE(headers_below_time_floor_scheduled_by_height)
{
    // The main network's case: the rules are scheduled by height and come into force through signalling. A node
    // without the rules (default parameters) stores a chain whose blocks signal, as an older version stores the
    // blocks of upgraded miners. With a start height of 144 the deployment is started from 144, locked in from
    // 288 and active from 432.
    UpgradeChainSetup setup({"-vbparams=mweb:-2:0"});
    ArgsManager args;
    args.ForceSetArg("-vbparams", "timewarp:0:0:144:99999999");
    const std::unique_ptr<const CChainParams> scheduled_params = CreateChainParams(args, CBaseChainParams::REGTEST);
    const Consensus::Params& scheduled = scheduled_params->GetConsensus();
    const int32_t signalling = VERSIONBITS_TOP_BITS | (int32_t{1} << scheduled.vDeployments[Consensus::DEPLOYMENT_TIMEWARP].bit);

    // Blocks a minute apart. The blocks 23 below the heights 200, 300, 432 and 440 are stamped 3,000 seconds ahead of
    // the row, so a block or header at one of these heights that follows the row is earlier than the block 23 below
    // it. The chain's own blocks at 432 and 440, where the rule is in force, are stamped at the floor instead. The
    // chain ends at 454: block 455 would have block 432 below it.
    const int64_t base = setup.Tip()->GetBlockTime();
    const int tip_height = SIGNALLED_ACTIVATION_HEIGHT + 22;
    SetMockTime(base + 60 * (tip_height + 10) + 3000);
    const auto row = [base](int height) { return base + 60 * height; };
    const auto floor_at = [&row](int height) { return row(height - 23) + 3000 + TIMEWARP_MIN_SPAN; };
    const std::set<int> below_marked{200, 300, SIGNALLED_ACTIVATION_HEIGHT, 440};
    for (int height = 1; height <= tip_height; ++height) {
        int64_t time = row(height) + (below_marked.count(height + 23) ? 3000 : 0);
        if (height == SIGNALLED_ACTIVATION_HEIGHT || height == 440) time = floor_at(height);
        setup.MineAt(time, signalling);
    }
    // The chain's blocks 200 and 300 are earlier than the blocks 23 below them: the rule is not in force there.
    for (int height : {200, 300}) BOOST_REQUIRE_LT(setup.At(height)->GetBlockTime(), setup.At(height - 23)->GetBlockTime());
    // Headers one second under the floor, later than the median: while the deployment is started (200) and locked in
    // (300), and at the first height under the rule (432) and above (440).
    for (int height : {200, 300}) setup.StoreHeader(setup.At(height - 1), floor_at(height) - 1);
    const CBlockIndex* header_432 = setup.StoreHeader(setup.At(SIGNALLED_ACTIVATION_HEIGHT - 1), floor_at(SIGNALLED_ACTIVATION_HEIGHT) - 1);
    setup.StoreHeader(setup.At(439), floor_at(440) - 1);

    LOCK(cs_main);
    const BlockMap& block_index = setup.m_node.chainman->BlockIndex();
    versionbitscache.Clear();
    BOOST_REQUIRE(VersionBitsState(setup.At(SIGNALLED_ACTIVATION_HEIGHT - 2), scheduled, Consensus::DEPLOYMENT_TIMEWARP, versionbitscache) == ThresholdState::LOCKED_IN);
    BOOST_REQUIRE(VersionBitsState(setup.At(SIGNALLED_ACTIVATION_HEIGHT - 1), scheduled, Consensus::DEPLOYMENT_TIMEWARP, versionbitscache) == ThresholdState::ACTIVE);
    const SoftForkUpgradeFinding finding = FindHeadersBelowTimeFloor(block_index, scheduled);
    BOOST_CHECK_EQUAL(finding.count, 2);
    BOOST_CHECK_EQUAL(finding.lowest_height, SIGNALLED_ACTIVATION_HEIGHT);
    BOOST_CHECK_EQUAL(finding.lowest_hash, header_432->GetBlockHash());
    // A start height of 288 moves everything one window up: at 432 and 440 the deployment is only locked in.
    ArgsManager later;
    later.ForceSetArg("-vbparams", "timewarp:0:0:288:99999999");
    const std::unique_ptr<const CChainParams> later_params = CreateChainParams(later, CBaseChainParams::REGTEST);
    versionbitscache.Clear();
    BOOST_CHECK_EQUAL(FindHeadersBelowTimeFloor(block_index, later_params->GetConsensus()).count, 0);
    // The node that stored the chain has the default parameters and sees nothing.
    versionbitscache.Clear();
    BOOST_CHECK_EQUAL(FindHeadersBelowTimeFloor(block_index, Params().GetConsensus()).count, 0);
    versionbitscache.Clear();
}

BOOST_FIXTURE_TEST_CASE(texts, BasicTestingSetup)
{
    const SoftForkUpgradeFinding p2mr = Finding(Consensus::DEPLOYMENT_P2MR, 136, 1, 136);
    const SoftForkUpgradeFinding maturity = Finding(Consensus::DEPLOYMENT_COINBASE_MATURITY, 3, 441, 443);

    // Nothing found: no warning.
    BOOST_CHECK(SoftForkUpgradeWarning({}, false).empty());
    BOOST_CHECK(SoftForkUpgradeWarning({}, true).empty());

    // One name, two names, each with and without the sentence for a pruned node.
    BOOST_CHECK_EQUAL(SoftForkUpgradeWarning({p2mr}, false).original, WARNING_START + "p2mr" + WARNING_END);
    BOOST_CHECK_EQUAL(SoftForkUpgradeWarning({p2mr}, true).original, WARNING_START + "p2mr" + WARNING_END + PRUNED_SENTENCE);
    BOOST_CHECK_EQUAL(SoftForkUpgradeWarning({maturity}, false).original, WARNING_START + "coinbasematurity" + WARNING_END);
    BOOST_CHECK_EQUAL(SoftForkUpgradeWarning({p2mr, maturity}, false).original, WARNING_START + "p2mr, coinbasematurity" + WARNING_END);
    BOOST_CHECK_EQUAL(SoftForkUpgradeWarning({p2mr, maturity}, true).original, WARNING_START + "p2mr, coinbasematurity" + WARNING_END + PRUNED_SENTENCE);
    // Without a translation, the text shown is the same.
    BOOST_CHECK_EQUAL(SoftForkUpgradeWarning({p2mr}, true).translated, WARNING_START + "p2mr" + WARNING_END + PRUNED_SENTENCE);

    // The log line, for several blocks and for one. It names -reindex-chainstate only with what stops it on a pruned
    // node, for which the line is written as well.
    BOOST_CHECK_EQUAL(SoftForkUpgradeLogLine(p2mr),
                      "Soft fork p2mr: 136 blocks of the active chain (heights 1 to 136) were connected without its rules "
                      "and have not been checked against them since. -reindex checks them again; so does "
                      "-reindex-chainstate, which cannot be used on a pruned node.");
    BOOST_CHECK_EQUAL(SoftForkUpgradeLogLine(maturity),
                      "Soft fork coinbasematurity: 3 blocks of the active chain (heights 441 to 443) were connected "
                      "without its rules and have not been checked against them since. -reindex checks them again; so "
                      "does -reindex-chainstate, which cannot be used on a pruned node.");
    BOOST_CHECK_EQUAL(SoftForkUpgradeLogLine(Finding(Consensus::DEPLOYMENT_P2MR, 1, 6, 6)),
                      "Soft fork p2mr: 1 block of the active chain (height 6) was connected without its rules and has not "
                      "been checked against them since. -reindex checks it again; so does -reindex-chainstate, which "
                      "cannot be used on a pruned node.");

    // Headers that break the block time rules: the log line names the lowest one, and the warning is the same.
    SoftForkUpgradeFinding headers = Finding(Consensus::DEPLOYMENT_TIMEWARP, 15, 136, -1);
    headers.kind = SoftForkUpgradeFinding::Kind::HEADERS_BREAK_RULE;
    headers.lowest_hash = uint256S("0x7a8b");
    BOOST_CHECK_EQUAL(SoftForkUpgradeLogLine(headers),
                      "Soft fork timewarp: 15 stored block headers break its rules (the lowest is "
                      "0000000000000000000000000000000000000000000000000000000000007a8b at height 136). Only -reindex "
                      "removes them: -reindex-chainstate does not check block headers.");
    SoftForkUpgradeFinding one_header = headers;
    one_header.count = 1;
    BOOST_CHECK_EQUAL(SoftForkUpgradeLogLine(one_header),
                      "Soft fork timewarp: 1 stored block header breaks its rules "
                      "(0000000000000000000000000000000000000000000000000000000000007a8b at height 136). Only -reindex "
                      "removes it: -reindex-chainstate does not check block headers.");
    BOOST_CHECK_EQUAL(SoftForkUpgradeWarning({headers}, false).original, WARNING_START + "timewarp" + WARNING_END);
    BOOST_CHECK_EQUAL(SoftForkUpgradeWarning({p2mr, maturity, headers}, true).original,
                      WARNING_START + "p2mr, coinbasematurity, timewarp" + WARNING_END + PRUNED_SENTENCE);
}

BOOST_FIXTURE_TEST_CASE(warning_slot, BasicTestingSetup)
{
    const bilingual_str upgrade = SoftForkUpgradeWarning({Finding(Consensus::DEPLOYMENT_P2MR, 1, 5, 5)}, false);
    const bilingual_str misc = Untranslated("a miscellaneous warning");
    const std::string fork = "Warning: The network does not appear to fully agree! Some miners appear to be experiencing issues.";
    // The warnings before this one in GetWarnings(true): the pre-release warning on a build that is not a release.
    const std::string pre_release = CLIENT_VERSION_IS_RELEASE ? "" : GetWarnings(true).original + "<hr />";

    // A miscellaneous warning set later does not replace it, and comes before it in the full list.
    SetSoftForkUpgradeWarning(upgrade);
    SetMiscWarning(misc);
    BOOST_CHECK_EQUAL(GetWarnings(false).original, upgrade.original);
    BOOST_CHECK_EQUAL(GetWarnings(true).original, pre_release + misc.original + "<hr />" + upgrade.original);
    // The fork warning is more important.
    SetfLargeWorkForkFound(true);
    BOOST_CHECK_EQUAL(GetWarnings(false).original, fork);
    BOOST_CHECK_EQUAL(GetWarnings(true).original, pre_release + misc.original + "<hr />" + upgrade.original + "<hr />" + fork);
    SetfLargeWorkForkFound(false);
    // An empty text clears it.
    SetSoftForkUpgradeWarning(bilingual_str{});
    BOOST_CHECK_EQUAL(GetWarnings(false).original, misc.original);
    BOOST_CHECK_EQUAL(GetWarnings(true).original, pre_release + misc.original);
    SetMiscWarning(bilingual_str{});
}

BOOST_AUTO_TEST_SUITE_END()
