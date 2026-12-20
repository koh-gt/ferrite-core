#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test the warning at start on data directories that the released 3.3.0 used, which knows neither the p2mr nor
the coinbasematurity soft fork.

The test needs the 3.3.0 program in the layout of the previous releases (<dir>/v3.3.0/bin/ferrited and
ferrite-cli, where <dir> is the environment variable PREVIOUS_RELEASES_DIR or ./releases); without it the test is
reported as skipped, and so it is in a build without the wallet (3.3.0 pays with its wallet in one step). The
older program is only run.

Node 0 runs this program and mines, with both rules active from block 432; node 1 runs 3.3.0 and follows it. The
other nodes are started later on copies of data directories: nodes 2, 3 and 4 (this program) on node 1's, as an
operator who upgrades, node 5 (3.3.0) on node 0's, as one who goes back to the older version, and node 6 (this
program) on node 5's afterwards. The test checks
- upgraded before the activation height: no warning, then or later;
- upgraded after it: the warning, with the heights of the blocks the older version connected; -reindex-chainstate
  clears it, also for the next start;
- the real affected state: 3.3.0 mines a block that spends a coinbase at depth 11, which this program refuses; the
  upgraded node keeps that block until -reindex-chainstate;
- going back: 3.3.0 starts, mines, disconnects and connects blocks again and restarts on a data directory that
  carries the marks, keeps the marks of the blocks it did not connect, also on the entries it wrote again, and sets
  none; this program then warns about exactly the blocks 3.3.0 connected.
"""

import os
import shutil
from decimal import Decimal

# The texts are shared with feature_softfork_upgrade.py.
from test_framework.softfork_upgrade import ANY_FINDING, blocks_line, warning
from test_framework.test_framework import BitcoinTestFramework, SkipTest
from test_framework.util import assert_equal

OLD_VERSION = 3030000   # 3.3.0, as the previous releases are named
OLD_RELEASE = "v3.3.0"  # its directory among the previous releases
ACTIVATION = 432        # with -vbparams=<name>:0:0, see feature_softfork_upgrade.py
NO_MWEB = "-vbparams=mweb:-2:0"
# The older program does not know these names, and must not be given them.
RULES = ["-vbparams=p2mr:0:0", "-vbparams=coinbasematurity:0:0"]
BOTH = "p2mr, coinbasematurity"


class SoftForkUpgradeCompatTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 7
        self.setup_clean_chain = True
        new = [NO_MWEB] + RULES
        old = [NO_MWEB]
        self.extra_args = [new, old, new, new, new, old + ["-checkblockindex=1"], new]

    def skip_test_if_missing_module(self):
        self.skip_if_no_previous_releases()
        self.skip_if_no_wallet()
        # A directory of previous releases without this one: skipped too, rather than failing to start the node.
        if not os.path.isfile(os.path.join(self.options.previous_releases_path, OLD_RELEASE, "bin", "ferrited")):
            raise SkipTest("{} not found among the previous releases".format(OLD_RELEASE))

    def setup_nodes(self):
        self.add_nodes(self.num_nodes, self.extra_args,
                       versions=[None, OLD_VERSION, None, None, None, OLD_VERSION, None])
        self.start_node(0)
        self.start_node(1)
        # The older node mines and pays with its own wallet in the third step.
        self.nodes[1].createwallet(wallet_name=self.default_wallet_name, descriptors=False, load_on_startup=True)

    def setup_network(self):
        self.setup_nodes()
        self.connect_nodes(1, 0)

    def copy_datadir(self, source, target):
        """Copy the data directory of node source, which is stopped, to node target, which is not running; without
        the lock and the peer files, and with an empty log, which the checks of the first start read."""
        dst = os.path.join(self.nodes[target].datadir, self.chain)
        shutil.rmtree(dst, ignore_errors=True)
        shutil.copytree(os.path.join(self.nodes[source].datadir, self.chain), dst,
                        ignore=shutil.ignore_patterns('debug.log', '.lock', '.cookie', 'ferrited.pid', 'peers.dat',
                                                      'banlist.dat', 'anchors.dat'))
        open(os.path.join(dst, 'debug.log'), 'w', encoding='utf8').close()

    def copy_from_old(self, target):
        """Copy node 1's data directory, as 3.3.0 left it, to node target; node 1 is reconnected afterwards."""
        self.stop_node(1)
        self.copy_datadir(1, target)
        self.start_node(1)
        self.connect_nodes(1, 0)

    def start_checked(self, i, *, lines, warns, args=None):
        """Start node i (args: instead of its own arguments) and check what the check at start logs and the warning
        the RPCs show; lines and warns as in feature_softfork_upgrade.py."""
        node = self.nodes[i]
        with node.assert_debug_log(expected_msgs=lines, unexpected_msgs=[] if lines else ANY_FINDING):
            self.start_node(i, extra_args=args)
            self.wait_until(lambda: node.getmempoolinfo()['loaded'])
        expected = warning(warns) if warns else ""
        assert_equal(node.getnetworkinfo()['warnings'], expected)
        assert_equal(node.getblockchaininfo()['warnings'], expected)
        assert_equal(node.getmininginfo()['warnings'], expected)

    def restart_checked(self, i, *, lines, warns, args=None):
        self.stop_node(i)
        self.start_checked(i, lines=lines, warns=warns, args=args)

    def run_test(self):
        new_miner, old = self.nodes[0], self.nodes[1]
        self.log.info("Versions: %s and %s", new_miner.getnetworkinfo()['subversion'], old.getnetworkinfo()['subversion'])
        address = new_miner.get_deterministic_priv_key().address

        self.log.info("Upgraded at height 431, before the rules apply: no warning, then or later")
        new_miner.generatetoaddress(ACTIVATION - 1, address)
        self.sync_blocks([new_miner, old])
        self.copy_from_old(2)
        self.start_checked(2, lines=[], warns="")
        self.connect_nodes(2, 0)
        new_miner.generatetoaddress(9, address)
        self.sync_blocks([new_miner, old, self.nodes[2]])
        assert_equal(self.nodes[2].getblockcount(), 440)
        self.restart_checked(2, lines=[], warns="")

        self.log.info("Upgraded at height 440: blocks 432 to 440 were connected by 3.3.0")
        self.copy_from_old(3)
        lines = [blocks_line(name, 9, 432, 440) for name in ("p2mr", "coinbasematurity")] + [warning(BOTH)]
        self.start_checked(3, lines=lines, warns=BOTH)
        assert_equal(self.nodes[3].getblockcount(), 440)
        self.restart_checked(3, lines=[], warns="", args=self.extra_args[3] + ["-reindex-chainstate"])
        assert_equal(self.nodes[3].getblockcount(), 440)
        self.restart_checked(3, lines=[], warns="")

        self.log.info("3.3.0 mines a block that spends the coinbase of block 441 at depth 11")
        old_address = old.getnewaddress()
        old.generatetoaddress(11, old_address)
        self.sync_blocks([new_miner, old])
        coinbase = old.getblock(old.getblockhash(441), 2)['tx'][0]
        raw = old.createrawtransaction([{'txid': coinbase['txid'], 'vout': 0}], {old_address: coinbase['vout'][0]['value'] - Decimal("0.001")})
        signed = old.signrawtransactionwithwallet(raw)
        assert signed['complete']
        spend = old.sendrawtransaction(signed['hex'])
        refused = old.generatetoaddress(1, old_address)[0]
        assert spend in old.getblock(refused)['tx']
        # This program refuses the block (the coinbase needs 100 confirmations from block 432 on).
        self.wait_until(lambda: [t['status'] for t in new_miner.getchaintips() if t['hash'] == refused] == ['invalid'])
        assert_equal(new_miner.getblockcount(), 451)
        self.copy_from_old(4)
        lines = [blocks_line(name, 21, 432, 452) for name in ("p2mr", "coinbasematurity")] + [warning(BOTH)]
        self.start_checked(4, lines=lines, warns=BOTH)
        upgraded = self.nodes[4]
        assert_equal(upgraded.getbestblockhash(), refused)
        assert upgraded.getblockchaininfo()['softforks']['coinbasematurity']['active']
        self.restart_checked(4, lines=[], warns="", args=self.extra_args[4] + ["-reindex-chainstate"])
        assert_equal(upgraded.getblockcount(), 451)
        assert_equal([t['status'] for t in upgraded.getchaintips() if t['hash'] == refused], ['invalid'])

        self.log.info("3.3.0 on a data directory with the marks: it keeps them and sets none")
        assert_equal(new_miner.getblockcount(), 451)
        self.stop_node(0)
        self.copy_datadir(0, 5)
        self.start_node(5)
        going_back = self.nodes[5]
        assert_equal(going_back.getblockcount(), 451)
        going_back.generatetoaddress(3, address)
        # Blocks 449 to 454 are disconnected and connected again: 3.3.0 writes their entries again.
        hash_449 = going_back.getblockhash(449)
        going_back.invalidateblock(hash_449)
        assert_equal(going_back.getblockcount(), 448)
        going_back.reconsiderblock(hash_449)
        assert_equal(going_back.getblockcount(), 454)
        self.restart_node(5)
        assert_equal(going_back.getblockcount(), 454)
        self.stop_node(5)
        self.copy_datadir(5, 6)
        lines = [blocks_line(name, 3, 452, 454) for name in ("p2mr", "coinbasematurity")] + [warning(BOTH)]
        self.start_checked(6, lines=lines, warns=BOTH)
        assert_equal(self.nodes[6].getblockcount(), 454)


if __name__ == '__main__':
    SoftForkUpgradeCompatTest().main()
