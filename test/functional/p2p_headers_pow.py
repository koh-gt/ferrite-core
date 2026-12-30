#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test when the node computes the proof of work of the headers that a peer sends.

It is computed once for each header:
- Headers that are in the block index were checked before they were added.
- Headers of a chain with too little work are checked and not stored; the node
  remembers that it checked them.
- A header that was not checked before is checked, also when it comes together
  with headers that were.

And only for headers that have a place in the chain:
- Of headers that do not connect to one that the node has, only the first is
  checked, as they are not used.
- The first header that the node does not have must follow the rules of its place,
  such as the difficulty.
"""

import time

from test_framework.blocktools import create_block, create_coinbase
from test_framework.messages import CBlockHeader, FromHex, msg_headers, uint256_from_compact
from test_framework.p2p import P2PInterface
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

# The height of the active chain of node0: more than the 144 blocks that a branch may be behind
HEIGHT = 200
MAX_HEADERS_RESULTS = 2000


class HeadersPoWTest(BitcoinTestFramework):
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

    def expect_not_checked(self, node, msgs):
        return node.assert_debug_log(msgs, unexpected_msgs=["Checking the proof of work"])

    def run_test(self):
        self.test_checked_once()
        self.test_place_in_chain()

    def test_checked_once(self):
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
        self.sync_peer, self.sync_chain = peer, chain

    def test_place_in_chain(self):
        node = self.nodes[0]
        tip = node.getblockheader(node.getbestblockhash())
        tip_hash, height = int(tip["hash"], 16), tip["height"]
        peer = node.add_p2p_connection(P2PInterface())
        chain = self.make_headers(tip_hash, tip["time"], height + 1, 9)

        self.log.info("Of headers that do not connect only the first is checked, and the node asks for those before them")
        with self.expect_checked(node, 1, 1, ["missing prev block", "sending getheaders"]):
            peer.send_and_ping(msg_headers(chain[2:4]))
        with self.expect_checked(node, 1, 1, ["(0 -> 10): invalid header received"]):
            peer.send_and_ping(msg_headers(chain[1:]))
        assert_equal(node.getblockchaininfo()["headers"], height)

        self.log.info("They are checked and stored when they connect")
        with self.expect_checked(node, 1, 1):
            peer.send_and_ping(msg_headers(chain[:1]))
        with self.expect_checked(node, 6, 9):
            peer.send_and_ping(msg_headers(chain))
        assert_equal(node.getblockchaininfo()["headers"], height + 9)
        assert peer.is_connected

        self.log.info("A header from the future is not stored and does not count against the peer")
        chain[-1].rehash()
        future = create_block(chain[-1].sha256, create_coinbase(height + 10), int(time.time()) + 3 * 60 * 60)
        future.nVersion = 0x20000000
        future.solve()
        with node.assert_debug_log(["time-too-new"], unexpected_msgs=["Misbehaving"]):
            peer.send_and_ping(msg_headers([CBlockHeader(future)]))
        assert_equal(node.getblockchaininfo()["headers"], height + 9)
        assert peer.is_connected

        self.log.info("A header with another difficulty than its place has is not checked, and its sender is dropped")
        # One that follows the last header, and one on a branch with too little work
        genesis = node.getblockheader(node.getblockhash(0))
        for prev_hash, prev_time in ((chain[-1].sha256, chain[-1].nTime), (int(genesis["hash"], 16), genesis["time"])):
            peer = node.add_p2p_connection(P2PInterface())
            wrong = CBlockHeader()
            wrong.nVersion = 0x20000000
            wrong.hashPrevBlock = prev_hash
            wrong.nTime = prev_time + 1
            wrong.nBits = 0x207ffffe
            with self.expect_not_checked(node, ["bad-diffbits"]):
                peer.send_message(msg_headers([wrong]))
                peer.wait_for_disconnect()
        assert_equal(node.getblockchaininfo()["headers"], height + 9)

        self.log.info("The same holds for headers that do not continue the headers sync with the peer that sends them")
        node, peer = self.nodes[1], self.sync_peer
        more = self.make_headers(self.sync_chain[-1].sha256, self.sync_chain[-1].nTime, MAX_HEADERS_RESULTS + 1, 20)
        with self.expect_checked(node, 1, 1, ["Initial headers sync aborted", "(0 -> 10): invalid header received"]):
            peer.send_and_ping(msg_headers(more[10:]))
        with self.expect_checked(node, 0, MAX_HEADERS_RESULTS, ["Initial headers sync started"]):
            peer.send_and_ping(msg_headers(self.sync_chain))
        with self.expect_checked(node, 19, 20, ["incomplete headers message"]):
            peer.send_and_ping(msg_headers(more))
        assert_equal(node.getblockchaininfo()["headers"], 0)
        assert peer.is_connected


if __name__ == '__main__':
    HeadersPoWTest().main()
