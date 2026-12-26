// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_SOFTFORK_UPGRADE_H
#define BITCOIN_SOFTFORK_UPGRADE_H

/**
 * A warning at start for a data directory that was used without the rules of a soft fork after that soft fork
 * became active.
 *
 * Why it exists. A version that does not know a soft fork connects blocks without its rules. If its chain holds
 * a block that breaks them and the operator then upgrades, the new version finds that block already connected.
 * Blocks in the active chain are not connected a second time at start, so the node keeps a chain that upgraded
 * nodes reject, and a miner on it loses its blocks, until the valid chain has more work or the operator
 * restarts with -reindex. The node cannot repair this cheaply, but it can know that it happened and say so.
 *
 * How it knows.
 * - Rules that ConnectBlock checks (p2mr, coinbasematurity): ConnectBlock sets a status bit in the block index
 *   entry (BLOCK_CHECKED_*, chain.h) when it accepts a block with the rule in force. An older version keeps
 *   the bits it finds and sets none. At start, a block of the active chain at or above the activation height
 *   without the bit was connected without the rule. The bit is also set when scripts were skipped for an
 *   ancestor of the assumed-valid block: that is the trust -assumevalid means for every script rule.
 * - The block time rules (timewarp) are checked when a header is stored, not in ConnectBlock, so no bit set
 *   there can cover them. They need none: the stored headers hold everything the rule uses, so each one from
 *   the start height of the deployment on is tested again at start. That finds the headers that break the rule,
 *   on any branch. Until -reindex removes such a header the node keeps treating it as known: a known header is
 *   not tested again when its block arrives, so the node can still connect that block.
 *
 * What it does not cover. The mwebkernel soft fork of 3.3.0: versions 3.3.x connect blocks under it without a
 * bit, so a bit introduced now could not tell them from a version older than 3.3.0.
 *
 * What it does. It logs what it found and sets a warning that the RPCs and the GUI show (warnings.h). It never
 * changes the block index or the chain, and nothing that validates blocks or chooses the best chain reads the
 * status bits.
 *
 * How its neighbours fit. chain.h defines the bits; ConnectBlock (validation.cpp) sets them; init.cpp calls
 * WarnAboutSoftForkUpgrade once, after the chain tip is loaded; warnings.cpp holds the text.
 *
 * Adding a soft fork whose rules ConnectBlock checks: give it a BLOCK_CHECKED_* bit, set the bit in ConnectBlock
 * from the value that switches the rule on, and add a row to TRACKED_RULES in softfork_upgrade.cpp. A release
 * that changes what an existing rule checks, or from which height, must use a new bit for it: the blocks marked
 * so far were checked against the old form.
 *
 * Threads, locks and cost. The functions that look at the chain need cs_main (they read block index entries and
 * the version bits cache); the two that only format text need no lock. Init calls WarnAboutSoftForkUpgrade once,
 * on the init thread, before the node connects to peers or answers RPC calls, and holds cs_main for the whole
 * check. At every start the check walks the active chain from the tip down to each tracked rule's activation
 * height: about 0.25 microseconds per block and rule, measured on index entries scattered in memory as the load
 * of an index of mainnet size leaves them, so about 0.13 s per rule for each year of blocks since activation, and
 * nothing before activation. The scan of the stored headers for the block time rules runs where a network
 * schedules them, as the main network does; FindHeadersBelowTimeFloor says what it costs.
 */

#include <consensus/params.h>
#include <sync.h>
#include <uint256.h>
#include <util/translation.h>
#include <validation.h>

#include <cstdint>
#include <string>
#include <vector>

/** What the check found for one deployment. */
struct SoftForkUpgradeFinding {
    enum class Kind {
        UNCHECKED_BLOCKS,   //!< blocks of the active chain that were connected without the rule
        HEADERS_BREAK_RULE, //!< stored headers that break the rule
    };
    Consensus::DeploymentPos deployment{Consensus::MAX_VERSION_BITS_DEPLOYMENTS}; //!< set by the caller
    Kind kind{Kind::UNCHECKED_BLOCKS};
    int count{0};           //!< number of such blocks or headers; findings with 0 are not reported
    int lowest_height{-1};  //!< height of the lowest one
    int highest_height{-1}; //!< height of the highest one (UNCHECKED_BLOCKS)
    uint256 lowest_hash;    //!< hash of the lowest one (HEADERS_BREAK_RULE; the smaller hash if two share a height)
};

/**
 * Count the blocks from tip down to from_height, both included, whose status lacks checked_bit.
 * @param[in] tip           last block of the chain to walk; nullptr gives an empty result
 * @param[in] from_height   lowest height to look at; heights below 1 are never looked at, because the genesis
 *                          block is not connected through ConnectBlock and never carries a bit
 * @param[in] checked_bit   one of the BLOCK_CHECKED_* bits
 * @return count, lowest_height and highest_height; the other members are left for the caller
 * Cost: one step per block from tip to from_height, no lookups.
 */
SoftForkUpgradeFinding FindUncheckedBlocks(const CBlockIndex* tip, int from_height, uint32_t checked_bit) EXCLUSIVE_LOCKS_REQUIRED(cs_main);

/**
 * Count the entries of the block index whose time is below the minimum the block time rules give for them
 * (GetMinimumBlockTime of the parent), on any branch, with or without block data. Entries that are marked
 * invalid are left out: the node never follows them. (At start every descendant of an entry marked invalid is
 * marked too, by BlockManager::LoadBlockIndex.)
 * Returns at once with an empty result when the timewarp deployment can never be active (testnet, and regtest
 * unless -vbparams sets it). Where the deployment is scheduled by height, entries below its start height are left
 * out: the rules are not in force for them on any branch.
 * @return deployment DEPLOYMENT_TIMEWARP, kind HEADERS_BREAK_RULE, count, lowest_height and lowest_hash
 * Cost: one call of GetMinimumBlockTime per index entry at or above the start height (a median of 11 times, two
 * ancestor lookups and one cached version bits state): 2 to 4 microseconds each on an index of 1.15 million
 * entries scattered in memory, as the load of the main network's index leaves them (measured twice, under
 * different loads of one machine), and 0.3 to 0.45 on regtest. The entries below the start height cost one step
 * of the walk over the map each, 0.1 to 0.25 s for 1.15 million.
 */
SoftForkUpgradeFinding FindHeadersBelowTimeFloor(const BlockMap& block_index, const Consensus::Params& params) EXCLUSIVE_LOCKS_REQUIRED(cs_main);

/**
 * Run both checks: the blocks of the chain that ends at tip, and the stored headers (FindHeadersBelowTimeFloor
 * says which of them).
 * @param[in] tip          the tip of the active chain; nullptr (no chain loaded yet, as during -reindex and
 *                         -reindex-chainstate) leaves out the check of the blocks
 * @param[in] block_index  every stored entry, for the check of the headers
 * @param[in] params       the consensus parameters, with the deployment schedule
 * @return one finding per affected deployment, in the order of Consensus::DeploymentPos; empty if there is
 *         nothing to report
 * Cost (the figures are in the file comment): per tracked deployment, one version bits lookup per window from
 * tip to the activation height (what getblockchaininfo does), then FindUncheckedBlocks from tip to the
 * activation height; then FindHeadersBelowTimeFloor.
 */
std::vector<SoftForkUpgradeFinding> CheckSoftForkUpgrade(const CBlockIndex* tip, const BlockMap& block_index, const Consensus::Params& params) EXCLUSIVE_LOCKS_REQUIRED(cs_main);

/** The log line for one finding (no newline). */
std::string SoftForkUpgradeLogLine(const SoftForkUpgradeFinding& finding);

/** The warning for the RPCs and the GUI; empty if findings is empty. pruned adds what -reindex means on a
 *  pruned node. */
bilingual_str SoftForkUpgradeWarning(const std::vector<SoftForkUpgradeFinding>& findings, bool pruned);

/** Called once by init after the chain tip is loaded: runs the check, logs the result and sets or clears the
 *  warning. pruned is whether block files have been pruned (fHavePruned). */
void WarnAboutSoftForkUpgrade(const CBlockIndex* tip, const BlockMap& block_index, const Consensus::Params& params, bool pruned) EXCLUSIVE_LOCKS_REQUIRED(cs_main);

#endif // BITCOIN_SOFTFORK_UPGRADE_H
