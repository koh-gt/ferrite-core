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

A compact block that the node cannot use, for a block that it waits for from
another peer, does not count as a block: the peer that sent it is not allowed
more, and if the download waits for this peer, it does not get more time.
"""
import time

from test_framework.address import ADDRESS_BCRT1_UNSPENDABLE
from test_framework.messages import CBlock, CBlockHeader, FromHex, HeaderAndShortIDs, msg_cmpctblock, msg_generic, msg_headers, msg_sendcmpct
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

    def send_block(self, block_hash):
        self.send_message(msg_generic(b'block', bytes.fromhex(self.miner.getblock('%064x' % block_hash, 0))))
        self.sent += 1

    def send_blocks(self, count):
        """Send this many blocks, in the order in which the node asks for them."""
        while count > 0:
            assert self.waiting() > 0
            for block_hash in self.requested[self.sent:][:count]:
                self.send_block(block_hash)
                count -= 1
        self.sync_with_ping()

    def send_unusable_compact_block(self, block_hash):
        """Send a compact block with a transaction that the node does not have. The node does not ask this peer for it."""
        self.send_message(msg_sendcmpct(announce=False, version=2))
        compact_block = HeaderAndShortIDs()
        compact_block.initialize_from_block(FromHex(CBlock(), self.miner.getblock(block_hash, 0)), version=2)
        compact_block.shortids.append(1)
        self.send_message(msg_cmpctblock(compact_block.to_p2p(), version=2))
        self.sync_with_ping()
        assert 'getblocktxn' not in self.last_message


class BlockDownloadTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 3
        # Without MWEB: the first block with it needs a payment into it.
        self.extra_args = [['-vbparams=mweb:-2:0']] * 3

    def setup_network(self):
        self.setup_nodes()  # The nodes stay unconnected: nodes 1 and 2 only learn of the blocks from the test's peers.

    def run_test(self):
        miner, node, _ = self.nodes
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

        self.log.info("Compact blocks that the node cannot use, for a block that it waits for, do not allow a peer more")
        assert_equal(peer.requested[peer.sent], int(hashes[node.getblockcount()], 16))
        other = node.add_p2p_connection(BlockPeer(miner))
        for _ in range(10):
            other.send_unusable_compact_block(hashes[node.getblockcount()])
        other.send_message(msg_headers(headers[-1:]))
        assert_equal(other.waiting(), 16)
        with node.assert_debug_log(['Cleared nodestate for peer=26\n'], timeout=30):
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

        self.test_no_more_time(miner, self.nodes[2], hashes, headers)

    def test_no_more_time(self, miner, node, hashes, headers):
        self.log.info("A peer that the download waits for gets no more time for a compact block that the node cannot use")
        # Set the clock past the direct-fetch window so the node is in IBD, as in a real initial download.
        now = max(int(time.time()), headers[-1].nTime) + 3600
        node.setmocktime(now)
        first, second, third = [node.add_p2p_connection(BlockPeer(miner)) for _ in range(3)]
        for peer in (first, second, third):
            peer.send_message(msg_headers(headers[:2000]))
            peer.sync_with_ping()
        # The first two peers keep one block each, 16 and 17, and the peers send all others until the download window ends.
        kept = [int(block_hash, 16) for block_hash in hashes[15:17]]
        assert_equal([first.requested[-1], second.requested[0]], kept)
        sent = set(kept)
        with node.assert_debug_log(['Stall started peer=0\n'], timeout=30):
            while any(set(peer.requested) - sent for peer in (first, second, third)):
                for peer in (first, second, third):
                    for block_hash in [block_hash for block_hash in peer.requested if block_hash not in sent]:
                        peer.send_block(block_hash)
                        sent.add(block_hash)
                    peer.sync_with_ping()
        assert_equal(node.getblockcount(), 15)

        node.setmocktime(now + 1)
        first.send_unusable_compact_block(hashes[16])
        # An unsolicited complete compact block for another peer's in-flight block during IBD must also not reset the stall timer.
        complete_cb = HeaderAndShortIDs()
        complete_cb.initialize_from_block(FromHex(CBlock(), miner.getblock(hashes[16], 0)), version=2)
        first.send_message(msg_cmpctblock(complete_cb.to_p2p(), version=2))
        first.sync_with_ping()
        third.sync_with_ping()
        assert_equal(node.getconnectioncount(), 3)
        with node.assert_debug_log(['Peer=0 is stalling block download, disconnecting\n'], timeout=30):
            node.setmocktime(now + 3)
            first.wait_for_disconnect()
        # The node asks one of the others for the block instead, and the download goes on.
        self.wait_until(lambda: any(kept[0] in peer.requested for peer in (second, third)), timeout=30)
        peer = second if kept[0] in second.requested else third
        peer.send_block(kept[0])
        peer.sync_with_ping()
        assert_equal(node.getblockcount(), 16)
        second.send_block(kept[1])
        second.sync_with_ping()
        assert node.getblockcount() > 1000


if __name__ == '__main__':
    BlockDownloadTest().main()
