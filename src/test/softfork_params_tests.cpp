// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <chain.h>
#include <chainparams.h>
#include <chainparamsbase.h>
#include <consensus/consensus.h>
#include <consensus/params.h>
#include <policy/policy.h>
#include <script/interpreter.h>
#include <script/standard.h>
#include <sync.h>
#include <test/util/setup_common.h>
#include <tinyformat.h>
#include <util/system.h>
#include <validation.h>
#include <versionbits.h>
#include <versionbitsinfo.h>

#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <boost/test/unit_test.hpp>

namespace {

/** Regtest chain parameters, with one -vbparams argument unless it is empty. */
std::unique_ptr<const CChainParams> RegtestParams(const std::string& vbparams)
{
    ArgsManager args;
    if (!vbparams.empty()) args.ForceSetArg("-vbparams", vbparams);
    return CreateChainParams(args, CBaseChainParams::REGTEST);
}

void CheckDeployment(const Consensus::BIP9Deployment& got, const Consensus::BIP9Deployment& expected, const std::string& context)
{
    BOOST_CHECK_MESSAGE(got.bit == expected.bit, strprintf("%s: bit %d, expected %d", context, got.bit, expected.bit));
    BOOST_CHECK_MESSAGE(got.nStartTime == expected.nStartTime, strprintf("%s: nStartTime %d, expected %d", context, got.nStartTime, expected.nStartTime));
    BOOST_CHECK_MESSAGE(got.nTimeout == expected.nTimeout, strprintf("%s: nTimeout %d, expected %d", context, got.nTimeout, expected.nTimeout));
    BOOST_CHECK_MESSAGE(got.nStartHeight == expected.nStartHeight, strprintf("%s: nStartHeight %d, expected %d", context, got.nStartHeight, expected.nStartHeight));
    BOOST_CHECK_MESSAGE(got.nTimeoutHeight == expected.nTimeoutHeight, strprintf("%s: nTimeoutHeight %d, expected %d", context, got.nTimeoutHeight, expected.nTimeoutHeight));
    BOOST_CHECK_MESSAGE(got.nLockedInPeriods == expected.nLockedInPeriods, strprintf("%s: nLockedInPeriods %d, expected %d", context, got.nLockedInPeriods, expected.nLockedInPeriods));
}

/** The deployments of p2mr, coinbasematurity and timewarp, with the bit each one signals on every network. */
struct NewDeployment {
    Consensus::DeploymentPos pos;
    std::string name;
    int bit;
};
const std::vector<NewDeployment> NEW_DEPLOYMENTS{
    {Consensus::DEPLOYMENT_P2MR, "p2mr", 6},
    {Consensus::DEPLOYMENT_COINBASE_MATURITY, "coinbasematurity", 7},
    {Consensus::DEPLOYMENT_TIMEWARP, "timewarp", 8},
};

std::string DescribeDeployment(const Consensus::BIP9Deployment& d)
{
    return strprintf("bit %d, nStartTime %d, nTimeout %d, nStartHeight %d, nTimeoutHeight %d", d.bit, d.nStartTime, d.nTimeout, d.nStartHeight, d.nTimeoutHeight);
}

/** Clears the global version bits cache when it goes out of scope, however the scope is left. The cache holds
 *  states by block index, so it must not outlive a chain that a test built for itself. cs_main must be held. */
struct ScopedVersionBitsCacheClear {
    ~ScopedVersionBitsCacheClear() { versionbitscache.Clear(); }
};

} // namespace

BOOST_FIXTURE_TEST_SUITE(softfork_params_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(vbparams_forms)
{
    const auto defaults = RegtestParams("");

    struct Form {
        std::string fields;
        int64_t start_time;
        int64_t timeout;
        int64_t start_height;
        int64_t timeout_height;
    };
    const std::vector<Form> forms{
        // Height-based (start and end 0): a height that is not given is 0.
        {"0:0", 0, 0, 0, 0},
        {"0:0:288", 0, 0, 288, 0},
        {"0:0:288:99999999", 0, 0, 288, 99999999},
        // Time-based, always active and never active: the heights are not used and are 0.
        {"1199145601:1230767999", 1199145601, 1230767999, 0, 0},
        {"-1:0", Consensus::BIP9Deployment::ALWAYS_ACTIVE, 0, 0, 0},
        {"-2:0", Consensus::BIP9Deployment::NEVER_ACTIVE, 0, 0, 0},
    };

    // Every deployment is found by its name, and only that deployment changes.
    for (int i = 0; i < (int)Consensus::MAX_VERSION_BITS_DEPLOYMENTS; ++i) {
        const std::string name = VersionBitsDeploymentInfo[i].name;
        for (const Form& form : forms) {
            const std::string arg = name + ":" + form.fields;
            const auto params = RegtestParams(arg);
            for (int j = 0; j < (int)Consensus::MAX_VERSION_BITS_DEPLOYMENTS; ++j) {
                Consensus::BIP9Deployment expected = defaults->GetConsensus().vDeployments[j];
                if (j == i) {
                    expected.nStartTime = form.start_time;
                    expected.nTimeout = form.timeout;
                    expected.nStartHeight = form.start_height;
                    expected.nTimeoutHeight = form.timeout_height;
                }
                CheckDeployment(params->GetConsensus().vDeployments[j], expected, strprintf("-vbparams=%s, deployment %s", arg, VersionBitsDeploymentInfo[j].name));
            }
        }
    }
    BOOST_CHECK_EXCEPTION(RegtestParams("nosuchdeployment:0:0"), std::runtime_error, HasReason("Invalid deployment (nosuchdeployment)"));

    // With start and end 0 (start height 0, timeout height 0), the window [0, 143] is DEFINED, as the genesis
    // block's window always is; [144, 287] is STARTED and locks in at its end whatever the blocks signal, because
    // it ends past the timeout height; [288, 431] is LOCKED_IN and the deployment is ACTIVE from block 432.
    const int period = defaults->GetConsensus().nMinerConfirmationWindow;
    BOOST_REQUIRE_EQUAL(period, 144);
    std::vector<CBlockIndex> chain(3 * period); // heights 0 to 431, none signalling
    for (size_t height = 0; height < chain.size(); ++height) {
        chain[height].nHeight = height;
        chain[height].pprev = height > 0 ? &chain[height - 1] : nullptr;
        chain[height].nVersion = VERSIONBITS_TOP_BITS;
        chain[height].BuildSkip();
    }
    for (int i = 0; i < (int)Consensus::MAX_VERSION_BITS_DEPLOYMENTS; ++i) {
        const auto pos = static_cast<Consensus::DeploymentPos>(i);
        const std::string arg = std::string(VersionBitsDeploymentInfo[i].name) + ":0:0";
        const auto params = RegtestParams(arg);
        const Consensus::Params& consensus = params->GetConsensus();
        VersionBitsCache cache;
        // The state of the block at this height, i.e. the state read with its parent.
        const auto state_of_block = [&](int height) { return VersionBitsState(&chain[height - 1], consensus, pos, cache); };
        BOOST_CHECK_MESSAGE(state_of_block(143) == ThresholdState::DEFINED, arg + ": block 143 not DEFINED");
        BOOST_CHECK_MESSAGE(state_of_block(144) == ThresholdState::STARTED, arg + ": block 144 not STARTED");
        BOOST_CHECK_MESSAGE(state_of_block(287) == ThresholdState::STARTED, arg + ": block 287 not STARTED");
        BOOST_CHECK_MESSAGE(state_of_block(288) == ThresholdState::LOCKED_IN, arg + ": block 288 not LOCKED_IN");
        BOOST_CHECK_MESSAGE(state_of_block(431) == ThresholdState::LOCKED_IN, arg + ": block 431 not LOCKED_IN");
        BOOST_CHECK_MESSAGE(state_of_block(432) == ThresholdState::ACTIVE, arg + ": block 432 not ACTIVE");
        BOOST_CHECK_EQUAL(VersionBitsStateSinceHeight(&chain[431], consensus, pos, cache), 432);
    }
}

BOOST_AUTO_TEST_CASE(mainnet)
{
    ArgsManager args;
    const auto params = CreateChainParams(args, CBaseChainParams::MAIN);
    const Consensus::Params& consensus = params->GetConsensus();
    BOOST_REQUIRE_EQUAL(consensus.nMinerConfirmationWindow, 40U);
    BOOST_REQUIRE_EQUAL(consensus.nRuleChangeActivationThreshold, 39U);

    // Height-based (start and timeout times 0), signalling from the start height, with no deadline.
    const std::vector<int64_t> start_heights{1300000, 1250000, 1250000};
    BOOST_REQUIRE_EQUAL(start_heights.size(), NEW_DEPLOYMENTS.size());
    for (size_t i = 0; i < NEW_DEPLOYMENTS.size(); ++i) {
        const NewDeployment& deployment = NEW_DEPLOYMENTS[i];
        Consensus::BIP9Deployment expected;
        expected.bit = deployment.bit;
        expected.nStartHeight = start_heights[i];
        expected.nTimeoutHeight = 99999999;
        // Locked in for 504 windows (20,160 blocks, two weeks of 60-second blocks) before the rules apply.
        expected.nLockedInPeriods = 504;
        CheckDeployment(consensus.vDeployments[deployment.pos], expected, "mainnet " + deployment.name);

        // The name used by getblockchaininfo, getblocktemplate and -vbparams; getblocktemplate sets the bit for
        // callers that do not list the rule, and does not refuse them once it is active.
        BOOST_CHECK_EQUAL(VersionBitsDeploymentInfo[deployment.pos].name, deployment.name);
        BOOST_CHECK(VersionBitsDeploymentInfo[deployment.pos].gbt_force);
    }
}

BOOST_AUTO_TEST_CASE(locked_in_periods)
{
    // Only the three deployments on mainnet stay locked in for more than one window; every other deployment on
    // every network keeps the single locked-in window that the released nodes use.
    for (const auto& network : {CBaseChainParams::MAIN, CBaseChainParams::TESTNET, CBaseChainParams::REGTEST}) {
        ArgsManager args;
        const auto params = CreateChainParams(args, network);
        for (int i = 0; i < (int)Consensus::MAX_VERSION_BITS_DEPLOYMENTS; ++i) {
            const auto pos = static_cast<Consensus::DeploymentPos>(i);
            const bool delayed = network == CBaseChainParams::MAIN &&
                                 (pos == Consensus::DEPLOYMENT_P2MR || pos == Consensus::DEPLOYMENT_COINBASE_MATURITY || pos == Consensus::DEPLOYMENT_TIMEWARP);
            BOOST_CHECK_MESSAGE(params->GetConsensus().vDeployments[i].nLockedInPeriods == (delayed ? 504 : 1),
                                strprintf("%s %s: nLockedInPeriods %d", network, VersionBitsDeploymentInfo[i].name, params->GetConsensus().vDeployments[i].nLockedInPeriods));
        }
    }

    // -vbparams takes the number of locked-in windows as an optional sixth field, for that deployment only.
    const auto defaults = RegtestParams("");
    const std::vector<std::pair<std::string, int>> forms{
        {"p2mr:0:0:144:99999999", 1}, {"p2mr:0:0:144:99999999:1", 1}, {"p2mr:0:0:144:99999999:3", 3},
        {"p2mr:0:0:144:99999999:504", 504}, {"p2mr:0:0:144:99999999:2147483647", 2147483647}};
    for (const auto& form : forms) {
        const std::string& arg = form.first;
        const int expected = form.second;
        const auto params = RegtestParams(arg);
        for (int j = 0; j < (int)Consensus::MAX_VERSION_BITS_DEPLOYMENTS; ++j) {
            const int want = j == Consensus::DEPLOYMENT_P2MR ? expected : defaults->GetConsensus().vDeployments[j].nLockedInPeriods;
            BOOST_CHECK_MESSAGE(params->GetConsensus().vDeployments[j].nLockedInPeriods == want,
                                strprintf("-vbparams=%s, deployment %s", arg, VersionBitsDeploymentInfo[j].name));
        }
    }
    for (const std::string& field : {"0", "-1", "x", "", "1.5", " 2", "2147483648"}) {
        BOOST_CHECK_EXCEPTION(RegtestParams("p2mr:0:0:144:99999999:" + field), std::runtime_error,
                              HasReason(strprintf("Invalid nLockedInPeriods (%s), expecting a whole number of at least 1", field)));
    }
    BOOST_CHECK_EXCEPTION(RegtestParams("p2mr:0:0:144:99999999:3:1"), std::runtime_error,
                          HasReason("Version bits parameters malformed, expecting deployment:start:end[:heightstart:heightend[:lockedinperiods]]"));
}

BOOST_AUTO_TEST_CASE(testnet_starts)
{
    // Regtest: never active unless -vbparams sets them.
    const auto regtest = RegtestParams("");
    for (const NewDeployment& deployment : NEW_DEPLOYMENTS) {
        Consensus::BIP9Deployment expected;
        expected.bit = deployment.bit;
        expected.nStartTime = Consensus::BIP9Deployment::NEVER_ACTIVE;
        expected.nTimeout = Consensus::BIP9Deployment::NO_TIMEOUT;
        CheckDeployment(regtest->GetConsensus().vDeployments[deployment.pos], expected, "regtest " + deployment.name);
    }

    // Testnet: either none of the three is scheduled, or all three are height-based with no deadline,
    // coinbasematurity and timewarp from the same start height and p2mr from 1,000 blocks later.
    ArgsManager args;
    const auto testnet = CreateChainParams(args, CBaseChainParams::TESTNET);
    const Consensus::Params& consensus = testnet->GetConsensus();
    for (const NewDeployment& deployment : NEW_DEPLOYMENTS) {
        BOOST_CHECK_MESSAGE(consensus.vDeployments[deployment.pos].bit == deployment.bit, "testnet " + deployment.name + ": wrong bit");
    }
    const Consensus::BIP9Deployment& p2mr = consensus.vDeployments[Consensus::DEPLOYMENT_P2MR];
    const Consensus::BIP9Deployment& maturity = consensus.vDeployments[Consensus::DEPLOYMENT_COINBASE_MATURITY];
    const Consensus::BIP9Deployment& timewarp = consensus.vDeployments[Consensus::DEPLOYMENT_TIMEWARP];
    const auto never_active = [](const Consensus::BIP9Deployment& d) {
        return d.nStartTime == Consensus::BIP9Deployment::NEVER_ACTIVE;
    };
    const auto starts_at = [](const Consensus::BIP9Deployment& d, int64_t start_height) {
        return d.nStartTime == 0 && d.nTimeout == 0 && d.nStartHeight == start_height && d.nTimeoutHeight == 99999999;
    };
    const bool not_scheduled = never_active(p2mr) && never_active(maturity) && never_active(timewarp);
    const int64_t start_height = maturity.nStartHeight;
    const bool scheduled = start_height > 0 && start_height % consensus.nMinerConfirmationWindow == 0 &&
                           starts_at(maturity, start_height) && starts_at(timewarp, start_height) &&
                           starts_at(p2mr, start_height + 1000);
    BOOST_CHECK_MESSAGE(not_scheduled || scheduled,
                        strprintf("testnet: p2mr %s; coinbasematurity %s; timewarp %s",
                                  DescribeDeployment(p2mr), DescribeDeployment(maturity), DescribeDeployment(timewarp)));
}

BOOST_AUTO_TEST_CASE(predicates)
{
    // IsP2MREnabled and IsTimewarpEnabled give the state of their own deployment for the block after the one
    // they are given: on a regtest chain whose blocks do not signal, with -vbparams=<name>:0:0, ACTIVE from
    // block 432 (see vbparams_forms).
    std::vector<CBlockIndex> chain(432); // heights 0 to 431
    for (size_t height = 0; height < chain.size(); ++height) {
        chain[height].nHeight = height;
        chain[height].pprev = height > 0 ? &chain[height - 1] : nullptr;
        chain[height].nVersion = VERSIONBITS_TOP_BITS;
        chain[height].BuildSkip();
    }
    struct Case {
        std::string vbparams;
        bool p2mr;
        bool timewarp;
    };
    const std::vector<Case> cases{
        {"", false, false},
        {"p2mr:0:0", true, false},
        {"timewarp:0:0", false, true},
        {"coinbasematurity:0:0", false, false},
    };
    LOCK(cs_main);
    // Declared after the chain and the lock, so the cache is cleared before either goes away, also if a check throws.
    ScopedVersionBitsCacheClear clear_cache_at_end;
    for (const Case& c : cases) {
        const auto params = RegtestParams(c.vbparams);
        const Consensus::Params& consensus = params->GetConsensus();
        // The global cache holds states by block index; this chain is local and the parameters change.
        versionbitscache.Clear();
        const std::string context = "-vbparams=" + c.vbparams;
        BOOST_CHECK_MESSAGE(!IsP2MREnabled(nullptr, consensus), context + ": p2mr active for the genesis block");
        BOOST_CHECK_MESSAGE(!IsP2MREnabled(&chain[430], consensus), context + ": p2mr active for block 431");
        BOOST_CHECK_MESSAGE(IsP2MREnabled(&chain[431], consensus) == c.p2mr, context + ": p2mr state for block 432");
        BOOST_CHECK_MESSAGE(!IsTimewarpEnabled(nullptr, consensus), context + ": timewarp active for the genesis block");
        BOOST_CHECK_MESSAGE(!IsTimewarpEnabled(&chain[430], consensus), context + ": timewarp active for block 431");
        BOOST_CHECK_MESSAGE(IsTimewarpEnabled(&chain[431], consensus) == c.timewarp, context + ": timewarp state for block 432");
    }
}

BOOST_AUTO_TEST_CASE(p2mr_activation_height)
{
    // The height that the wallet names before the p2mr soft fork is active. It is never above the height at which the
    // rules begin to apply, it rises as long as blocks do not signal, and it does not change from the lock-in on.
    const int period = 144;
    const int first_signalling = 5 * period;
    std::vector<CBlockIndex> chain(12 * period);
    for (int height = 0; height < (int)chain.size(); ++height) {
        chain[height].nHeight = height;
        chain[height].pprev = height > 0 ? &chain[height - 1] : nullptr;
        chain[height].nVersion = VERSIONBITS_TOP_BITS | (height >= first_signalling ? 1 << 6 : 0);
        chain[height].BuildSkip();
    }
    LOCK(cs_main);
    ScopedVersionBitsCacheClear clear_cache_at_end;
    {
        // Signalling can begin with block 432, the first window from block 300 on. Three windows between lock-in and
        // activation.
        const auto params = RegtestParams("p2mr:0:0:300:99999999:3");
        const Consensus::Params& consensus = params->GetConsensus();
        versionbitscache.Clear();
        const int locked_in = first_signalling + period;
        const int active = locked_in + 3 * period;
        BOOST_CHECK(P2MRActivationHeight(nullptr, consensus) == 432 + 4 * period);
        for (int height = 1; height <= (int)chain.size(); ++height) {
            const CBlockIndex* prev = &chain[height - 1];
            const int window = height / period * period;
            const int expected = height < 432 ? 432 + 4 * period : height < locked_in ? window + 4 * period : active;
            const Optional<int> got = P2MRActivationHeight(prev, consensus);
            BOOST_CHECK_MESSAGE(got && *got == expected, strprintf("block %d: %d, expected %d", height, got ? *got : -1, expected));
            BOOST_CHECK_EQUAL(IsP2MREnabled(prev, consensus), height >= active);
        }
    }
    {
        // On mainnet, before signalling begins
        ArgsManager args;
        const auto params = CreateChainParams(args, CBaseChainParams::MAIN);
        versionbitscache.Clear();
        BOOST_CHECK(P2MRActivationHeight(nullptr, params->GetConsensus()) == 1320200);
        BOOST_CHECK(P2MRActivationHeight(&chain.back(), params->GetConsensus()) == 1320200);
    }
    {
        // Not scheduled, and always active
        versionbitscache.Clear();
        BOOST_CHECK(!P2MRActivationHeight(&chain.back(), RegtestParams("")->GetConsensus()));
        BOOST_CHECK(P2MRActivationHeight(&chain.back(), RegtestParams("p2mr:-1:0")->GetConsensus()) == 0);
    }
}

BOOST_AUTO_TEST_CASE(constants)
{
    // P2MR (BIP 360). The script flag has a bit of its own. It is one of the flags transactions are relayed with,
    // whether or not blocks enforce the rules yet, so the mempool never holds a spend that breaks them. It is not
    // one of the mandatory flags.
    BOOST_CHECK_EQUAL(static_cast<unsigned int>(SCRIPT_VERIFY_P2MR), 1U << 21);
    BOOST_CHECK(STANDARD_SCRIPT_VERIFY_FLAGS & SCRIPT_VERIFY_P2MR);
    BOOST_CHECK(STANDARD_NOT_MANDATORY_VERIFY_FLAGS & SCRIPT_VERIFY_P2MR);
    BOOST_CHECK(!(MANDATORY_SCRIPT_VERIFY_FLAGS & SCRIPT_VERIFY_P2MR));
    // A program of 32 bytes, and a control block of one byte and up to 128 nodes of 32 bytes.
    BOOST_CHECK_EQUAL(WITNESS_V2_P2MR_SIZE, 32U);
    BOOST_CHECK_EQUAL(P2MR_CONTROL_BASE_SIZE, 1U);
    BOOST_CHECK_EQUAL(P2MR_CONTROL_MAX_SIZE, 4097U);

    // Coinbase maturity: 10 blocks, and 100 for coinbase outputs created once the coinbasematurity deployment is
    // active. Peg-out outputs of MWEB keep their own maturity.
    BOOST_CHECK_EQUAL(COINBASE_MATURITY, 10);
    BOOST_CHECK_EQUAL(COINBASE_MATURITY_EXTENDED, 100);
    BOOST_CHECK_EQUAL(PEGOUT_MATURITY, 6);

    // Block time rules. The future limit of two hours is unchanged. A block's time must not be earlier than the time
    // of the block 23 below it, so the rule tightens the block timestamps the difficulty calculation uses. The span
    // of 0 seconds lies below the least span that calculation counts, a third of 24 target spacings on every network.
    BOOST_CHECK_EQUAL(MAX_FUTURE_BLOCK_TIME, 7200);
    BOOST_CHECK_EQUAL(TIMESTAMP_WINDOW, MAX_FUTURE_BLOCK_TIME);
    BOOST_CHECK_EQUAL(TIMEWARP_SPAN_DEPTH, 23);
    BOOST_CHECK_EQUAL(TIMEWARP_MIN_SPAN, 0);
    for (const std::string& network : {CBaseChainParams::MAIN, CBaseChainParams::TESTNET, CBaseChainParams::REGTEST}) {
        ArgsManager args;
        const auto params = CreateChainParams(args, network);
        BOOST_CHECK_MESSAGE(TIMEWARP_MIN_SPAN <= (TIMEWARP_SPAN_DEPTH + 1) * params->GetConsensus().nPowTargetSpacing / 3, network);
    }
}

BOOST_AUTO_TEST_SUITE_END()
