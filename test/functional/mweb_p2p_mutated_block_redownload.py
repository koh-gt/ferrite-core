#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that a block whose data was discarded is requested again from a connected peer.

A copy of a block can have MWEB data that differs from the block's without a
different block hash. Such a copy fails when the block connects, and the node
discards it. The block's index entry keeps its transaction count, so that the
blocks above it stay linked, and the node has to download the block again.

The node asks each peer for the blocks above that peer's last common block.
The test checks that this block is never above a block without data, in the
two ways in which that could happen, and how often the block is requested:

1. The copy is discarded while a request for the block is open with a peer
   that does not answer. A second peer sends the blocks above it. When the
   first peer is gone, the node must ask the second peer for the block.
2. The copy is stored without being checked, as a block of a chain with no
   more work than the active one, and a peer's last common block moves to it.
   When that chain gets more work, the copy fails and is discarded. The node
   must ask that peer for the block and move to the chain.

3. A peer that the node does not disconnect (noban permission) sends the
   changed copy each time. The node must not ask it again at once, but only
   after a block interval, and take the block when the peer has it.
4. The same with a copy that the node refuses as soon as it arrives, because
   its coinbase witness does not match the block's witness commitment.
5. A peer without the noban permission that answers each request for a block
   with a compact block made from such a copy. Such a compact copy is not
   punished, so the peer stays. The node pauses it after its second refused
   compact copy, not at once, because a third party can bring a wrong
   transaction in among those that the node takes from its own pools. Then it
   must take the block from another peer that has it.
6. A peer that stays (noban permission) and answers each request with a
   compact block that cannot be read. The node must not ask it again at once.
7. A copy of a transaction with the HogEx marker, which the node refuses. It
   must not be taken for the transaction when the node puts a compact block
   together: the node asks the peer for the transaction instead.

Parts 1 to 6 keep the node's tip more than 20 minutes old, so that the node
does not fetch the blocks of a new header at once: only the regular block
download, which works from the last common block, asks for blocks. Part 7
needs a recent tip, because a compact block that announces a new block is
only taken then.
"""

import copy
from decimal import Decimal

from test_framework.fec_util import setup_mweb_chain
from test_framework.messages import (
    CBlock,
    CBlockHeader,
    CTransaction,
    CTxInWitness,
    FromHex,
    HeaderAndShortIDs,
    msg_block,
    msg_blocktxn,
    msg_cmpctblock,
    msg_headers,
    msg_sendcmpct,
    msg_tx,
)
from test_framework.p2p import P2PDataStore, P2PInterface
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal

BLOCK_INTERVAL = 60
# The node fetches the blocks of a new header at once while its tip is younger than 20 block intervals.
OLD_TIP_AGE = 25 * BLOCK_INTERVAL


class CompactCopyPeer(P2PInterface):
    """Answers each request for one block with a compact block made from a changed copy of it, in which every
    transaction is included. It sends the other blocks it has in full."""

    def __init__(self, changed_copy, blocks):
        super().__init__()
        self.changed_copy = changed_copy
        self.blocks = {block.sha256: block for block in blocks}
        self.compact_copies_sent = 0

    def on_getdata(self, message):
        for inv in message.inv:
            if inv.hash == self.changed_copy.sha256:
                compact = HeaderAndShortIDs()
                compact.initialize_from_block(self.changed_copy, prefill_list=list(range(len(self.changed_copy.vtx))), version=3)
                self.send_message(msg_cmpctblock(compact.to_p2p(), version=3))
                self.compact_copies_sent += 1
            elif inv.hash in self.blocks:
                self.send_message(msg_block(self.blocks[inv.hash]))


class UnreadableCompactPeer(P2PInterface):
    """Answers each request for one block with a compact block that cannot be read (no transactions at all). It sends
    the other blocks it has in full."""

    def __init__(self, block, blocks):
        super().__init__()
        self.block = block
        self.blocks = {b.sha256: b for b in blocks}
        self.unreadable_sent = 0

    def on_getdata(self, message):
        for inv in message.inv:
            if inv.hash == self.block.sha256:
                compact = HeaderAndShortIDs()
                compact.header = CBlockHeader(self.block)
                compact.mweb_block = self.block.mweb_block
                self.send_message(msg_cmpctblock(compact.to_p2p(), version=3))
                self.unreadable_sent += 1
            elif inv.hash in self.blocks:
                self.send_message(msg_block(self.blocks[inv.hash]))


class CompactAnnouncer(P2PInterface):
    """Announces a block as a compact block and answers the requests that follow: for transactions of it with
    blocktxn, for the block with the block."""

    def __init__(self, block):
        super().__init__()
        self.block = block
        self.blocktxn_requests = []

    def on_getblocktxn(self, message):
        request = message.block_txn_request
        if request.blockhash == self.block.sha256:
            indexes = request.to_absolute()
            self.blocktxn_requests.append(indexes)
            answer = msg_blocktxn()
            answer.block_transactions.blockhash = self.block.sha256
            answer.block_transactions.transactions = [self.block.vtx[i] for i in indexes]
            self.send_message(answer)

    def on_getdata(self, message):
        for inv in message.inv:
            if inv.hash == self.block.sha256:
                self.send_message(msg_block(self.block))


class MWEBP2PMutatedBlockRedownloadTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 2
        self.extra_args = [['-checkblockindex=1'] for _ in range(self.num_nodes)]
        self.supports_cli = False

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def get_block(self, block_hash):
        block = FromHex(CBlock(), self.nodes[1].getblock(block_hash, 0))
        block.rehash()
        assert_equal(block.hash, block_hash)
        return block

    def mutated_copy(self, block):
        """A copy of the block with the same hash whose MWEB data does not connect."""
        mutated = copy.deepcopy(block)
        inputs = mutated.mweb_block.body.inputs
        assert len(inputs) >= 2
        assert inputs[0].commitment != inputs[1].commitment
        inputs[0].commitment, inputs[1].commitment = inputs[1].commitment, inputs[0].commitment
        for mweb_input in inputs:
            mweb_input.rehash()
        mutated.rehash()
        assert_equal(mutated.sha256, block.sha256)
        return mutated

    def witness_mutated_copy(self, block):
        """A copy of the block with the same hash whose coinbase witness does not match the block's witness commitment."""
        mutated = copy.deepcopy(block)
        coinbase = mutated.vtx[0]
        if not coinbase.wit.vtxinwit:
            coinbase.wit.vtxinwit = [CTxInWitness()]
        coinbase.wit.vtxinwit[0].scriptWitness.stack = [b'\x01' * 32]
        coinbase.rehash()
        mutated.rehash()
        assert_equal(mutated.sha256, block.sha256)
        return mutated

    def spend_mweb_coins(self):
        """Put one MWEB spend of each spender into node 1's mempool: the next block has two MWEB inputs, or more."""
        for spender in self.spenders:
            spender.sendtoaddress(spender.getnewaddress(address_type="mweb"), 1)
        assert_equal(len(self.nodes[1].getrawmempool()), 2)

    def serve(self, peer, blocks):
        """Make the peer announce the blocks; it sends each one that the node asks for."""
        for block in blocks:
            peer.block_store[block.sha256] = block
            peer.last_block_hash = block.sha256
        peer.send_message(msg_headers([CBlockHeader(block) for block in blocks]))

    def make_tip_old(self):
        node = self.nodes[0]
        node.setmocktime(node.getblockheader(node.getbestblockhash())['time'] + OLD_TIP_AGE)

    def run_test(self):
        node, miner_node = self.nodes
        miner = miner_node.get_wallet_rpc(self.default_wallet_name)

        self.log.info("Set up the MWEB chain and two wallets with an MWEB coin each")
        setup_mweb_chain(miner_node)
        self.spenders = []
        for name in ("spender0", "spender1"):
            miner_node.createwallet(wallet_name=name)
            self.spenders.append(miner_node.get_wallet_rpc(name))
            miner.sendtoaddress(self.spenders[-1].getnewaddress(address_type="mweb"), 10)
        miner_node.generatetoaddress(1, miner.getnewaddress())
        self.sync_all()
        self.disconnect_nodes(0, 1)

        self.test_request_ended(node, miner_node, miner)
        self.test_copy_stored_unchecked(node, miner_node, miner)
        self.test_peer_that_stays(node, miner_node, miner)
        self.test_copy_refused_on_arrival(node, miner_node, miner)
        self.test_compact_copy(miner_node, miner)
        self.test_unreadable_compact_block(miner_node, miner)
        self.test_marked_copy_in_extra_pool(miner_node, miner)

    def test_request_ended(self, node, miner_node, miner):
        self.log.info("Part 1: mine a parent with two MWEB inputs, a child and a grandchild")
        tip = node.getbestblockhash()
        self.spend_mweb_coins()
        parent, child, grandchild = [self.get_block(h) for h in miner_node.generatetoaddress(3, miner.getnewaddress())]
        self.make_tip_old()

        self.log.info("A peer that never sends blocks announces the parent and is asked for it")
        silent_peer = node.add_p2p_connection(P2PInterface())
        silent_peer.send_message(msg_headers([CBlockHeader(parent)]))
        silent_peer.wait_for_getdata([parent.sha256])

        self.log.info("Another peer sends a copy of the parent whose MWEB data does not connect")
        mutating_peer = node.add_p2p_connection(P2PInterface())
        with node.assert_debug_log(expected_msgs=["mweb-connect-failed"]):
            mutating_peer.send_message(msg_block(self.mutated_copy(parent)))
            mutating_peer.wait_for_disconnect()
        assert_equal(node.getbestblockhash(), tip)

        self.log.info("A third peer announces the three blocks and is asked for the child and the grandchild")
        peer = node.add_p2p_connection(P2PDataStore())
        self.serve(peer, [parent, child, grandchild])
        peer.wait_until(lambda: {child.sha256, grandchild.sha256} <= set(peer.getdata_requests))
        # The node handles a ping after the blocks, and looks for blocks to request from the peer after each message.
        peer.sync_with_ping()
        peer.sync_with_ping()
        assert_equal(node.getblock(grandchild.hash)['confirmations'], -1)
        assert_equal(node.getbestblockhash(), tip)
        # The request for the parent is still open with the first peer.
        assert parent.sha256 not in peer.getdata_requests

        self.log.info("When the first peer is gone, the third peer is asked for the parent")
        silent_peer.peer_disconnect()
        silent_peer.wait_for_disconnect()
        self.wait_until(lambda: len(node.getpeerinfo()) == 1)
        peer.wait_until(lambda: parent.sha256 in peer.getdata_requests)
        self.wait_until(lambda: node.getbestblockhash() == grandchild.hash)
        node.disconnect_p2ps()

    def test_copy_stored_unchecked(self, node, miner_node, miner):
        self.log.info("Part 2: mine two blocks of the same height, one with two MWEB inputs, and a block above that one")
        fork_point = node.getbestblockhash()
        self.spend_mweb_coins()
        fork_hash = miner_node.generatetoaddress(1, miner.getnewaddress())[0]
        fork = self.get_block(fork_hash)
        miner_node.invalidateblock(fork_hash)
        first = self.get_block(miner_node.generatetoaddress(1, miner.getnewaddress())[0])
        # Of two blocks with the same work the earlier one is preferred: node 1 returns to the first block it mined.
        miner_node.reconsiderblock(fork_hash)
        assert_equal(miner_node.getbestblockhash(), fork_hash)
        fork_child = self.get_block(miner_node.generatetoaddress(1, miner.getnewaddress())[0])
        assert_equal(first.hashPrevBlock, int(fork_point, 16))
        assert_equal(fork.hashPrevBlock, int(fork_point, 16))
        assert_equal(fork_child.hashPrevBlock, fork.sha256)

        self.log.info("The node gets the other block of that height first, from a peer, and makes it its tip")
        peer = node.add_p2p_connection(P2PDataStore())
        self.serve(peer, [first])
        self.wait_until(lambda: node.getbestblockhash() == first.hash)
        self.make_tip_old()

        self.log.info("A peer sends a copy of the block with two MWEB inputs whose MWEB data does not connect")
        # The block has no more work than the tip, so the node stores the copy and does not connect it.
        mutating_peer = node.add_p2p_connection(P2PInterface())
        mutating_peer.send_and_ping(msg_block(self.mutated_copy(fork)))
        assert_equal(node.getblock(fork.hash)['confirmations'], -1)
        assert_equal(node.getbestblockhash(), first.hash)

        self.log.info("The first peer announces that block and the one above it")
        # The node has data for the first of the two, so it asks for the second one only. With that block the chain
        # has more work than the active one; the node tries it, and the stored copy fails.
        with node.assert_debug_log(expected_msgs=["mweb-connect-failed"]):
            self.serve(peer, [fork, fork_child])
            mutating_peer.wait_for_disconnect()

        self.log.info("The node asks the first peer for the block as well and moves to its chain")
        peer.wait_until(lambda: peer.getdata_requests == [first.sha256, fork_child.sha256, fork.sha256])
        self.wait_until(lambda: node.getbestblockhash() == fork_child.hash)
        assert_equal(node.getblock(first.hash)['confirmations'], -1)
        node.disconnect_p2ps()

    def test_peer_that_stays(self, node, miner_node, miner):
        self.log.info("Part 3: mine a block with two MWEB inputs and a child")
        tip = miner_node.getbestblockhash()
        self.spend_mweb_coins()
        parent, child = [self.get_block(h) for h in miner_node.generatetoaddress(2, miner.getnewaddress())]
        self.restart_node(0, extra_args=['-checkblockindex=1', '-whitelist=noban@127.0.0.1'])
        self.make_tip_old()
        now = node.getblockheader(tip)['time'] + OLD_TIP_AGE

        self.log.info("A peer that is never disconnected announces both blocks and sends a changed copy of the first")
        peer = node.add_p2p_connection(P2PDataStore())
        copies = self.mutated_copy(parent)
        with node.assert_debug_log(expected_msgs=["mweb-connect-failed"]):
            self.serve(peer, [copies, child])
            peer.wait_until(lambda: peer.getdata_requests.count(child.sha256) == 1)
            peer.sync_with_ping()
        assert_equal(node.getbestblockhash(), tip)

        self.log.info("It is not asked for the block again before a block interval has passed")
        node.setmocktime(now + BLOCK_INTERVAL - 1)
        # The node looks for blocks to request from the peer after each message.
        for _ in range(10):
            peer.sync_with_ping()
        assert_equal(peer.getdata_requests.count(parent.sha256), 1)

        self.log.info("Then it is asked once, and once more an interval later, when it has the right copy")
        for requests in (2, 3):
            if requests == 3:
                peer.block_store[parent.sha256] = parent
            now += BLOCK_INTERVAL
            node.setmocktime(now)
            peer.wait_until(lambda: peer.getdata_requests.count(parent.sha256) == requests)
            for _ in range(10):
                peer.sync_with_ping()
            assert_equal(peer.getdata_requests.count(parent.sha256), requests)
        self.wait_until(lambda: node.getbestblockhash() == child.hash)

    def test_copy_refused_on_arrival(self, node, miner_node, miner):
        self.log.info("Part 4: mine two blocks")
        tip = miner_node.getbestblockhash()
        assert_equal(node.getbestblockhash(), tip)
        parent, child = [self.get_block(h) for h in miner_node.generatetoaddress(2, miner.getnewaddress())]
        self.make_tip_old()
        now = node.getblockheader(tip)['time'] + OLD_TIP_AGE

        self.log.info("A peer that is never disconnected sends a copy of the first that the node refuses when it arrives")
        peer = node.add_p2p_connection(P2PDataStore())
        peer_id = max(info['id'] for info in node.getpeerinfo())
        with node.assert_debug_log(expected_msgs=["Received mutated block from peer=%d" % peer_id]):
            self.serve(peer, [self.witness_mutated_copy(parent), child])
            peer.wait_until(lambda: peer.getdata_requests.count(child.sha256) == 1)
            peer.sync_with_ping()
        assert_equal(node.getbestblockhash(), tip)

        self.log.info("It is not asked for the block again before a block interval has passed")
        node.setmocktime(now + BLOCK_INTERVAL - 1)
        for _ in range(10):
            peer.sync_with_ping()
        assert_equal(peer.getdata_requests.count(parent.sha256), 1)

        self.log.info("Then it is asked again and sends the right copy")
        peer.block_store[parent.sha256] = parent
        node.setmocktime(now + BLOCK_INTERVAL)
        peer.wait_until(lambda: peer.getdata_requests.count(parent.sha256) == 2)
        self.wait_until(lambda: node.getbestblockhash() == child.hash)

    def test_compact_copy(self, miner_node, miner):
        self.log.info("Part 5: restart the node without the noban permission, and mine two blocks")
        self.restart_node(0)
        node = self.nodes[0]
        tip = miner_node.getbestblockhash()
        assert_equal(node.getbestblockhash(), tip)
        parent, child = [self.get_block(h) for h in miner_node.generatetoaddress(2, miner.getnewaddress())]
        self.make_tip_old()

        self.log.info("A peer answers each request for the first with a compact block made from a copy whose coinbase "
                      "witness is changed")
        compact_peer = node.add_p2p_connection(CompactCopyPeer(self.witness_mutated_copy(parent), [child]))
        compact_peer.send_and_ping(msg_sendcmpct(announce=False, version=3))
        with node.assert_debug_log(expected_msgs=["bad-witness-merkle-match"]):
            compact_peer.send_message(msg_headers([CBlockHeader(parent), CBlockHeader(child)]))
            compact_peer.wait_until(lambda: compact_peer.compact_copies_sent >= 2)
            compact_peer.sync_with_ping()
        assert_equal(node.getbestblockhash(), tip)

        self.log.info("Another peer has both blocks: the node takes them from it at once")
        honest_peer = node.add_p2p_connection(P2PDataStore())
        self.serve(honest_peer, [parent, child])
        self.wait_until(lambda: node.getbestblockhash() == child.hash, timeout=30)
        # Not punished, the first peer stays; it was paused after its second refused compact copy.
        assert compact_peer.is_connected
        compact_peer.sync_with_ping()
        assert_equal(compact_peer.compact_copies_sent, 2)

    def test_unreadable_compact_block(self, miner_node, miner):
        self.log.info("Part 6: restart the node with the noban permission, and mine two blocks")
        self.restart_node(0, extra_args=['-checkblockindex=1', '-whitelist=noban@127.0.0.1'])
        node = self.nodes[0]
        tip = miner_node.getbestblockhash()
        assert_equal(node.getbestblockhash(), tip)
        parent, child = [self.get_block(h) for h in miner_node.generatetoaddress(2, miner.getnewaddress())]
        self.make_tip_old()

        self.log.info("A peer that stays answers each request for the first with a compact block that cannot be read")
        bad_peer = node.add_p2p_connection(UnreadableCompactPeer(parent, [child]))
        bad_peer.send_and_ping(msg_sendcmpct(announce=False, version=3))
        with node.assert_debug_log(expected_msgs=["invalid compact block"]):
            bad_peer.send_message(msg_headers([CBlockHeader(parent), CBlockHeader(child)]))
            bad_peer.wait_until(lambda: bad_peer.unreadable_sent >= 1)
            bad_peer.sync_with_ping()
        assert_equal(node.getbestblockhash(), tip)

        self.log.info("Another peer has both blocks: the node takes them from it at once")
        honest_peer = node.add_p2p_connection(P2PDataStore())
        self.serve(honest_peer, [parent, child])
        self.wait_until(lambda: node.getbestblockhash() == child.hash, timeout=30)
        assert bad_peer.is_connected
        bad_peer.sync_with_ping()
        assert_equal(bad_peer.unreadable_sent, 1)

    def test_marked_copy_in_extra_pool(self, miner_node, miner):
        node = self.nodes[0]
        self.log.info("Part 7: a transaction that the node does not have, and a block that holds it")
        tip = miner_node.getbestblockhash()
        assert_equal(node.getbestblockhash(), tip)
        # A transparent transaction: it spends one old coinbase output, so that no MWEB part goes into the block.
        coin = next(u for u in miner.listunspent(200) if u['address'].startswith('rfec1q'))
        raw = miner.createrawtransaction([{'txid': coin['txid'], 'vout': coin['vout']}],
                                         {miner.getnewaddress('', 'bech32'): coin['amount'] - Decimal('0.001')})
        txid = miner_node.sendrawtransaction(miner.signrawtransactionwithwallet(raw)['hex'])
        tx = FromHex(CTransaction(), miner_node.getrawtransaction(txid))
        block = self.get_block(miner_node.generatetoaddress(1, miner.getnewaddress())[0])
        for block_tx in block.vtx:
            block_tx.rehash()
        tx_index = [t.hash for t in block.vtx].index(txid)
        assert block.vtx[-1].hogex and 0 < tx_index < len(block.vtx) - 1
        # A recent tip: the node takes a compact block that announces the next block.
        node.setmocktime(node.getblockheader(tip)['time'] + BLOCK_INTERVAL)

        self.log.info("A peer sends a copy of the transaction with the HogEx marker, which the node refuses")
        marker_peer = node.add_p2p_connection(P2PInterface())
        marked = copy.deepcopy(tx)
        marked.hogex = True
        with node.assert_debug_log(expected_msgs=["hogex"]):
            marker_peer.send_and_ping(msg_tx(marked))
        assert txid not in node.getrawmempool()

        self.log.info("A peer announces the block as a compact block that lists the transaction by its short ID")
        announcer = node.add_p2p_connection(CompactAnnouncer(block))
        announcer.send_and_ping(msg_sendcmpct(announce=False, version=3))
        compact = HeaderAndShortIDs()
        compact.initialize_from_block(block, prefill_list=[0, len(block.vtx) - 1], version=3)
        with node.assert_debug_log(expected_msgs=[], unexpected_msgs=["bad-hogex-position"]):
            announcer.send_message(msg_cmpctblock(compact.to_p2p(), version=3))
            self.wait_until(lambda: node.getbestblockhash() == block.hash, timeout=30)
        # The node did not take the marked copy, but asked for the transaction.
        assert_equal(announcer.blocktxn_requests, [[tx_index]])


if __name__ == '__main__':
    MWEBP2PMutatedBlockRedownloadTest().main()
