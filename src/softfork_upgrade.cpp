// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The check at start for blocks that a version without the rules of an active soft fork connected. What it
// does and why is described in softfork_upgrade.h.

#include <softfork_upgrade.h>

#include <chain.h>
#include <logging.h>
#include <tinyformat.h>
#include <util/string.h>
#include <versionbits.h>
#include <versionbitsinfo.h>
#include <warnings.h>

#include <algorithm>
#include <cassert>

namespace {
/** The deployments whose rules ConnectBlock checks, and the status bit it sets for each, in the order of
 *  Consensus::DeploymentPos (the order of the names in the warning). */
struct TrackedRule {
    Consensus::DeploymentPos deployment;
    uint32_t checked_bit;
};
constexpr TrackedRule TRACKED_RULES[] = {
    {Consensus::DEPLOYMENT_P2MR, BLOCK_CHECKED_P2MR},
    {Consensus::DEPLOYMENT_COINBASE_MATURITY, BLOCK_CHECKED_COINBASE_MATURITY},
};

/** Height of the first block of the chain ending at tip for which the deployment is active; -1 if it is not
 *  active for the block after tip. (The state must be asked first: the "since" height is 0 for a deployment
 *  that is not active as well.) */
int ActiveFromHeight(const CBlockIndex* tip, const Consensus::Params& params, Consensus::DeploymentPos pos) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (VersionBitsState(tip, params, pos, versionbitscache) != ThresholdState::ACTIVE) return -1;
    return VersionBitsStateSinceHeight(tip, params, pos, versionbitscache);
}

/** The name getblockchaininfo lists the deployment under. */
std::string DeploymentName(Consensus::DeploymentPos pos)
{
    assert(pos < Consensus::MAX_VERSION_BITS_DEPLOYMENTS);
    return VersionBitsDeploymentInfo[pos].name;
}

/** The log line for blocks of the active chain that were connected without the rules of a deployment. */
std::string UncheckedBlocksLine(const std::string& name, const SoftForkUpgradeFinding& finding)
{
    if (finding.count == 1) {
        return strprintf("Soft fork %s: 1 block of the active chain (height %d) was connected without its rules and "
                         "has not been checked against them since. -reindex checks it again; so does "
                         "-reindex-chainstate, which cannot be used on a pruned node.",
                         name, finding.lowest_height);
    }
    return strprintf("Soft fork %s: %d blocks of the active chain (heights %d to %d) were connected without its rules "
                     "and have not been checked against them since. -reindex checks them again; so does "
                     "-reindex-chainstate, which cannot be used on a pruned node.",
                     name, finding.count, finding.lowest_height, finding.highest_height);
}
} // namespace

SoftForkUpgradeFinding FindUncheckedBlocks(const CBlockIndex* tip, int from_height, uint32_t checked_bit)
{
    AssertLockHeld(cs_main);
    SoftForkUpgradeFinding finding;
    // The genesis block returns before the end of ConnectBlock, so it never carries a bit. With a deployment that
    // is always active the activation height is 0, and starting there would count the genesis block every time.
    const int lowest = std::max(from_height, 1);
    for (const CBlockIndex* pindex = tip; pindex != nullptr && pindex->nHeight >= lowest; pindex = pindex->pprev) {
        if (pindex->nStatus & checked_bit) continue;
        if (finding.count == 0) finding.highest_height = pindex->nHeight;
        finding.lowest_height = pindex->nHeight;
        ++finding.count;
    }
    return finding;
}

std::vector<SoftForkUpgradeFinding> CheckSoftForkUpgrade(const CBlockIndex* tip, const Consensus::Params& params)
{
    AssertLockHeld(cs_main);
    std::vector<SoftForkUpgradeFinding> findings;
    // Without a tip no block has been connected yet (-reindex and -reindex-chainstate connect them later).
    if (tip != nullptr) {
        for (const TrackedRule& rule : TRACKED_RULES) {
            const int active_from = ActiveFromHeight(tip, params, rule.deployment);
            if (active_from < 0) continue;
            SoftForkUpgradeFinding finding = FindUncheckedBlocks(tip, active_from, rule.checked_bit);
            if (finding.count == 0) continue;
            finding.deployment = rule.deployment;
            findings.push_back(finding);
        }
    }
    return findings;
}

std::string SoftForkUpgradeLogLine(const SoftForkUpgradeFinding& finding)
{
    return UncheckedBlocksLine(DeploymentName(finding.deployment), finding);
}

bilingual_str SoftForkUpgradeWarning(const std::vector<SoftForkUpgradeFinding>& findings, bool pruned)
{
    if (findings.empty()) return {};
    std::vector<std::string> names;
    for (const SoftForkUpgradeFinding& finding : findings) names.push_back(DeploymentName(finding.deployment));
    bilingual_str warning = strprintf(_("Warning: an older version was used on this data directory after a soft fork "
                                        "became active (%s). The blocks it accepted were not checked against the new "
                                        "rules, so this node may be on a chain that other nodes reject, and blocks "
                                        "mined on such a chain are lost. Restart once with -reindex."),
                                      Join(names, ", "));
    // A pruned node has deleted the block files that -reindex reads, so -reindex downloads them again.
    if (pruned) warning += Untranslated(" ") + _("This node is pruned, so -reindex will download the whole chain again.");
    return warning;
}

void WarnAboutSoftForkUpgrade(const CBlockIndex* tip, const Consensus::Params& params, bool pruned)
{
    AssertLockHeld(cs_main);
    const std::vector<SoftForkUpgradeFinding> findings = CheckSoftForkUpgrade(tip, params);
    for (const SoftForkUpgradeFinding& finding : findings) {
        LogPrintf("%s\n", SoftForkUpgradeLogLine(finding));
    }
    const bilingual_str warning = SoftForkUpgradeWarning(findings, pruned);
    if (!warning.empty()) LogPrintf("%s\n", warning.original);
    SetSoftForkUpgradeWarning(warning);
}
