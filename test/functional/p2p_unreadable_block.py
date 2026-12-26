#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that a node goes on when a peer asks for a stored block that the node cannot read back.

The block files of node 0 are damaged while it is stopped. When the node cannot read a block that a peer asks for, it
logs an error and disconnects the peer, which can then ask another node, and it keeps serving its other blocks. A
block asked for with its MWEB data is sent as stored, without being parsed, so that kind of request is tested with a
block that cannot be found in its file. A restart with -reindex drops the damaged blocks and downloads them again
from node 1.
"""

import os

from test_framework.messages import (
    BlockTransactionsRequest,
    CInv,
    MSG_BLOCK,
    MSG_CMPCT_BLOCK,
    MSG_FILTERED_BLOCK,
    MSG_MWEB_BLOCK,
    MSG_MWEB_HEADER,
    MSG_WITNESS_FLAG,
    msg_getblocktxn,
    msg_getdata,
)
from test_framework.p2p import P2PInterface
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal


class P2PUnreadableBlockTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        # The check at start would find a damaged block among the last ones.
        self.extra_args = [['-checkblocks=1'], []]

    def damage(self, height, offset, data):
        """Overwrite bytes of a stored block. Offset 0 is the start of its header."""
        node = self.nodes[0]
        with open(os.path.join(node.datadir, self.chain, 'blocks', 'blk00000.dat'), 'r+b') as block_file:
            stored = block_file.read()
            assert_equal(stored.count(self.headers[height]), 1)
            block_file.seek(stored.index(self.headers[height]) + offset)
            block_file.write(data)

    def inv(self, height, inv_type):
        return msg_getdata([CInv(inv_type, int(self.hashes[height], 16))])

    def check_unreadable(self, height, message):
        node = self.nodes[0]
        peer = node.add_p2p_connection(P2PInterface())
        with node.assert_debug_log(['Cannot read block {} (height {}) from disk, disconnecting peer'.format(self.hashes[height], height)]):
            peer.send_message(message)
            peer.wait_for_disconnect()
        node.disconnect_p2ps()
        assert_equal(node.getblockcount(), self.tip)

    def check_served(self, height, inv_type):
        peer = self.nodes[0].add_p2p_connection(P2PInterface())
        peer.send_message(self.inv(height, inv_type))
        peer.wait_for_block(int(self.hashes[height], 16))
        self.nodes[0].disconnect_p2ps()

    def run_test(self):
        node = self.nodes[0]
        self.tip = node.getblockcount()
        old, recent, raw = self.tip - 40, self.tip - 3, self.tip - 30
        self.hashes = {height: node.getblockhash(height) for height in (old, old + 1, recent, raw)}
        self.headers = {height: bytes.fromhex(node.getblockheader(blockhash, False)) for height, blockhash in self.hashes.items()}
        # getblocktxn is answered for the last ten blocks, a full block is sent for older ones.
        request = msg_getblocktxn()
        request.block_txn_request = BlockTransactionsRequest(int(self.hashes[recent], 16), [0])

        self.log.info("Damage two blocks so that they cannot be parsed, and one so that it cannot be found in its file")
        self.stop_node(0)
        for height in (old, recent):
            self.damage(height, 80, b'\xff')
        self.damage(raw, -8, bytes(4))
        self.start_node(0)

        self.log.info("Ask for them")
        for inv_type in (MSG_BLOCK, MSG_BLOCK | MSG_WITNESS_FLAG, MSG_FILTERED_BLOCK, MSG_CMPCT_BLOCK, MSG_MWEB_HEADER):
            self.check_unreadable(old, self.inv(old, inv_type))
        self.check_unreadable(recent, request)
        self.check_unreadable(raw, self.inv(raw, MSG_MWEB_BLOCK))

        self.log.info("The node still serves its other blocks")
        for inv_type in (MSG_BLOCK, MSG_MWEB_BLOCK):
            self.check_served(old + 1, inv_type)

        self.log.info("A restart with -reindex downloads the damaged blocks again")
        self.restart_node(0, extra_args=['-reindex'])
        self.connect_nodes(0, 1)
        self.sync_blocks()
        for height in (old, recent, raw):
            for inv_type in (MSG_BLOCK, MSG_MWEB_BLOCK):
                self.check_served(height, inv_type)


if __name__ == '__main__':
    P2PUnreadableBlockTest().main()
