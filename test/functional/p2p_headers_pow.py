#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that the proof of work of a header is computed once.

- Headers that are in the block index were checked before they were added.
- Headers of a chain with too little work are checked and not stored; the node
  remembers that it checked them.
- A header that was not checked before is checked, also when it comes together
  with headers that were.
"""

from test_framework.blocktools import create_block, create_coinbase
from test_framework.messages import CBlockHeader, FromHex, msg_headers, uint256_from_compact
from test_framework.p2p import P2PInterface
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

# The height of the active chain of node0: more than the 144 blocks that a branch may be behind
HEIGHT = 200
MAX_HEADERS_RESULTS = 2000


class HeadersPoWOnceTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 2
        # Regtest blocks have a work of 2 each, so a full message of headers is not enough for node1
        self.extra_args = [[], ["-minimumchainwork={:#x}".format(4 * MAX_HEADERS_RESULTS)]]

    def setup_network(self):
        self.setup_nodes()

    def make_headers(self, prev_hash, prev_time, start_height, count):
        headers = []
        for height in range(start_height, start_height + count):
            block = create_block(prev_hash, create_coinbase(height), prev_time + 1)
            block.nVersion = 0x20000000
            block.solve()
            headers.append(CBlockHeader(block))
            prev_hash, prev_time = block.sha256, block.nTime
        return headers

    def expect_checked(self, node, checked, total, more=()):
        """The debug.log says how many of the headers of a message the proof of work is computed for."""
        return node.assert_debug_log(["Checking the proof of work of %d of %d headers" % (checked, total), *more])

    def run_test(self):
        node = self.nodes[0]
        genesis = node.getblock(node.getbestblockhash())
        genesis_hash = int(genesis["hash"], 16)
        node.generatetoaddress(HEIGHT, node.get_deterministic_priv_key().address)
        tip = node.getbestblockhash()
        known = [FromHex(CBlockHeader(), node.getblockheader(node.getblockhash(h), False)) for h in range(1, HEIGHT + 1)]
        peer = node.add_p2p_connection(P2PInterface())

        self.log.info("Headers in the block index are not checked again")
        for _ in range(2):
            with self.expect_checked(node, 0, HEIGHT):
                peer.send_and_ping(msg_headers(known))

        self.log.info("A header of a chain with too little work is checked, not stored, and not checked again")
        stale = self.make_headers(genesis_hash, genesis["time"] + 1, 1, 1)
        with self.expect_checked(node, 1, 1, ["Ignoring low-work chain"]):
            peer.send_and_ping(msg_headers(stale))
        for _ in range(2):
            with self.expect_checked(node, 0, 1, ["Ignoring low-work chain"]):
                peer.send_and_ping(msg_headers(stale))
        stale[0].rehash()
        assert_raises_rpc_error(-5, "Block not found", node.getblockheader, stale[0].hash)
        assert_equal(node.getbestblockhash(), tip)
        assert peer.is_connected

        self.log.info("A new header is checked when it follows known ones")
        bad = create_block(int(tip, 16), create_coinbase(HEIGHT + 1), known[-1].nTime + 1)
        bad.nVersion = 0x20000000
        bad.rehash()
        while bad.scrypt256 <= uint256_from_compact(bad.nBits):
            bad.nNonce += 1
            bad.rehash()
        with self.expect_checked(node, 1, 2, ["header with invalid proof of work"]):
            peer.send_message(msg_headers([known[-1], CBlockHeader(bad)]))
            peer.wait_for_disconnect()
        assert_raises_rpc_error(-5, "Block not found", node.getblockheader, bad.hash)

        self.log.info("The headers of a headers sync that starts again are not checked again")
        node = self.nodes[1]
        peer = node.add_p2p_connection(P2PInterface())
        chain = self.make_headers(genesis_hash, genesis["time"], 1, MAX_HEADERS_RESULTS)
        with self.expect_checked(node, MAX_HEADERS_RESULTS, MAX_HEADERS_RESULTS, ["Initial headers sync started"]):
            peer.send_and_ping(msg_headers(chain))
        # Not the headers that the node asked for: the sync ends, and the message starts it again
        with self.expect_checked(node, 0, MAX_HEADERS_RESULTS, ["Initial headers sync started"]):
            peer.send_and_ping(msg_headers(chain))
        assert_equal(node.getblockchaininfo()["headers"], 0)


if __name__ == '__main__':
    HeadersPoWOnceTest().main()
