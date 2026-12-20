#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test how the OP_RETURN index reads the blocks connected before it ran.

A chain with OP_RETURN outputs is made while the index is off. The test then
checks, through the lines the index writes to the debug log (one for each
older block it writes, with the block's height and its number of OP_RETURN
outputs, under -debug=bench, and one when it has read every height):

- switched on, it reads every older block once, newest first, with the right
  number of outputs, and then runs;
- killed in the middle of that, it reads on at the next start from where it was,
  and does not read again the blocks it had written;
- with -reindex the node connects every block again and the index covers each
  again as it connects; a height that already holds the block is not written
  again;
- with -opreturnreindex it deletes what it holds and reads every block again;
- with too little free disk space it writes nothing and waits; the blocks the
  node connected meanwhile are read at the next start;
- blocks with an MWEB part (MWEB is active from height 432 on regtest) are read
  like any other.

The free disk space and the height the index reads down to are set with two
options for regtest only, which no other test uses: -opreturntestfreespace and
-opreturntestbackfilllow.
"""

import os
import re
import time

from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal

OLDER_LINE = re.compile(r'OP_RETURN index: older block (\d+), (\d+) rows, \d+ us')
BLOCK_LINE = re.compile(r'OP_RETURN index: block (\d+), (\d+) rows, \d+ us')
DONE_LINE = re.compile(r'OP_RETURN index: older blocks read: (\d+) heights pruned, (\d+) unreadable, (\d+) left unread')
STATE_LINE = re.compile(r'OP_RETURN index: state (\w+)$', re.MULTILINE)
DISK_LINE = re.compile(r'OP_RETURN index: the disk has (\d+) MiB free and the index needs (\d+) MiB free to write')
INDEX_ON = '-opreturnindex=1'


class OpReturnBackfillTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        # A chain of its own: a cached chain may have been made by a node whose index was on.
        self.setup_clean_chain = True
        self.extra_args = [['-opreturnindex=0']]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def debug_log(self):
        with open(os.path.join(self.nodes[0].datadir, self.chain, 'debug.log'), encoding='utf-8') as f:
            return f.read()

    def log_since(self, position):
        return self.debug_log()[position:]

    def older_blocks(self, position):
        """The older blocks the index wrote since a place in the log, as (height, rows) in the order written."""
        return [(int(h), int(n)) for h, n in OLDER_LINE.findall(self.log_since(position))]

    def blocks_written(self, position):
        """The blocks of the node the index wrote since a place in the log, as (height, rows)."""
        return [(int(h), int(n)) for h, n in BLOCK_LINE.findall(self.log_since(position))]

    def done(self, position):
        """The counts of the line that says every height was read, since a place in the log, or None."""
        found = DONE_LINE.findall(self.log_since(position))
        return tuple(int(v) for v in found[-1]) if found else None

    def restart(self, extra_args):
        self.stop_node(0)
        position = len(self.debug_log())
        self.start_node(0, extra_args=extra_args)
        return position

    def kill(self):
        node = self.nodes[0]
        node.process.kill()
        node.process.wait(timeout=60)
        node.running = False
        node.process = None
        node.rpc_connected = False
        node.rpc = None

    def mine_messages(self, blocks):
        """Mines blocks with 0 to 3 OP_RETURN outputs each; their numbers of outputs by height."""
        node = self.nodes[0]
        rows = {}
        for i in range(blocks):
            count = i % 4
            for j in range(count):
                raw = node.createrawtransaction([], [{'data': 'message {} {}'.format(i, j).encode().hex()}])
                funded = node.fundrawtransaction(raw)
                signed = node.signrawtransactionwithwallet(funded['hex'])
                node.sendrawtransaction(signed['hex'])
            node.generate(1)
            rows[node.getblockcount()] = count
        return rows

    def check_read(self, written, heights, rows):
        """The older blocks written are exactly `heights`, newest first, each with its number of outputs."""
        assert_equal([h for h, _ in written], heights)
        for height, count in written:
            assert_equal(count, rows.get(height, 0))

    def run_test(self):
        node = self.nodes[0]
        self.log.info("A chain with OP_RETURN outputs, made while the index is off")
        node.generate(101)
        rows = self.mine_messages(12)
        tip = node.getblockcount()
        assert not OLDER_LINE.search(self.debug_log())

        self.log.info("Switched on, the index reads every older block once, newest first, then runs")
        position = self.restart([INDEX_ON])
        self.wait_until(lambda: self.done(position) is not None)
        self.check_read(self.older_blocks(position), list(range(tip, -1, -1)), rows)
        assert_equal(self.done(position), (0, 0, 0))
        assert_equal(STATE_LINE.findall(self.log_since(position))[-1], 'RUNNING')

        self.log.info("Killed in the middle of the reading, it reads on from where it was at the next start")
        middle = tip // 2
        position = self.restart([INDEX_ON, '-opreturnreindex', '-opreturntestbackfilllow={}'.format(middle)])
        self.wait_until(lambda: (middle, rows.get(middle, 0)) in self.older_blocks(position))
        # It waits there: nothing below the height it may read down to, and not done.
        time.sleep(1)
        self.check_read(self.older_blocks(position), list(range(tip, middle - 1, -1)), rows)
        assert self.done(position) is None
        assert_equal(STATE_LINE.findall(self.log_since(position))[-1], 'BACKFILLING')
        self.kill()
        position = len(self.debug_log())
        self.start_node(0, extra_args=[INDEX_ON])
        self.wait_until(lambda: self.done(position) is not None)
        self.check_read(self.older_blocks(position), list(range(middle - 1, -1, -1)), rows)

        self.log.info("With -reindex the node connects every block again, and the index covers each again")
        position = self.restart([INDEX_ON, '-reindex'])
        self.wait_until(lambda: node.getblockcount() == tip)
        self.wait_until(lambda: any(h == tip for h, _ in self.blocks_written(position)))
        written = dict(self.blocks_written(position))
        for height in range(1, tip + 1):
            assert_equal(written.get(height), rows.get(height, 0))
        assert_equal(self.older_blocks(position), [])

        self.log.info("-opreturnreindex deletes the index at start, and it reads every block again")
        position = self.restart([INDEX_ON, '-opreturnreindex'])
        self.wait_until(lambda: self.done(position) is not None)
        self.check_read(self.older_blocks(position), list(range(tip, -1, -1)), rows)

        self.log.info("With too little free disk space the index writes nothing, and reads what it missed at the next start")
        position = self.restart([INDEX_ON, '-opreturntestfreespace=1'])
        self.wait_until(lambda: 'PAUSED_LOW_DISK' in STATE_LINE.findall(self.log_since(position)))
        free, needed = (int(v) for v in DISK_LINE.findall(self.log_since(position))[0])
        assert_equal(free, 1)
        # The node's own minimum of 50 MiB, the index's margin of 1 GiB and the node's next flush.
        assert needed >= 50 + 1024, needed
        missed = self.mine_messages(3)
        time.sleep(1.5)
        assert_equal(self.blocks_written(position), [])
        assert_equal(self.older_blocks(position), [])
        position = self.restart([INDEX_ON])
        self.wait_until(lambda: self.done(position) is not None)
        self.check_read(self.older_blocks(position), sorted(missed, reverse=True), missed)
        assert_equal(STATE_LINE.findall(self.log_since(position))[-1], 'RUNNING')

        self.log.info("Blocks with an MWEB part, made with the index off, are read like any other")
        self.restart(['-opreturnindex=0'])
        before = node.getblockcount()
        # MWEB activates at height 432 (FIRST_MWEB_HEIGHT) and needs a peg-in in the block before.
        node.generate(431 - before)
        node.sendtoaddress(node.getnewaddress(address_type='mweb'), 10)
        node.generate(10)
        mweb_rows = self.mine_messages(8)
        node.sendtoaddress(node.getnewaddress(address_type='mweb'), 3)
        node.sendtoaddress(node.getnewaddress(), 2)
        node.generate(2)
        new_tip = node.getblockcount()
        with_mweb = [h for h in range(before + 1, new_tip + 1) if 'mweb' in node.getblock(node.getblockhash(h), 2)]
        assert len(with_mweb) > 10, with_mweb
        position = self.restart([INDEX_ON])
        self.wait_until(lambda: self.done(position) is not None)
        assert_equal(self.done(position), (0, 0, 0))
        self.check_read(self.older_blocks(position), list(range(new_tip, before, -1)), mweb_rows)

        self.log.info("The index never failed")
        assert 'OP_RETURN index: state FAILED' not in self.debug_log()


if __name__ == '__main__':
    OpReturnBackfillTest().main()
