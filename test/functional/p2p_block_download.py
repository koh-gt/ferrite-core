#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test how many blocks a node that is behind asks each peer for at a time.

As a rule it asks each peer for 16. With more than two download windows (2048
blocks) to go, fewer than eight peers are asked for the 128 blocks that eight
peers would be asked for together.
"""
from test_framework.address import ADDRESS_BCRT1_UNSPENDABLE
from test_framework.messages import CBlockHeader, FromHex, msg_headers
from test_framework.p2p import P2PInterface
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal

NUM_BLOCKS = 2100


class SilentPeer(P2PInterface):
    """Remembers the blocks that the node asks for, and sends none."""
    def __init__(self):
        super().__init__()
        self.requested = []

    def on_getdata(self, message):
        self.requested += [inv.hash for inv in message.inv]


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
        hashes = miner.generatetoaddress(NUM_BLOCKS, ADDRESS_BCRT1_UNSPENDABLE)
        headers = [FromHex(CBlockHeader(), miner.getblockheader(block_hash, False)) for block_hash in hashes]
        peers = []

        def check_requests(peer, expected):
            peer.wait_until(lambda: len(peer.requested) >= expected)
            peer.sync_with_ping()
            assert_equal(len(peer.requested), expected)

        self.log.info("With two download windows or less to go, a peer is asked for 16 blocks")
        for _ in range(2):
            peers.append(node.add_p2p_connection(SilentPeer()))
            peers[-1].send_message(msg_headers(headers[:2000]))
            check_requests(peers[-1], 16)

        self.log.info("With more to go, fewer than eight peers are asked for 128 blocks together, and each for 16 at least")
        peers[0].send_message(msg_headers(headers[2000:]))
        check_requests(peers[0], 64)
        for expected in (42, 32, 25, 21, 18, 16, 16):
            peers.append(node.add_p2p_connection(SilentPeer()))
            for part in (headers[:2000], headers[2000:]):
                peers[-1].send_message(msg_headers(part))
            check_requests(peers[-1], expected)

        self.log.info("No block is asked for twice, and none is left out")
        requested = [block_hash for peer in peers for block_hash in peer.requested]
        assert_equal(sorted(requested), sorted(int(block_hash, 16) for block_hash in hashes[:len(requested)]))


if __name__ == '__main__':
    BlockDownloadTest().main()
