#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test the OP_RETURN index's list of unconfirmed outputs in a running node.

The list keeps the OP_RETURN outputs of the transactions in the node's mempool,
in memory only. The test reads it through the lines the index writes to the
debug log: one when the list is switched on (how many transactions it took from
the mempool), and, under -debug=bench, one with its counts each time it
publishes a new state. It checks:

- with the index on, the list is on by default and has its thread;
- a message sent joins it, also one with several OP_RETURN outputs, and leaves
  it once a block holds it and the index has written that block;
- -opreturnmempool=0, or its second name -fextmempool=0, keeps it off: no line
  and no thread;
- a mempool loaded from disk at start (-persistmempool) is in the list;
- with -blocksonly the node's own messages still join it;
- with -disablewallet it follows the index, which is on.

Every node runs with the index on (-opreturnindex=1), so the test runs the same
with ferrited, ferrite-qt and ferrite-qt-fext as the node.
"""

import os
import re

from test_framework.messages import CTransaction, CTxOut, FromHex, ToHex
from test_framework.script import CScript, OP_RETURN
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal

INDEX_ON = '-opreturnindex=1'
MEMPOOL_OFF = ['-opreturnmempool=0', '-fextmempool=0']
ON_LINE = re.compile(r'OP_RETURN index: the list of unconfirmed outputs is on: it took (\d+) transactions of the mempool, '
                     r'(\d+) more wait for room, and (\d+) did not fit')
LIST_LINE = re.compile(r'OP_RETURN index: unconfirmed outputs: (\d+) transactions, (\d+) outputs, (\d+) transactions not kept')
BLOCK_LINE = re.compile(r'OP_RETURN index: block (\d+), (\d+) rows, \d+ us')
# The name of the list's thread on Linux: the tree's "b-" and the name, cut at 15 characters.
MEMPOOL_THREAD = 'b-opret-mempool'


class OpReturnMempoolTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.setup_clean_chain = True
        # Several OP_RETURN outputs in one transaction are not standard; regtest may take them.
        self.extra_args = [[INDEX_ON, '-debug=bench', '-acceptnonstdtxn=1']]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def debug_log(self):
        with open(os.path.join(self.nodes[0].datadir, self.chain, 'debug.log'), encoding='utf-8') as f:
            return f.read()

    def restart(self, extra_args):
        self.stop_node(0)
        position = len(self.debug_log())
        self.start_node(0, extra_args=self.extra_args[0] + extra_args)
        return position

    def last_list(self, position):
        """The counts of the list's last line since a place in the log: (transactions, outputs, not kept), or None."""
        found = LIST_LINE.findall(self.debug_log()[position:])
        return tuple(int(v) for v in found[-1]) if found else None

    def wait_for_list(self, position, transactions, outputs):
        self.wait_until(lambda: (self.last_list(position) or (None, None))[:2] == (transactions, outputs))

    def threads(self):
        """The names of the node's threads, or None where the system does not tell them."""
        task_dir = '/proc/{}/task'.format(self.nodes[0].process.pid)
        if not os.path.isdir(task_dir):
            return None
        names = set()
        for task in os.listdir(task_dir):
            try:
                with open(os.path.join(task_dir, task, 'comm'), encoding='utf-8') as f:
                    names.add(f.read().strip())
            except OSError:
                pass  # a thread that ended meanwhile
        return names

    def send_message(self, texts):
        """A transaction with one OP_RETURN output for each text, sent to the mempool; its txid."""
        node = self.nodes[0]
        raw = node.createrawtransaction([], [{'data': texts[0].encode().hex()}])
        # The other outputs are added after funding: a transaction without inputs cannot be read back here. The fee
        # paid for the first output covers their few bytes.
        tx = FromHex(CTransaction(), node.fundrawtransaction(raw)['hex'])
        for text in texts[1:]:
            tx.vout.append(CTxOut(0, CScript([OP_RETURN, text.encode()])))
        signed = node.signrawtransactionwithwallet(ToHex(tx))
        return node.sendrawtransaction(signed['hex'])

    def run_test(self):
        node = self.nodes[0]
        node.generate(101)

        self.log.info("With the index on, the list is on by default and has its thread")
        assert ON_LINE.search(self.debug_log())
        threads = self.threads()
        if threads is not None:
            assert MEMPOOL_THREAD in threads, threads

        self.log.info("A message joins the list, also one with several outputs, and leaves it once the index wrote its block")
        position = len(self.debug_log())
        self.send_message(['first'])
        self.wait_for_list(position, 1, 1)
        self.send_message(['second', 'third', 'fourth'])
        self.wait_for_list(position, 2, 4)
        node.generate(1)
        height = node.getblockcount()
        self.wait_until(lambda: (height, 4) in [(int(h), int(n)) for h, n in BLOCK_LINE.findall(self.debug_log()[position:])])
        self.wait_for_list(position, 0, 0)
        assert_equal(self.last_list(position)[2], 0)

        self.log.info("-opreturnmempool=0, or -fextmempool=0, keeps the list off")
        for off in MEMPOOL_OFF:
            position = self.restart([off])
            self.send_message(['while off'])
            node.generate(1)
            self.wait_until(lambda: BLOCK_LINE.search(self.debug_log()[position:]))
            log = self.debug_log()[position:]
            assert not ON_LINE.search(log)
            assert not LIST_LINE.search(log)
            threads = self.threads()
            if threads is not None:
                assert MEMPOOL_THREAD not in threads, threads

        self.log.info("A mempool loaded from disk at start is in the list")
        self.restart([])
        self.send_message(['saved one'])
        self.send_message(['saved two'])
        # With -walletbroadcast=0 the wallet does not give its two transactions to the mempool again at start: they
        # would be there, and in the list, also if the node did not read the saved mempool.
        position = self.restart(['-persistmempool=1', '-walletbroadcast=0'])
        assert_equal(len(node.getrawmempool()), 2)
        self.wait_for_list(position, 2, 2)

        self.log.info("With -blocksonly the node's own messages join the list")
        node.generate(1)
        position = self.restart(['-blocksonly=1'])
        self.send_message(['own'])
        self.wait_for_list(position, 1, 1)

        self.log.info("With -disablewallet the list follows the index, which is on")
        node.generate(1)
        position = self.restart(['-disablewallet'])
        self.wait_until(lambda: ON_LINE.search(self.debug_log()[position:]))


if __name__ == '__main__':
    OpReturnMempoolTest().main()
