#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test the OP_RETURN index's size limit, and the index on a node that prunes.

Node 0 keeps the index with -opreturnmaxsize=100 (MiB) and mines 160 blocks of
about 900 kB of OP_RETURN outputs each, more than the limit: the index removes
its oldest heights (a line in the debug log with the new floor, the size of
its files and the limit), and after a restart, without a limit, it does not
read them again. Node 1 prunes by hand (-prune=1) and keeps the index off
while it syncs; once the node has deleted its oldest block file, the index is
switched on: it reads the blocks the node still has, and every height whose
block is gone is a gap with the reason "pruned" (a line in the log counts
them). Restarted with -reindex and a limit that leaves room, node 0 writes
nothing below its floor and does not write the blocks above it again: it adds
hardly any files, and it does not trim. Node 2 prunes by hand with the index on
from the start, so that the index records the blocks before the node deletes
them: for a deleted block, getblockopreturns still gives its outputs and the
proof that gettxoutproof makes on node 0, which verifytxoutproof accepts, and
gettxopreturns its transaction.

The outputs are random bytes, so that the index's files do not compress. A
node prunes only a chain of at least 1,000 blocks on regtest, and keeps the
last 288; MWEB stays inactive (-vbparams=mweb:-2:0), so that the chain needs
no peg-in.
"""

import os
import re

from test_framework.messages import COIN, COutPoint, CTransaction, CTxIn, CTxOut
from test_framework.script import CScript, OP_RETURN
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, hex_str_to_bytes

TRIM_LINE = re.compile(r'OP_RETURN index: removed the heights below (\d+): its files held (\d+) bytes, over the size limit of (\d+) bytes')
OLDER_LINE = re.compile(r'OP_RETURN index: older block (\d+), (\d+) rows, \d+ us')
BLOCK_LINE = re.compile(r'OP_RETURN index: block (\d+), (\d+) rows, \d+ us')
DONE_LINE = re.compile(r'OP_RETURN index: older blocks read: (\d+) heights pruned, (\d+) unreadable, (\d+) left unread')
STATE_LINE = re.compile(r'OP_RETURN index: state (\w+)$', re.MULTILINE)
LIMIT_MIB = 100
LARGE_BLOCKS = 160
OUTPUTS_PER_BLOCK = 9
OUTPUT_BYTES = 100000


class OpReturnPrunedTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 3
        self.setup_clean_chain = True
        self.extra_args = [
            ['-opreturnindex=1', '-opreturnmaxsize={}'.format(LIMIT_MIB), '-vbparams=mweb:-2:0'],
            ['-opreturnindex=0', '-prune=1', '-vbparams=mweb:-2:0'],
            ['-opreturnindex=1', '-prune=1', '-vbparams=mweb:-2:0'],
        ]

    def setup_network(self):
        # A node that prunes serves only its newest blocks, so both take the chain from node 0, not from each other.
        self.setup_nodes()
        self.connect_nodes(1, 0)
        self.connect_nodes(2, 0)
        self.sync_all()

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def debug_log(self, i):
        with open(os.path.join(self.nodes[i].datadir, self.chain, 'debug.log'), encoding='utf-8') as f:
            return f.read()

    def index_files(self, i):
        """The files of the node's OP_RETURN index: their sizes by name. A file the database deletes while they are
        listed is left out."""
        path = os.path.join(self.nodes[i].datadir, self.chain, 'indexes', 'opreturn')
        files = {}
        for entry in os.scandir(path):
            try:
                if entry.is_file():
                    files[entry.name] = entry.stat().st_size
            except FileNotFoundError:
                pass
        return files

    def index_size(self, i):
        return sum(self.index_files(i).values())

    def mine_large_blocks(self, blocks):
        """Blocks of one transaction each with OUTPUTS_PER_BLOCK OP_RETURN outputs of random bytes, mined with
        generateblock, which takes a transaction larger than the mempool's policy allows."""
        node = self.nodes[0]
        address = node.getnewaddress()
        change_script = hex_str_to_bytes(node.getaddressinfo(address)['scriptPubKey'])
        # A coin for each block.
        node.sendmany('', {node.getnewaddress(): 2 for _ in range(blocks)})
        node.generate(1)
        utxos = [u for u in node.listunspent() if u['amount'] == 2]
        assert len(utxos) >= blocks
        for i in range(blocks):
            utxo = utxos[i]
            tx = CTransaction()
            tx.vin = [CTxIn(COutPoint(int(utxo['txid'], 16), utxo['vout']))]
            for _ in range(OUTPUTS_PER_BLOCK):
                tx.vout.append(CTxOut(0, CScript([OP_RETURN, os.urandom(OUTPUT_BYTES)])))
            fee = 2 * OUTPUTS_PER_BLOCK * OUTPUT_BYTES
            tx.vout.append(CTxOut(int(utxo['amount'] * COIN) - fee, change_script))
            signed = node.signrawtransactionwithwallet(tx.serialize().hex())['hex']
            node.generateblock(output=address, transactions=[signed])

    def run_test(self):
        node, pruned, recorder = self.nodes
        node.generate(110)
        self.log.info("Node 0 mines more OP_RETURN outputs than its index's size limit")
        self.mine_large_blocks(LARGE_BLOCKS)
        start = node.getblockcount() - LARGE_BLOCKS
        # The large blocks fill the first block file (128 MiB). The chain grows to the height where a node may
        # prune, and past the blocks it always keeps above that file, so that node 1 can delete the file.
        while node.getblockcount() < 1001:
            node.generate(min(100, 1001 - node.getblockcount()))
        tip = node.getblockcount()

        self.log.info("Its index removed its oldest heights, down to below the limit")
        limit = LIMIT_MIB << 20
        self.wait_until(lambda: TRIM_LINE.search(self.debug_log(0)) is not None, timeout=300)
        floor, files, cap = (int(v) for v in TRIM_LINE.findall(self.debug_log(0))[0])
        assert_equal(cap, limit)
        assert files > limit, files
        assert start < floor < tip - 20, floor
        # Once the erased heights are compacted, the files are within the limit.
        self.wait_until(lambda: self.index_size(0) <= limit, timeout=300)

        self.log.info("After a restart the floor stays, and the heights below it are not read again")
        self.stop_node(0)
        position = len(self.debug_log(0))
        # Without a limit, so that only the stored floor keeps the heights below it from being read again.
        self.start_node(0, extra_args=['-opreturnindex=1', '-opreturnmaxsize=0', '-vbparams=mweb:-2:0'])
        self.wait_until(lambda: 'RUNNING' in STATE_LINE.findall(self.debug_log(0)[position:]))
        assert_equal(OLDER_LINE.findall(self.debug_log(0)[position:]), [])
        assert TRIM_LINE.search(self.debug_log(0)[position:]) is None
        # listopreturns passes the heights below the floor as one gap with the reason "trimmed".
        floor = node.getopreturninfo()['floor']
        assert_equal(node.listopreturns('asc', '', 1)['gaps'][0], {'from': 0, 'to': floor - 1, 'reason': 'trimmed'})

        self.log.info("-reindex with room under the limit: nothing is written below the floor, nor written again, and the index does not trim")
        floor = int(TRIM_LINE.findall(self.debug_log(0))[-1][0])
        self.stop_node(0)
        position = len(self.debug_log(0))
        # The trim made room of a tenth of the limit, and the large blocks after it filled that room again: how far
        # depends on when the index measured its files. They may hold anything up to the limit by now, and even a start
        # that adds no block adds a little to them, so this one gets a higher limit.
        before = self.index_files(0)
        self.start_node(0, extra_args=['-opreturnindex=1', '-opreturnmaxsize={}'.format(LIMIT_MIB + 20), '-vbparams=mweb:-2:0', '-reindex'])
        self.wait_until(lambda: node.getblockcount() == tip
                        and 'OP_RETURN index: block {},'.format(tip) in self.debug_log(0)[position:], timeout=600)
        assert TRIM_LINE.search(self.debug_log(0)[position:]) is None
        assert [h for h, _ in BLOCK_LINE.findall(self.debug_log(0)[position:]) if int(h) < floor] == []
        # The database never changes a table that it has written, so the blocks, written again, would be in new files. A
        # start that writes none of them again adds its log and, now and then, a merged table.
        added = sum(size for name, size in self.index_files(0).items() if name not in before)
        assert added < sum(before.values()) // 4, (added, sum(before.values()))

        self.log.info("Node 1 prunes, with its index off, and then switches its index on")
        self.sync_blocks(timeout=600)
        pruned.pruneblockchain(tip)
        lowest = pruned.getblockchaininfo()['pruneheight']
        assert lowest > start, lowest
        self.stop_node(1)
        position = len(self.debug_log(1))
        self.start_node(1, extra_args=['-opreturnindex=1', '-prune=1', '-vbparams=mweb:-2:0'])
        self.wait_until(lambda: DONE_LINE.search(self.debug_log(1)[position:]) is not None, timeout=120)
        assert_equal(tuple(int(v) for v in DONE_LINE.findall(self.debug_log(1)[position:])[0]), (lowest, 0, 0))
        read = [(int(h), int(n)) for h, n in OLDER_LINE.findall(self.debug_log(1)[position:])]
        assert_equal([h for h, _ in read], list(range(tip, lowest - 1, -1)))
        for height, rows in read:
            assert_equal(rows, OUTPUTS_PER_BLOCK if start < height <= start + LARGE_BLOCKS else 0)
        # listopreturns passes the heights whose blocks were gone as one gap with the reason "pruned".
        assert_equal(pruned.listopreturns('asc', '', 1)['gaps'][0], {'from': 0, 'to': lowest - 1, 'reason': 'pruned'})
        # The default limit of a node that prunes by hand is 1 GiB, which these blocks do not reach.
        assert TRIM_LINE.search(self.debug_log(1)) is None

        self.log.info("Node 2 recorded the blocks before it deleted them: it still answers for them, with the proof")
        self.sync_blocks([node, recorder], timeout=600)
        self.wait_until(lambda: recorder.getopreturninfo()['synced'], timeout=300)
        recorder.pruneblockchain(tip)
        height = start + 1
        assert recorder.getblockchaininfo()['pruneheight'] > height
        blockhash = recorder.getblockhash(height)
        answer = recorder.getblockopreturns(blockhash, 2)
        assert_equal([answer['recorded'], answer['opreturns']], [True, OUTPUTS_PER_BLOCK])
        txid = answer['rows'][0]['txid']
        assert_equal(answer['proof'], node.gettxoutproof([txid], blockhash))
        assert_equal(recorder.verifytxoutproof(answer['proof']), [txid])
        found = recorder.gettxopreturns(txid, 2)
        assert_equal([found['blockhash'], found['opreturns']], [blockhash, OUTPUTS_PER_BLOCK])
        assert_equal(recorder.decoderawtransaction(found['hex'])['txid'], txid)

        for i in range(3):
            assert 'OP_RETURN index: state FAILED' not in self.debug_log(i)


if __name__ == '__main__':
    OpReturnPrunedTest().main()
