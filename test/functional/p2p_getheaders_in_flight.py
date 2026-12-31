#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test when the node sends getheaders and sendheaders to a peer.

- The node has at most one getheaders in flight to a peer: a new one goes out
  once the peer has answered with a headers message, or after two minutes.
- The node sends sendheaders only once the peer has shown a chain with more
  than the minimum chain work.
"""

import time

from test_framework.blocktools import create_block, create_coinbase
from test_framework.messages import CBlockHeader, CInv, MSG_BLOCK, msg_headers, msg_inv
from test_framework.p2p import P2PInterface
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal

# Regtest blocks have a work of 2 each, genesis included: 0x10 needs more than 7 blocks on top
MINIMUM_CHAIN_WORK = 0x10


class GetHeadersInFlightTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1
        self.extra_args = [["-minimumchainwork={:#x}".format(MINIMUM_CHAIN_WORK)]]

    def announce_unknown_block(self, peer, n):
        peer.send_and_ping(msg_inv([CInv(MSG_BLOCK, 0x1000 + n)]))

    def run_test(self):
        node = self.nodes[0]
        now = int(time.time())
        node.setmocktime(now)

        self.log.info("The first peer gets the initial getheaders, and no sendheaders")
        peer = node.add_p2p_connection(P2PInterface())
        peer.wait_for_getheaders()
        peer.sync_with_ping()
        assert_equal(peer.message_count["getheaders"], 1)
        assert_equal(peer.message_count["sendheaders"], 0)

        self.log.info("A block announcement sends no second getheaders while one is in flight")
        self.announce_unknown_block(peer, 1)
        assert_equal(peer.message_count["getheaders"], 1)

        self.log.info("Once the peer answers, the next announcement sends one")
        peer.send_and_ping(msg_headers())
        self.announce_unknown_block(peer, 2)
        peer.wait_until(lambda: peer.message_count["getheaders"] == 2)
        self.announce_unknown_block(peer, 3)
        assert_equal(peer.message_count["getheaders"], 2)

        self.log.info("Without an answer, a new one goes out after two minutes")
        node.setmocktime(now + 119)
        self.announce_unknown_block(peer, 4)
        assert_equal(peer.message_count["getheaders"], 2)
        node.setmocktime(now + 122)
        self.announce_unknown_block(peer, 5)
        peer.wait_until(lambda: peer.message_count["getheaders"] == 3)

        self.log.info("sendheaders goes out once the peer shows enough work")
        genesis = node.getblock(node.getbestblockhash())
        blocks = []
        prev_hash, prev_time = int(genesis["hash"], 16), genesis["time"]
        for height in range(1, 10):
            block = create_block(prev_hash, create_coinbase(height), prev_time + 1)
            block.nVersion = 0x20000000
            block.solve()
            blocks.append(block)
            prev_hash, prev_time = block.sha256, block.nTime
        # Three blocks: a work of 8, below the minimum chain work
        peer.send_and_ping(msg_headers([CBlockHeader(b) for b in blocks[:3]]))
        assert_equal(peer.message_count["sendheaders"], 0)
        # All nine: a work of 20
        peer.send_and_ping(msg_headers([CBlockHeader(b) for b in blocks]))
        peer.wait_until(lambda: peer.message_count["sendheaders"] == 1)
        assert_equal(node.getblockheader(blocks[-1].hash)["height"], 9)


if __name__ == '__main__':
    GetHeadersInFlightTest().main()
