#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test how many blocks a node that is behind asks a peer for at a time.

As a rule it is 16. With more than two download windows (2048 blocks) to go, a
peer is allowed one more, up to 128, for each block that it sends within half a
second of the request, and 16 again after a block that takes longer. Two
exceptions: while 512 blocks are on their way in all, no peer gets more than 16,
nor does a peer that once let the others wait for such a block.
"""
import time

from test_framework.address import ADDRESS_BCRT1_UNSPENDABLE
from test_framework.messages import CBlockHeader, FromHex, msg_generic, msg_headers
from test_framework.p2p import P2PInterface
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal

NUM_BLOCKS = 3500


class BlockPeer(P2PInterface):
    """Remembers the blocks that the node asks for, and sends them when it is told to."""
    def __init__(self, miner):
        super().__init__()
        self.miner = miner
        self.requested = []
        self.sent = 0

    def on_getdata(self, message):
        self.requested += [inv.hash for inv in message.inv]

    def waiting(self):
        """Return how many blocks the node waits for."""
        self.sync_with_ping()
        return len(self.requested) - self.sent

    def send_blocks(self, count):
        """Send this many blocks, in the order in which the node asks for them."""
        while count > 0:
            assert self.waiting() > 0
            for block_hash in self.requested[self.sent:][:count]:
                self.send_message(msg_generic(b'block', bytes.fromhex(self.miner.getblock('%064x' % block_hash, 0))))
                self.sent += 1
                count -= 1
        self.sync_with_ping()


class BlockDownloadTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 2
        # Without MWEB: the first block with it needs a payment into it.
        self.extra_args = [['-vbparams=mweb:-2:0']] * 2

    def setup_network(self):
        self.setup_nodes()  # The nodes stay unconnected: node 1 only learns of the blocks from the test's peers.

    def run_test(self):
        miner, node = self.nodes
        hashes = []
        while len(hashes) < NUM_BLOCKS:
            hashes += miner.generatetoaddress(500, ADDRESS_BCRT1_UNSPENDABLE)
        headers = [FromHex(CBlockHeader(), miner.getblockheader(block_hash, False)) for block_hash in hashes]
        # The node's clock stands still: every block comes quickly unless the test moves the clock.
        now = int(time.time())
        node.setmocktime(now)

        self.log.info("A new peer is asked for 16 blocks, and for one more after each block that comes quickly, up to 128")
        peer = node.add_p2p_connection(BlockPeer(miner))
        peer.send_message(msg_headers(headers[:2000]))
        peer.send_message(msg_headers(headers[2000:]))
        assert_equal(peer.waiting(), 16)
        peer.send_blocks(1)
        assert_equal(peer.waiting(), 17)
        peer.send_blocks(110)
        assert_equal(peer.waiting(), 127)
        peer.send_blocks(10)
        assert_equal(peer.waiting(), 128)

        self.log.info("While 512 blocks are on their way in all, it is not asked for more")
        others = [node.add_p2p_connection(BlockPeer(miner)) for _ in range(25)]
        for other in others:
            other.send_message(msg_headers(headers[-1:]))
            assert_equal(other.waiting(), 16)
        peer.send_blocks(16)
        assert_equal(peer.waiting(), 112)
        peer.send_blocks(1)
        assert_equal(peer.waiting(), 128)
        with node.assert_debug_log(['Cleared nodestate for peer=%d\n' % (1 + i) for i in range(25)], timeout=30):
            for other in others:
                other.peer_disconnect()

        self.log.info("After a block that does not come quickly, the peer is asked for 16 at a time again")
        now += 1
        node.setmocktime(now)
        peer.send_blocks(1)
        assert_equal(peer.waiting(), 127)
        peer.send_blocks(121)
        assert_equal(peer.waiting(), 16)
        peer.send_blocks(16)
        assert_equal(peer.waiting(), 26)

        self.log.info("After a block that the other peers had to wait for, too, that stays so")
        other = node.add_p2p_connection(BlockPeer(miner))
        other.send_message(msg_headers(headers[-1:]))
        while other.waiting() > 0:  # until the download window ends
            other.send_blocks(other.waiting())
        now += 1
        node.setmocktime(now)
        peer.send_blocks(26)
        assert_equal(peer.waiting(), 16)
        peer.send_blocks(16)
        assert_equal(peer.waiting(), 16)
        assert_equal(other.waiting(), 128)

        self.log.info("With two download windows or less to go, no peer is asked for more than 16 at a time")
        while node.getblockcount() < NUM_BLOCKS - 2048:
            peer.send_blocks(peer.waiting())
            other.send_blocks(other.waiting())
        other.send_blocks(other.waiting())
        assert_equal(peer.waiting(), 16)
        assert_equal(other.waiting(), 16)

        self.log.info("The node asked these two peers for each block once, and left none out")
        requested = peer.requested + other.requested
        assert_equal(sorted(requested), sorted(int(block_hash, 16) for block_hash in hashes[:len(requested)]))


if __name__ == '__main__':
    BlockDownloadTest().main()
