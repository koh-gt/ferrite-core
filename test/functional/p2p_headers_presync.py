#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test the headers sync of a chain whose work is not yet known to be enough.

A node stores the headers of such a chain only after it has downloaded them once and seen that the
chain reaches the work it requires (presync), and then downloaded them again (redownload). Test that:

- an honest chain syncs this way, and a node with the noban permission stores the headers at once;
- a reorganisation of more than 4000 blocks succeeds;
- while the initial headers sync with an outbound sync peer advances this way, the peer is neither
  evicted for its chain nor dropped for a slow headers sync, up to a limit that depends on the number
  of headers expected; a sync peer that stops sending is dropped after the usual time;
- an outbound peer whose chain ends before it has the minimum chain work, or is not valid, is dropped at
  once, and the next peer is asked;
- during the initial sync, at most one such sync runs besides the sync peer's: the place is freed when
  that sync has not advanced for ten minutes or has reached its limit, and the answer that was in flight
  for an ended sync is dropped without punishment and the peer is asked again;
- once a chain with the minimum chain work is stored, the syncs of other peers end and their answers
  are handled as usual; sendheaders is sent only then;
- a header whose proof of work does not meet its target is refused;
- -reindex and -loadblock still store chains with less work than the minimum.
"""

import os
import random
import shutil
import time

from test_framework.fec_util import setup_mweb_chain
from test_framework.messages import (
    CBlock,
    CBlockHeader,
    CInv,
    FromHex,
    MSG_BLOCK,
    msg_headers,
    msg_inv,
    uint256_from_compact,
)
from test_framework.p2p import (
    P2PInterface,
    p2p_lock,
)
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import (
    assert_equal,
)

MAX_HEADERS_RESULTS = 2000
# Regtest blocks have the work of 2 each: the chain work of the block at height h is 2 * (h + 1).
def work_at(height):
    return 2 * (height + 1)

HONEST_HEIGHT = 4100           # length of the first chain of node0
NODE1_MIN_WORK_HEIGHT = 3000   # node1 and node2 need the work of the chain up to this height
REORG_BLOCKS = 4110            # blocks mined by node0 for the reorganisation; node1 mines two more
UNREACHABLE_WORK = 1 << 40     # more work than any chain in this test
PRESYNC_END_HEIGHT = 7000      # node5 needs the work of the chain up to this height

HEADERS_RESPONSE_TIME = 120
EXTRA_SYNC_STALE_TIME = 10 * 60
# The mock time of nodes 3 and 4 is set so that the node expects this many headers: the limit of an initial
# headers sync is then 15 minutes plus 4 ms a header (1700 s), the headers sync timeout 15 minutes plus 1 ms a
# header (1100 s), and the chain sync timeout 20 minutes plus 2 minutes for the last getheaders (1320 s).
EXPECTED_HEADERS = 200000
SYNC_LIMIT = 900 + EXPECTED_HEADERS * 4 // 1000
HEADERS_TIMEOUT = 900 + EXPECTED_HEADERS // 1000
STEP = 110


class HeadersServer(P2PInterface):
    """A peer that serves a fixed chain of headers in answer to getheaders, at once or when told."""

    def __init__(self, headers, auto_answer=False):
        super().__init__()
        self.headers = headers
        self.index = {h.sha256: i for i, h in enumerate(headers)}
        self.auto_answer = auto_answer
        self.requests = []
        self.answers = 0

    def on_getheaders(self, message):
        self.requests.append(message)
        if self.auto_answer:
            self.answer(message)

    def next_headers(self, message):
        for h in message.locator.vHave:
            if h in self.index:
                start = self.index[h] + 1
                return self.headers[start:start + MAX_HEADERS_RESULTS]
        return []

    def answer(self, message=None):
        with p2p_lock:
            if message is None:
                message = self.requests[-1]
        self.answers += 1
        self.send_message(msg_headers(headers=self.next_headers(message)))

    def wait_for_requests(self, count, timeout=60):
        self.wait_until(lambda: len(self.requests) >= count, timeout=timeout)


class HeadersPresyncTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 6
        self.rpc_timeout = 240
        base = ["-checkblockindex=0", "-debug=net"]
        self.extra_args = [
            base,
            base + ["-minimumchainwork=%x" % work_at(NODE1_MIN_WORK_HEIGHT)],
            base + ["-minimumchainwork=%x" % work_at(NODE1_MIN_WORK_HEIGHT), "-whitelist=noban@127.0.0.1"],
            base + ["-minimumchainwork=%x" % UNREACHABLE_WORK],
            base + ["-minimumchainwork=%x" % UNREACHABLE_WORK],
            base + ["-minimumchainwork=%x" % work_at(PRESYNC_END_HEIGHT)],
        ]

    def setup_network(self):
        # Nodes are connected once there is a chain to sync
        self.setup_nodes()

    def get_headers(self, node, start, end):
        """The headers of the active chain of node from height start to end, inclusive."""
        hashes = [r['result'] for r in node.batch([node.getblockhash.get_request(h) for h in range(start, end + 1)])]
        hexes = [r['result'] for r in node.batch([node.getblockheader.get_request(h, False) for h in hashes])]
        headers = []
        for x in hexes:
            header = FromHex(CBlockHeader(), x)
            header.rehash()
            headers.append(header)
        return headers

    def extend_headers(self, headers, count):
        """Headers that extend the given ones with count more, as regtest's difficulty rules want them."""
        out = []
        prev = headers[-1]
        for _ in range(count):
            block = CBlock()
            block.nVersion = 0x20000000
            block.hashPrevBlock = prev.sha256
            block.hashMerkleRoot = random.getrandbits(256)
            block.nTime = prev.nTime + 60
            block.nBits = 0x207fffff
            block.nNonce = 0
            block.solve()
            header = CBlockHeader(block)
            out.append(header)
            prev = header
        return out

    def check_chainwork_assumption(self):
        node = self.nodes[0]
        for h in [0, 100, node.getblockcount()]:
            assert_equal(int(node.getblockheader(node.getblockhash(h))['chainwork'], 16), work_at(h))

    def test_honest_sync(self):
        self.log.info("Mine a chain of %d blocks on node0; node1 syncs it through the presync, node2 (noban) at once" % HONEST_HEIGHT)
        node0, node1, node2 = self.nodes[0:3]
        setup_mweb_chain(node0)
        node0.generate(HONEST_HEIGHT - node0.getblockcount())
        self.check_chainwork_assumption()
        start = time.time()
        with node1.assert_debug_log(expected_msgs=["Initial headers sync started with peer=",
                                                   "Pre-synchronizing blockheaders, height: %d (" % MAX_HEADERS_RESULTS,
                                                   "Initial headers sync transition with peer=",
                                                   "Initial headers sync complete with peer="], timeout=240):
            with node2.assert_debug_log(expected_msgs=[], unexpected_msgs=["Initial headers sync started with peer="]):
                self.connect_nodes(1, 0)
                # node2 gives the noban permission to its inbound peers
                self.connect_nodes(0, 2)
                self.sync_blocks(self.nodes[0:3], timeout=240)
        self.log.info("Synced in %.1f s" % (time.time() - start))
        assert_equal([p['presynced_headers'] for p in node1.getpeerinfo()], [-1])
        assert_equal(node1.getbestblockhash(), node0.getbestblockhash())
        assert_equal(node2.getbestblockhash(), node0.getbestblockhash())

    def test_large_reorg(self):
        self.log.info("Test that a reorganisation of more than %d blocks succeeds" % REORG_BLOCKS)
        node0, node1 = self.nodes[0:2]
        self.disconnect_nodes(1, 0)
        self.disconnect_nodes(0, 2)
        node0.generate(REORG_BLOCKS)
        node1.generate(REORG_BLOCKS + 2)
        self.connect_nodes(1, 0)
        self.connect_nodes(0, 2)
        self.sync_blocks(self.nodes[0:3], timeout=600)
        assert_equal(node0.getbestblockhash(), node1.getbestblockhash())
        assert_equal(node0.getblockcount(), HONEST_HEIGHT + REORG_BLOCKS + 2)

    def test_sync_peer_timers(self, chain):
        self.log.info("Test the timers of an outbound sync peer whose headers sync advances without storing headers")
        node = self.nodes[3]
        t = self.genesis_time + EXPECTED_HEADERS * 60
        node.setmocktime(t)
        start = t

        peer_a = node.add_outbound_p2p_connection(HeadersServer(chain), p2p_idx=0)
        peer_a.wait_for_requests(1)
        # A second outbound peer, so that the node has another peer to sync from.
        peer_b = node.add_outbound_p2p_connection(HeadersServer(chain), p2p_idx=1)
        peer_b.sync_with_ping()
        with p2p_lock:
            assert_equal(len(peer_b.requests), 0)

        self.log.info("Answer each getheaders %d s after the last one, past the chain sync and headers sync timeouts" % STEP)
        answered = 0
        while start + STEP * answered <= start + 1430:
            peer_a.answer()
            answered += 1
            peer_a.wait_for_requests(answered + 1)
            t += STEP
            node.setmocktime(t)
            peer_a.sync_with_ping()
        assert peer_a.is_connected
        elapsed = t - start
        assert elapsed > 1320 and elapsed > HEADERS_TIMEOUT
        # One getheaders for each answer, and the first one: no other getheaders went out.
        with p2p_lock:
            assert_equal(len(peer_a.requests), answered + 1)
        self.log.info("None of the %d headers is stored" % (answered * MAX_HEADERS_RESULTS))
        assert_equal([tip['height'] for tip in node.getchaintips()], [0])
        assert_equal(node.getblockchaininfo()['headers'], 0)

        self.log.info("Keep answering: the sync peer is dropped at the limit of %d s" % SYNC_LIMIT)
        with node.assert_debug_log(expected_msgs=["Timeout downloading headers from peer="]):
            while t + STEP < start + SYNC_LIMIT:
                peer_a.answer()
                answered += 1
                peer_a.wait_for_requests(answered + 1)
                t += STEP
                node.setmocktime(t)
                peer_a.sync_with_ping()
            t = start + SYNC_LIMIT + 1
            node.setmocktime(t)
            peer_a.wait_for_disconnect()

        self.log.info("The next sync peer stops answering after three answers: it is dropped after the usual time")
        peer_b.wait_for_requests(1)
        # A third one, so that the node has another peer to sync from again.
        node.add_outbound_p2p_connection(HeadersServer(chain), p2p_idx=2)
        for i in range(3):
            peer_b.answer()
            peer_b.wait_for_requests(i + 2)
            if i < 2:
                t += STEP
                node.setmocktime(t)
                peer_b.sync_with_ping()
        last_progress = t
        while t < last_progress + HEADERS_TIMEOUT - 100:
            t += 100
            node.setmocktime(t)
            peer_b.sync_with_ping()
        assert peer_b.is_connected
        with node.assert_debug_log(expected_msgs=["Timeout downloading headers from peer="]):
            t = last_progress + HEADERS_TIMEOUT + 60
            node.setmocktime(t)
            peer_b.wait_for_disconnect()
        node.disconnect_p2ps()

    def test_useless_sync_peer(self, chain):
        self.log.info("Test that an outbound sync peer whose chain does not help is dropped at once and the next one is asked")
        node = self.nodes[3]
        wrong = CBlock()
        wrong.nVersion = 0x20000000
        wrong.hashPrevBlock = chain[3000].sha256
        wrong.nTime = chain[3000].nTime + 60
        wrong.nBits = 0x207ffffe
        wrong.solve()
        wrong_difficulty = chain[:3001] + [CBlockHeader(wrong)]
        wrong_difficulty += self.extend_headers(wrong_difficulty, 4001 - len(wrong_difficulty))
        for name, headers, answers in [
                ("ends in the first message", chain[:1501], 1),
                ("ends in the third message", chain[:4501], 3),
                ("ends with the second message", chain[:4001], 3),
                ("has a wrong difficulty in the second message", wrong_difficulty, 2)]:
            self.log.info("- its chain %s" % name)
            peer_a = node.add_outbound_p2p_connection(HeadersServer(headers), p2p_idx=0)
            peer_a.wait_for_requests(1)
            peer_b = node.add_outbound_p2p_connection(HeadersServer(chain), p2p_idx=1)
            with p2p_lock:
                assert_equal(len(peer_b.requests), 0)
            with node.assert_debug_log(expected_msgs=["headers chain has insufficient work"]):
                for i in range(answers):
                    peer_a.wait_for_requests(i + 1)
                    peer_a.answer()
                peer_a.wait_for_disconnect()
            peer_b.wait_for_requests(1)
            peer_b.answer()
            peer_b.wait_for_requests(2)
            assert peer_b.is_connected
            node.disconnect_p2ps()

    def test_extra_sync_place(self, chain):
        self.log.info("Test the place for one extra headers sync during the initial sync")
        node = self.nodes[4]
        t = self.genesis_time + EXPECTED_HEADERS * 60
        node.setmocktime(t)

        # The sync peer is inbound, so that it stays the sync peer in this test.
        sync_peer = node.add_p2p_connection(HeadersServer(chain))
        sync_peer.wait_for_requests(1)
        sync_peer.answer()
        sync_peer.wait_for_requests(2)

        peer_x = node.add_p2p_connection(HeadersServer(chain))
        peer_y = node.add_p2p_connection(HeadersServer(chain))
        peer_z = node.add_p2p_connection(HeadersServer(chain))
        for p in [peer_x, peer_y, peer_z]:
            p.sync_with_ping()
            with p2p_lock:
                assert_equal(len(p.requests), 0)

        def announce(peer):
            peer.send_and_ping(msg_inv(inv=[CInv(MSG_BLOCK, random.getrandbits(256))]))

        self.log.info("A block inv from peer_x gets a getheaders; its answer starts an extra headers sync")
        announce(peer_x)
        peer_x.wait_for_requests(1)
        with node.assert_debug_log(expected_msgs=["Initial headers sync started with peer=1:"]):
            peer_x.answer()
            peer_x.wait_for_requests(2)

        self.log.info("While it advances, peer_y gets no getheaders for a block inv, and its headers start no sync")
        announce(peer_y)
        with p2p_lock:
            assert_equal(len(peer_y.requests), 0)
        with node.assert_debug_log(expected_msgs=["Not starting a low-work headers sync with peer=2: one with peer=1 runs"]):
            peer_y.send_and_ping(msg_headers(headers=chain[1:1 + MAX_HEADERS_RESULTS]))

        self.log.info("After ten minutes without progress, the place is free: peer_y takes it, the sync of peer_x ends")
        t += EXTRA_SYNC_STALE_TIME + 1
        node.setmocktime(t)
        announce(peer_y)
        peer_y.wait_for_requests(1)
        with node.assert_debug_log(expected_msgs=["Ending the low-work headers sync with peer=1, which has stalled or reached its limit, for peer=2"]):
            peer_y.answer()
            peer_y.wait_for_requests(2)
        take_time = t

        self.log.info("The answer that was in flight to peer_x is dropped without punishment, and peer_x is asked again")
        with node.assert_debug_log(expected_msgs=["Dropping 2000 headers from peer=1 that continue an ended headers sync"],
                                   unexpected_msgs=["Misbehaving"]):
            peer_x.answer(peer_x.requests[1])
            peer_x.wait_for_requests(3)
        with p2p_lock:
            assert_equal(peer_x.requests[2].locator.vHave[0], chain[0].sha256)
        assert peer_x.is_connected

        self.log.info("A sync that advances every nine minutes keeps the place until its limit, then loses it")
        while t + 540 < take_time + SYNC_LIMIT:
            t += 540
            node.setmocktime(t)
            with p2p_lock:
                requests = len(peer_y.requests)
            peer_y.answer()
            peer_y.wait_for_requests(requests + 1)
        announce(peer_z)
        with p2p_lock:
            assert_equal(len(peer_z.requests), 0)
        t = take_time + SYNC_LIMIT + 1
        node.setmocktime(t)
        announce(peer_z)
        peer_z.wait_for_requests(1)
        with node.assert_debug_log(expected_msgs=["Ending the low-work headers sync with peer=2, which has stalled or reached its limit, for peer=3"]):
            peer_z.answer()
            peer_z.wait_for_requests(2)
        node.disconnect_p2ps()

    def test_presync_end(self, chain):
        self.log.info("Test that the syncs of other peers end once a chain with the minimum chain work is stored")
        node = self.nodes[5]
        sync_peer = node.add_p2p_connection(HeadersServer(chain))
        sync_peer.wait_for_requests(1)
        assert_equal(node.getpeerinfo()[0]['presynced_headers'], -1)
        sync_peer.answer()
        sync_peer.wait_for_requests(2)
        assert_equal(node.getpeerinfo()[0]['presynced_headers'], MAX_HEADERS_RESULTS)

        other = node.add_p2p_connection(HeadersServer(chain))
        other.send_and_ping(msg_inv(inv=[CInv(MSG_BLOCK, random.getrandbits(256))]))
        other.wait_for_requests(1)
        other.answer()
        other.wait_for_requests(2)

        self.log.info("Announcements from a third peer during the presync do not end it")
        announcer = node.add_p2p_connection(P2PInterface())
        with node.assert_debug_log(expected_msgs=[], unexpected_msgs=["Initial headers sync aborted"]):
            announcer.send_and_ping(msg_headers(headers=[chain[-1]]))

        self.log.info("The sync peer's chain is stored; the sync of the other peer ends")
        with node.assert_debug_log(expected_msgs=["Ending the low-work headers sync with peer=1: a chain with enough work is stored"]):
            while True:
                with p2p_lock:
                    assert "sendheaders" not in sync_peer.last_message
                    requests = len(sync_peer.requests)
                sync_peer.answer()
                sync_peer.sync_with_ping()
                if max(tip['height'] for tip in node.getchaintips()) >= PRESYNC_END_HEIGHT:
                    break
                sync_peer.wait_for_requests(requests + 1)
        assert_equal([p['presynced_headers'] for p in node.getpeerinfo()], [-1, -1, -1])

        self.log.info("The late answer of the other peer connects and is processed as usual")
        with node.assert_debug_log(expected_msgs=[], unexpected_msgs=["Misbehaving"]):
            other.answer(other.requests[1])
            other.wait_for_requests(3)
        assert other.is_connected

        self.log.info("sendheaders is sent once the peer has shown a chain with the minimum chain work")
        sync_peer.wait_until(lambda: "sendheaders" in sync_peer.last_message)

        self.log.info("A header whose proof of work does not meet the target that it claims ends the connection")
        header = self.extend_headers(chain, 1)[0]
        while header.scrypt256 <= uint256_from_compact(header.nBits):
            header.nNonce += 1
            header.rehash()
        peer = node.add_p2p_connection(P2PInterface())
        with node.assert_debug_log(expected_msgs=["header with invalid proof of work"]):
            peer.send_message(msg_headers(headers=[header]))
            peer.wait_for_disconnect()
        node.disconnect_p2ps()

    def test_local_paths(self):
        self.log.info("Test that -reindex and -loadblock store a chain with less work than the minimum")
        node2 = self.nodes[2]
        height = node2.getblockcount()
        self.disconnect_nodes(0, 2)
        self.stop_node(2)
        blocks_dir = os.path.join(node2.datadir, self.chain, "blocks")
        copy_dir = os.path.join(self.options.tmpdir, "blocks_copy")
        os.mkdir(copy_dir)
        shutil.copyfile(os.path.join(blocks_dir, "blk00000.dat"), os.path.join(copy_dir, "blk00000.dat"))

        self.start_node(2, extra_args=["-reindex", "-minimumchainwork=%x" % UNREACHABLE_WORK, "-checkblockindex=0"])
        self.wait_until(lambda: node2.getblockcount() == height, timeout=600)

        node3 = self.nodes[3]
        self.restart_node(3, extra_args=["-loadblock=%s" % os.path.join(copy_dir, "blk00000.dat"),
                                         "-minimumchainwork=%x" % UNREACHABLE_WORK, "-checkblockindex=0"])
        self.wait_until(lambda: node3.getblockcount() == height, timeout=600)

    def run_test(self):
        self.genesis_time = self.nodes[0].getblockheader(self.nodes[0].getblockhash(0))['time']
        self.test_honest_sync()
        self.test_large_reorg()

        self.log.info("Build a chain of headers for the peers of nodes 3 to 5")
        tip = self.nodes[0].getblockcount()
        chain = self.get_headers(self.nodes[0], 0, tip)
        chain += self.extend_headers(chain, 18 * MAX_HEADERS_RESULTS - len(chain) + 1)
        assert len(chain) > 18 * MAX_HEADERS_RESULTS

        self.test_sync_peer_timers(chain)
        self.test_useless_sync_peer(chain)
        self.test_extra_sync_place(chain)
        self.test_presync_end(self.get_headers(self.nodes[0], 0, self.nodes[0].getblockcount()))
        self.test_local_paths()


if __name__ == '__main__':
    HeadersPresyncTest().main()
