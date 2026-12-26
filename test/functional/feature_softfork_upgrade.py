#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test a data directory that was used without the rules of a soft fork after the soft fork became active.

With the default parameters the p2mr, coinbasematurity and timewarp deployments are never active on regtest, so a
node decides blocks and headers as a version without those rules does. Restarting the same data directory with
-vbparams=<name>:-1:0 (the rule always active) stands for upgrading after the rule became active.

Nodes 0 and 1 share a chain of 150 blocks made with no rule active, in which each rule is broken once:
block 111 spends the coinbase of block 100 at depth 11 (coinbasematurity), block 116 spends an OP_2 <32 bytes>
output with a one-element witness (p2mr), and block 136 is stamped earlier than block 113, the block 23 below it,
which is stamped ahead of its place in the chain (timewarp). With each rule switched on in turn the test checks
- the affected state: the node keeps its chain, and says so at start, in debug.log (with the heights) and in the
  warnings field of getnetworkinfo, getblockchaininfo and getmininginfo;
- that -reindex-chainstate (node 1) repairs the two block rules and not the block time rule, whose warning stays,
  and that -reindex (node 0) repairs all three and keeps the wallet;
- that the warning is gone after the repair, also at the next start (the marks of the blocks connected again were
  written), and that the marks of one rule do not count for another.

Nodes 2 and 3 cover the cases that chain does not reach: a chain made or synced with the rules never warns, and the
genesis block is not counted; a node upgraded before the activation height never warns; after a later run without
the rules only the blocks of that run count; blocks that left the active chain no longer count; -checklevel=4
checks again, and marks, the blocks it connects; the lowest height counted is 1.

Node 2 then checks the sentence for a pruned node: the warning ends with it once the node has pruned block files,
and not while a node in prune mode has pruned nothing; and -reindex-chainstate, which the log line says a pruned
node cannot use, is refused in prune mode.
"""

from decimal import Decimal
import os
import shutil

from test_framework.blocktools import create_block, create_coinbase
from test_framework.messages import COIN, COutPoint, CTransaction, CTxIn, CTxInWitness, CTxOut, sha256
from test_framework.script import CScript, OP_2, OP_NOP, OP_RETURN
# The texts are shared with feature_softfork_upgrade_compat.py.
from test_framework.softfork_upgrade import ANY_FINDING, blocks_line, headers_line, warning
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

# Time of block 0 of the shared chain; blocks 1 to 150 follow 61 seconds apart, except block 113, which is
# stamped 5,000 seconds ahead of its place. Block 136, the block 23 above it, is then the one block of the chain
# that is earlier than the block 23 below it.
BASE_TIME = 1700000000
AHEAD_HEIGHT = 113
AHEAD_BY = 5000
CHAIN_LENGTH = 150
MIN_SPAN = 0
SPAN_DEPTH = 23
FIRST_BELOW_FLOOR = AHEAD_HEIGHT + SPAN_DEPTH
# The clock of nodes 0 and 1 at each restart: above the time of every block but block 113 (the last of the chain
# is BASE_TIME + 9150; block 113 is 2,742 seconds later, within the two hours a block may be ahead), and below the
# earliest valid time of the block 136 that node 0 mines again after -reindex, which is the time of block 113.
CLOCK = BASE_TIME + 61 * CHAIN_LENGTH + 1

# Regtest windows are 144 blocks; -vbparams=<name>:0:0 starts the deployment with the second window, and the
# timeout locks it in at the end of it, so the rule applies from block 432.
SIGNALLED_ACTIVATION = 432

ALWAYS = {name: "-vbparams={}:-1:0".format(name) for name in ("p2mr", "coinbasematurity", "timewarp")}
SIGNALLED = ["-vbparams=p2mr:0:0", "-vbparams=coinbasematurity:0:0"]
NO_MWEB = "-vbparams=mweb:-2:0"

V2_PROGRAM = sha256(b"feature_softfork_upgrade.py witness version 2 output")
V2_AMOUNT = COIN
FEE = Decimal("0.001")

# The pruned node: blocks of about 950 kB fill the first block file (128 MiB) after about 140 of them, so that file
# can be pruned; regtest prunes only a chain of at least 1000 blocks (nPruneAfterHeight) and keeps its last 288.
LARGE_BLOCKS = 150
PRUNED_CHAIN_LENGTH = 1050
REINDEX_CHAINSTATE_REFUSED = "Error: Prune mode is incompatible with -reindex-chainstate. Use full -reindex instead."


class SoftForkUpgradeTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 4
        self.setup_clean_chain = True
        # Node 3's chain passes block 432, where MWEB would otherwise activate and need a peg-in in its first block.
        self.extra_args = [[], [], [], [NO_MWEB]]

    def setup_network(self):
        # The nodes are connected only to sync a chain; the test then changes their chains apart.
        self.setup_nodes()

    # Helpers

    def check_warnings(self, node, expected):
        """The warnings field of the three RPCs that have one."""
        assert_equal(node.getnetworkinfo()['warnings'], expected)
        assert_equal(node.getblockchaininfo()['warnings'], expected)
        assert_equal(node.getmininginfo()['warnings'], expected)

    def restart(self, i, args, *, lines, warns, tip, pruned=False):
        """Restart node i with args and wait until it has loaded every block (after -reindex and
        -reindex-chainstate the node connects them after the start). lines: what the check at start must log; with
        none it must log nothing. warns: the deployments the warning names, or "" for no warning; pruned: whether it
        ends with the sentence for a pruned node. tip: the height the node must end at."""
        node = self.nodes[i]
        with node.assert_debug_log(expected_msgs=lines, unexpected_msgs=[] if lines else ANY_FINDING):
            self.restart_node(i, extra_args=args)
            # The import thread ends by loading the mempool.
            self.wait_until(lambda: node.getmempoolinfo()['loaded'])
        assert_equal(node.getblockcount(), tip)
        self.check_warnings(node, warning(warns, pruned) if warns else "")

    def mine(self, node, count, address=None):
        node.generatetoaddress(count, address or node.get_deterministic_priv_key().address)

    def wipe(self, i, args):
        """Start node i again on an empty data directory."""
        self.stop_node(i)
        shutil.rmtree(os.path.join(self.nodes[i].datadir, self.chain))
        self.start_node(i, extra_args=args)

    # The shared chain of nodes 0 and 1

    def spend_coinbase(self, node, height):
        """A transaction that pays the coinbase of this height back to the node's key."""
        key = node.get_deterministic_priv_key()
        coinbase = node.getblock(node.getblockhash(height), 2)['tx'][0]
        raw = node.createrawtransaction([{'txid': coinbase['txid'], 'vout': 0}], {key.address: coinbase['vout'][0]['value'] - FEE})
        signed = node.signrawtransactionwithkey(raw, [key.key])
        assert signed['complete']
        return signed['hex']

    def create_v2_output(self, node, txid):
        """A transaction that pays V2_AMOUNT from output 0 of txid to OP_2 <32 bytes>, the rest back to the key."""
        key = node.get_deterministic_priv_key()
        spent = node.gettxout(txid, 0)
        change = int(spent['value'] * COIN) - V2_AMOUNT - int(FEE * COIN)
        tx = CTransaction()
        tx.vin = [CTxIn(COutPoint(int(txid, 16), 0))]
        tx.vout = [CTxOut(V2_AMOUNT, CScript([OP_2, V2_PROGRAM])),
                   CTxOut(change, bytes.fromhex(spent['scriptPubKey']['hex']))]
        signed = node.signrawtransactionwithkey(tx.serialize().hex(), [key.key])
        assert signed['complete']
        return signed['hex']

    def spend_v2_output(self, node, txid):
        """A spend of that output with a one-element witness, back to the node's key: valid without the P2MR rules,
        which need at least two elements, and refused by the mempool as non-standard (so it goes into a block made
        with generateblock)."""
        key_script = bytes.fromhex(node.validateaddress(node.get_deterministic_priv_key().address)['scriptPubKey'])
        tx = CTransaction()
        tx.vin = [CTxIn(COutPoint(int(txid, 16), 0))]
        tx.vout = [CTxOut(V2_AMOUNT - int(FEE * COIN), key_script)]
        tx.wit.vtxinwit = [CTxInWitness()]
        tx.wit.vtxinwit[0].scriptWitness.stack = [b'\x01']
        return tx.serialize().hex()

    def build_chain(self):
        """Mine the shared chain on node 0 with no rule active; return the time of each block and the txids of
        the blocks that break a rule."""
        node = self.nodes[0]
        address = node.get_deterministic_priv_key().address
        times = [node.getblockheader(node.getblockhash(0))['time']]
        txids = {}
        for height in range(1, CHAIN_LENGTH + 1):
            t = BASE_TIME + 61 * height + (AHEAD_BY if height == AHEAD_HEIGHT else 0)
            node.setmocktime(t)
            if height == 111:
                txs = [self.spend_coinbase(node, 100)]
            elif height == 112:
                txs = [self.create_v2_output(node, txids[111])]
            elif height == 116:
                txs = [self.spend_v2_output(node, txids[112])]
            else:
                txs = []
            if txs:
                block_hash = node.generateblock(address, txs)['hash']
                txids[height] = node.getblock(block_hash)['tx'][1]
            else:
                block_hash = node.generatetoaddress(1, address)[0]
            assert_equal(node.getblockheader(block_hash)['time'], t)
            times.append(t)
        below_floor = [h for h in range(SPAN_DEPTH + 1, CHAIN_LENGTH + 1) if times[h] < times[h - SPAN_DEPTH] + MIN_SPAN]
        assert_equal(below_floor, [FIRST_BELOW_FLOOR])
        assert CLOCK < times[AHEAD_HEIGHT] + MIN_SPAN < CLOCK + 7200
        return times, txids

    def run_test(self):
        self.check_chain_breaking_each_rule()
        self.check_other_cases()
        self.check_pruned_node()

    def check_chain_breaking_each_rule(self):
        node0, node1 = self.nodes[0], self.nodes[1]
        self.log.info("A chain of 150 blocks that breaks each rule once, made with no rule active")
        times, txids = self.build_chain()
        node1.setmocktime(CLOCK)
        node0.setmocktime(CLOCK)
        self.connect_nodes(1, 0)
        self.sync_blocks([node0, node1])
        self.disconnect_nodes(1, 0)
        hash_136 = node0.getblockhash(FIRST_BELOW_FLOOR)
        old_tip = node0.getbestblockhash()
        wallet = self.is_wallet_compiled()
        if wallet:
            listed = [t['txid'] for t in node0.listtransactions('*', 1000)]
            assert txids[111] in listed
            given_out = node0.getnewaddress()

        clock = ["-mocktime={}".format(CLOCK)]
        self.log.info("Restarted without the rules, the nodes do not warn")
        for i in (0, 1):
            self.restart(i, clock, lines=[], warns="", tip=CHAIN_LENGTH)

        self.log.info("With the block time rules, both nodes keep their chain and warn about the header of block 136")
        lines = [headers_line("timewarp", 1, hash_136, FIRST_BELOW_FLOOR),
                 warning("timewarp")]
        for i in (0, 1):
            self.restart(i, clock + [ALWAYS["timewarp"]], lines=lines, warns="timewarp", tip=CHAIN_LENGTH)
        self.log.info("-reindex-chainstate checks no header: the warning stays, in that run and after it")
        self.restart(1, clock + [ALWAYS["timewarp"], "-reindex-chainstate"], lines=lines, warns="timewarp", tip=CHAIN_LENGTH)
        self.restart(1, clock + [ALWAYS["timewarp"]], lines=lines, warns="timewarp", tip=CHAIN_LENGTH)
        self.log.info("-reindex refuses block 136 and every block after it; the next block is mined at the floor")
        self.restart(0, clock + [ALWAYS["timewarp"], "-reindex"], lines=[], warns="", tip=FIRST_BELOW_FLOOR - 1)
        assert_raises_rpc_error(-5, "Block not found", node0.getblockheader, hash_136)
        self.mine(node0, 1)
        assert_equal(node0.getblockheader(node0.getbestblockhash())['time'], times[FIRST_BELOW_FLOOR - SPAN_DEPTH] + MIN_SPAN)
        self.restart(0, clock + [ALWAYS["timewarp"]], lines=[], warns="", tip=FIRST_BELOW_FLOOR)

        self.log.info("With the P2MR rules both nodes keep block 116 and warn about every block from height 1")
        p2mr = clock + [ALWAYS["p2mr"]]
        self.restart(1, p2mr, lines=[blocks_line("p2mr", 150, 1, 150), warning("p2mr")], warns="p2mr", tip=CHAIN_LENGTH)
        self.restart(0, p2mr, lines=[blocks_line("p2mr", 136, 1, 136), warning("p2mr")], warns="p2mr", tip=FIRST_BELOW_FLOOR)
        self.log.info("Blocks mined since with the rules are marked, and do not hide the unmarked ones below them")
        self.mine(node0, 2)
        self.restart(0, p2mr, lines=[blocks_line("p2mr", 136, 1, 136)], warns="p2mr", tip=FIRST_BELOW_FLOOR + 2)
        self.log.info("-reindex-chainstate refuses block 116; no warning then, nor at the next start")
        self.restart(1, p2mr + ["-reindex-chainstate"], lines=[], warns="", tip=115)
        assert_equal([t['status'] for t in node1.getchaintips() if t['hash'] == old_tip], ['invalid'])
        self.restart(1, p2mr, lines=[], warns="", tip=115)
        self.log.info("So does -reindex")
        self.restart(0, p2mr + ["-reindex"], lines=[], warns="", tip=115)
        self.restart(0, p2mr, lines=[], warns="", tip=115)

        self.log.info("With coinbase maturity 100 both nodes keep block 111; the marks of p2mr do not count")
        maturity = clock + [ALWAYS["coinbasematurity"]]
        lines = [blocks_line("coinbasematurity", 115, 1, 115), warning("coinbasematurity")]
        for i in (0, 1):
            self.restart(i, maturity, lines=lines, warns="coinbasematurity", tip=115)
        self.log.info("-reindex-chainstate and -reindex refuse block 111; no warning then, nor at the next start")
        self.restart(1, maturity + ["-reindex-chainstate"], lines=[], warns="", tip=110)
        self.restart(1, maturity, lines=[], warns="", tip=110)
        self.restart(0, maturity + ["-reindex"], lines=[], warns="", tip=110)
        self.restart(0, maturity, lines=[], warns="", tip=110)

        self.log.info("The marks of both rules are kept side by side")
        self.restart(1, clock + [ALWAYS["p2mr"], ALWAYS["coinbasematurity"]], lines=[], warns="", tip=110)

        if wallet:
            self.log.info("-reindex kept the wallet; the refused spend of block 111 is unconfirmed and not in the mempool")
            assert_equal(node0.gettransaction(txids[111])['confirmations'], 0)
            assert txids[111] not in node0.getrawmempool()
            for txid in listed:
                node0.gettransaction(txid)
            assert node0.getaddressinfo(given_out)['ismine']

    def check_other_cases(self):
        node2, node3 = self.nodes[2], self.nodes[3]
        all_rules = [ALWAYS["p2mr"], ALWAYS["coinbasematurity"], ALWAYS["timewarp"]]
        self.log.info("A chain made with every rule active, and the same chain synced, never warn")
        self.restart(2, all_rules, lines=[], warns="", tip=0)
        for height in range(1, 31):
            node2.setmocktime(BASE_TIME + 61 * height)
            self.mine(node2, 1)
        clock = "-mocktime={}".format(BASE_TIME + 61 * 31)
        self.restart(2, all_rules + [clock], lines=[], warns="", tip=30)
        self.restart(3, all_rules + [clock, NO_MWEB], lines=[], warns="", tip=0)
        self.connect_nodes(3, 2)
        self.sync_blocks([node2, node3])
        self.disconnect_nodes(3, 2)
        self.restart(3, all_rules + [clock, NO_MWEB], lines=[], warns="", tip=30)

        self.log.info("A node upgraded at height 431, before the rules apply from 432, does not warn")
        self.wipe(3, [NO_MWEB])
        self.mine(node3, SIGNALLED_ACTIVATION - 1)
        rules = SIGNALLED + [NO_MWEB]
        self.restart(3, rules, lines=[], warns="", tip=SIGNALLED_ACTIVATION - 1)
        for name in ("p2mr", "coinbasematurity"):
            assert node3.getblockchaininfo()['softforks'][name]['active']
        self.mine(node3, 9)
        self.restart(3, rules, lines=[], warns="", tip=440)

        self.log.info("After a later run without the rules, only the blocks of that run count")
        self.restart(3, [NO_MWEB], lines=[], warns="", tip=440)
        self.mine(node3, 3)
        lines = [blocks_line("p2mr", 3, 441, 443), blocks_line("coinbasematurity", 3, 441, 443),
                 warning("p2mr, coinbasematurity")]
        self.restart(3, rules, lines=lines, warns="p2mr, coinbasematurity", tip=443)

        self.log.info("Blocks that left the active chain no longer count")
        node3.invalidateblock(node3.getblockhash(441))
        self.mine(node3, 3, self.nodes[2].get_deterministic_priv_key().address)
        self.restart(3, rules, lines=[], warns="", tip=443)

        self.log.info("-checklevel=4 connects the blocks again, checks them under the rules and marks them")
        self.restart(3, [NO_MWEB], lines=[], warns="", tip=443)
        self.mine(node3, 2)
        with node3.assert_debug_log(["Verifying last 445 blocks at level 4", "No coin database inconsistencies in last 445 blocks"]):
            self.restart(3, rules + ["-checklevel=4", "-checkblocks=0"], lines=[], warns="", tip=445)
        self.restart(3, rules, lines=[], warns="", tip=445)

        self.log.info("The lowest height counted is 1")
        self.wipe(2, [])
        self.mine(node2, 5)
        self.restart(2, [ALWAYS["p2mr"]], lines=[blocks_line("p2mr", 5, 1, 5), warning("p2mr")], warns="p2mr", tip=5)

    def mine_large_blocks(self, node, count):
        """Mine blocks of about 950 kB on the tip: a coinbase output of OP_RETURN and 950,000 OP_NOP, valid in a
        block though not standard."""
        big_script = CScript([OP_RETURN] + [OP_NOP] * 950000)
        best = node.getblock(node.getbestblockhash())
        height, prev, t = best['height'] + 1, int(best['hash'], 16), best['time']
        for _ in range(count):
            coinbase = create_coinbase(height)
            coinbase.vout[0].scriptPubKey = big_script
            coinbase.rehash()
            t += 1
            # Where segwit is active, as always on regtest, a block needs the version bits form (BIP 9).
            block = create_block(prev, coinbase, t, version=0x20000000)
            block.solve()
            assert_equal(node.submitblock(block.serialize().hex()), None)
            prev, height = block.sha256, height + 1

    def check_pruned_node(self):
        node2 = self.nodes[2]
        args = ["-prune=1", NO_MWEB, ALWAYS["p2mr"]]
        lines = [blocks_line("p2mr", PRUNED_CHAIN_LENGTH, 1, PRUNED_CHAIN_LENGTH)]
        self.log.info("A node in prune mode that has pruned nothing: no sentence for a pruned node")
        self.wipe(2, ["-prune=1", NO_MWEB])
        self.mine_large_blocks(node2, LARGE_BLOCKS)
        self.mine(node2, PRUNED_CHAIN_LENGTH - LARGE_BLOCKS)
        self.restart(2, args, lines=lines + [warning("p2mr")], warns="p2mr", tip=PRUNED_CHAIN_LENGTH)

        self.log.info("Once it has pruned block files, the warning ends with the sentence for a pruned node")
        node2.pruneblockchain(PRUNED_CHAIN_LENGTH)
        assert node2.getblockchaininfo()['pruneheight'] > 0
        self.restart(2, args, lines=lines + [warning("p2mr", pruned=True)], warns="p2mr", pruned=True,
                     tip=PRUNED_CHAIN_LENGTH)

        self.log.info("-reindex-chainstate, which the log line says a pruned node cannot use, is refused in prune mode")
        self.stop_node(2)
        node2.assert_start_raises_init_error(extra_args=args + ["-reindex-chainstate"],
                                             expected_msg=REINDEX_CHAINSTATE_REFUSED)


if __name__ == '__main__':
    SoftForkUpgradeTest().main()
