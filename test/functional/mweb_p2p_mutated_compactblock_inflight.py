#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test when a compact block from one peer ends a block request sent to another.

The node requests each block from one peer at a time. When the block arrives
from a different peer as a compact block, the node ends the request to the
first peer only once the block has connected: part of a block's MWEB data is
checked only then, and a copy of the block that turns out to be different must
not end the download of the real block. When the block connects, every request
for it ends.

Node 0 requests a block from a first peer and then receives that block from a
second peer as a compact block:
1. with MWEB data that does not connect: the request to the first peer stays
   in place, and the first peer's answer completes the block. The second peer
   is disconnected: a compact block carries the MWEB data as it is, so data
   that fails when the block connects is the sender's;
2. with MWEB data that connects: the request to the first peer ends;
3. with MWEB data that does not connect, before node 0 has the block's parent:
   the request to the first peer stays in place, and when the parent has come,
   the second peer is disconnected and the first peer's answer completes the
   block;
4. with the right MWEB data, before node 0 has the block's parent: the request
   to the first peer stays in place until the block connects, and ends then.

5. A peer that answers a request with a compact block for a block whose data
   node 0 already has (from another peer, not connected because a competing
   block of the same height came first) ends its own request; a compact block
   for it from a peer that holds no request leaves the request in place.
"""

import copy

from test_framework.fec_util import setup_mweb_chain
from test_framework.messages import (
    BlockTransactions,
    CBlock,
    CBlockHeader,
    FromHex,
    HeaderAndShortIDs,
    msg_block,
    msg_blocktxn,
    msg_cmpctblock,
    msg_headers,
    msg_sendcmpct,
    NODE_MWEB,
    NODE_NETWORK,
    NODE_WITNESS,
)
from test_framework.p2p import P2PInterface, p2p_lock
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal

# Compact block version 3 carries the MWEB data of a block.
CMPCT_VERSION_MWEB = 3


class CompactBlockPeer(P2PInterface):
    """A peer that sends version 3 compact blocks and answers getblocktxn when the test says so."""

    def send_compact_block(self, block, prefill_all=False, expect_disconnect=False):
        """Send block as a compact block.

        Only the coinbase is sent in full unless prefill_all is set, so the
        node has to ask this peer for the other transactions (at least the
        HogEx, which is never in a mempool). With prefill_all every
        transaction is sent in full and the node can build the block at once.

        With expect_disconnect the node must disconnect this peer for the
        block, so no answer to a ping can be waited for.
        """
        prefill = list(range(len(block.vtx))) if prefill_all else [0]
        compact_block = HeaderAndShortIDs()
        compact_block.initialize_from_block(block, prefill_list=prefill, version=CMPCT_VERSION_MWEB)
        message = msg_cmpctblock(compact_block.to_p2p(), version=CMPCT_VERSION_MWEB)
        if expect_disconnect:
            self.send_message(message)
            self.wait_for_disconnect()
        else:
            self.send_and_ping(message)

    def last_requested_indexes(self, block):
        """Return the transaction indexes of the last getblocktxn, which must be for block."""
        with p2p_lock:
            request = self.last_message["getblocktxn"].block_txn_request
        assert_equal(request.blockhash, block.sha256)
        return request.to_absolute()

    def send_requested_transactions(self, block):
        """Answer the last getblocktxn with the requested transactions of block."""
        response = msg_blocktxn()
        response.block_transactions = BlockTransactions(
            block.sha256,
            [block.vtx[index] for index in self.last_requested_indexes(block)],
        )
        self.send_and_ping(response)


class MWEBP2PMutatedCompactBlockInflightTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 2
        self.supports_cli = False

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def get_block(self, node, block_hash):
        block = FromHex(CBlock(), node.getblock(block_hash, 0))
        block.rehash()
        assert_equal(block.hash, block_hash)
        return block

    def changed_copy(self, block):
        """Return a copy of block, with the same hash, whose MWEB data does not connect."""
        copied = copy.deepcopy(block)
        inputs = copied.mweb_block.body.inputs
        assert_equal(len(inputs), 2)
        assert inputs[0].commitment != inputs[1].commitment
        inputs[0].commitment, inputs[1].commitment = inputs[1].commitment, inputs[0].commitment
        for mweb_input in inputs:
            mweb_input.rehash()
        copied.rehash()
        assert_equal(copied.sha256, block.sha256)
        return copied

    def heights_in_flight(self, node, peer_id):
        """Return the heights of the blocks that node has requested from the peer with id peer_id."""
        return next(peer["inflight"] for peer in node.getpeerinfo() if peer["id"] == peer_id)

    def add_compact_block_peer(self, node):
        """Connect a CompactBlockPeer to node and return it with its peer id on node."""
        peer = node.add_p2p_connection(CompactBlockPeer(), services=NODE_NETWORK | NODE_WITNESS | NODE_MWEB)
        peer.send_and_ping(msg_sendcmpct(announce=False, version=CMPCT_VERSION_MWEB))
        return peer, node.getpeerinfo()[-1]["id"]

    def mine_block_spending_two_coins(self, spenders):
        """Mine a block on node 1 with one MWEB spend from each of two wallets, so that it has two MWEB inputs."""
        for spender in spenders:
            spender.sendtoaddress(spender.getnewaddress(address_type="mweb"), 2)
        return self.nodes[1].generatetoaddress(1, self.miner.getnewaddress())[0]

    def run_test(self):
        node, source = self.nodes

        self.log.info("Set up the MWEB chain and four MWEB coins on node 1")
        setup_mweb_chain(source)
        self.miner = source.get_wallet_rpc(self.default_wallet_name)
        spenders = []
        for i in range(4):
            source.createwallet(wallet_name="spender%d" % i)
            spenders.append(source.get_wallet_rpc("spender%d" % i))
            self.miner.sendtoaddress(spenders[-1].getnewaddress(address_type="mweb"), 5)
            source.generatetoaddress(1, self.miner.getnewaddress())
        self.sync_blocks()

        self.log.info("Mine the blocks on node 1 alone")
        self.disconnect_nodes(0, 1)
        tip_hash = node.getbestblockhash()
        tip_height = node.getblockcount()
        block_hash = self.mine_block_spending_two_coins(spenders[0:2])
        next_block_hash = source.generatetoaddress(1, self.miner.getnewaddress())[0]
        parent_hash = source.generatetoaddress(1, self.miner.getnewaddress())[0]
        child_hash = self.mine_block_spending_two_coins(spenders[2:4])
        parent2_hash, child2_hash = source.generatetoaddress(2, self.miner.getnewaddress())
        block, next_block, parent, child, parent2, child2 = [self.get_block(source, h) for h in (
            block_hash, next_block_hash, parent_hash, child_hash, parent2_hash, child2_hash)]
        assert_equal(block.hashPrevBlock, int(tip_hash, 16))

        first, first_id = self.add_compact_block_peer(node)
        second, second_id = self.add_compact_block_peer(node)

        self.log.info("Part 1: node 0 requests the first block's missing transactions from the first peer")
        first.send_compact_block(block)
        # Only the HogEx is missing; the block is now in flight from the first peer.
        assert_equal(first.last_requested_indexes(block), [len(block.vtx) - 1])
        assert_equal(self.heights_in_flight(node, first_id), [tip_height + 1])

        self.log.info("A compact block whose MWEB data does not connect leaves that request in place")
        # The node disconnects the peer that sent the data.
        with node.assert_debug_log(expected_msgs=["mweb-connect-failed"]):
            second.send_compact_block(self.changed_copy(block), prefill_all=True, expect_disconnect=True)
        assert_equal(node.getbestblockhash(), tip_hash)
        assert_equal(self.heights_in_flight(node, first_id), [tip_height + 1])
        second, second_id = self.add_compact_block_peer(node)

        self.log.info("The first peer's answer completes the block")
        first.send_requested_transactions(block)
        assert_equal(node.getbestblockhash(), block_hash)
        assert_equal(self.heights_in_flight(node, first_id), [])

        self.log.info("Part 2: a compact block that connects ends the request to the first peer at once")
        # Both peers send this block with the MWEB data that its header commits to.
        first.send_compact_block(next_block)
        assert_equal(first.last_requested_indexes(next_block), [len(next_block.vtx) - 1])
        assert_equal(self.heights_in_flight(node, first_id), [tip_height + 2])
        second.send_compact_block(next_block, prefill_all=True)
        assert_equal(node.getbestblockhash(), next_block_hash)
        assert_equal(self.heights_in_flight(node, first_id), [])
        assert_equal(self.heights_in_flight(node, second_id), [])

        self.log.info("Part 3: a compact block whose MWEB data does not connect, sent before its parent, "
                      "leaves the request to the first peer in place")
        # The headers make node 0 request both blocks from the first peer.
        first.send_and_ping(msg_headers([CBlockHeader(parent), CBlockHeader(child)]))
        assert_equal(self.heights_in_flight(node, first_id), [tip_height + 3, tip_height + 4])
        # Node 0 stores the child from the second peer's compact block; it cannot check it without the parent.
        second.send_compact_block(self.changed_copy(child), prefill_all=True)
        assert_equal(node.getbestblockhash(), next_block_hash)
        assert_equal(self.heights_in_flight(node, first_id), [tip_height + 3, tip_height + 4])
        with node.assert_debug_log(expected_msgs=["mweb-connect-failed"]):
            first.send_and_ping(msg_block(parent))
        assert_equal(node.getbestblockhash(), parent_hash)
        assert_equal(self.heights_in_flight(node, first_id), [tip_height + 4])
        # The child's data failed when the parent let the node check it: its sender is disconnected.
        second.wait_for_disconnect()
        second, second_id = self.add_compact_block_peer(node)
        first.send_and_ping(msg_block(child))
        assert_equal(node.getbestblockhash(), child_hash)
        assert_equal(self.heights_in_flight(node, first_id), [])

        self.log.info("Part 4: a compact block with the right MWEB data, sent before its parent, "
                      "leaves the request to the first peer in place until the block connects")
        first.send_and_ping(msg_headers([CBlockHeader(parent2), CBlockHeader(child2)]))
        assert_equal(self.heights_in_flight(node, first_id), [tip_height + 5, tip_height + 6])
        second.send_compact_block(child2, prefill_all=True)
        assert_equal(node.getbestblockhash(), child_hash)
        assert_equal(self.heights_in_flight(node, first_id), [tip_height + 5, tip_height + 6])
        # With the parent the child connects from the stored copy; the first peer never answers for it.
        first.send_and_ping(msg_block(parent2))
        assert_equal(node.getbestblockhash(), child2_hash)
        # The request for a block ends when the block connects, in a callback that runs after the message.
        node.syncwithvalidationinterfacequeue()
        assert_equal(self.heights_in_flight(node, first_id), [])

        self.log.info("Part 5: a compact block that answers a request for a block that node 0 already has "
                      "ends that request")
        # Two blocks of the same height: node 0 connects the competing one, which comes first, and only
        # stores the other one.
        block5_hash = source.generatetoaddress(1, self.miner.getnewaddress())[0]
        source.invalidateblock(block5_hash)
        competitor_hash = source.generatetoaddress(1, self.miner.getnewaddress())[0]
        block5 = self.get_block(source, block5_hash)
        competitor = self.get_block(source, competitor_hash)
        # Node 0 requests a single block whose parent has connected as a compact block.
        first.send_and_ping(msg_headers([CBlockHeader(block5)]))
        assert_equal(self.heights_in_flight(node, first_id), [tip_height + 7])
        second.send_and_ping(msg_block(competitor))
        assert_equal(node.getbestblockhash(), competitor_hash)
        second.send_and_ping(msg_block(block5))
        assert_equal(node.getbestblockhash(), competitor_hash)
        assert_equal(self.heights_in_flight(node, first_id), [tip_height + 7])
        # A compact block from a peer that does not hold the request leaves the request in place.
        second.send_compact_block(block5)
        assert_equal(self.heights_in_flight(node, first_id), [tip_height + 7])
        first.send_compact_block(block5)
        assert_equal(self.heights_in_flight(node, first_id), [])


if __name__ == '__main__':
    MWEBP2PMutatedCompactBlockInflightTest().main()
