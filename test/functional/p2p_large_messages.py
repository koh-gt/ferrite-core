#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test the length limits for incoming P2P messages.

A message may be up to 4 MB (MAX_PROTOCOL_MESSAGE_LENGTH). Once the version
handshake is complete, block and compact block messages, which carry a whole
MWEB block, may be up to 32 MB (MAX_BLOCK_MESSAGE_LENGTH). Check that:

- before the handshake, a message over 4 MB disconnects the peer, also when
  it is a block or compact block message;
- after the handshake, any other message over 4 MB disconnects the peer, and
  a block or compact block message over 32 MB does too, while one of 32 MB is
  received and processed;
- inbound peers that send messages of 32 MB slowly hold only the part they
  have sent: meanwhile another inbound peer's valid block, in a block message
  of 32 MB, is received and connected, and afterwards the slow peers finish
  their messages, which are received and processed;
- the messages over 4 MB that inbound peers are still sending count against
  a total of 128 MB with the bytes received so far, not with the length their
  header announces: a peer whose next bytes would take the total over it is
  disconnected; a completed message and the message of a peer that has
  disconnected stop counting; messages up to 4 MB and messages from outbound
  peers and from inbound peers with the noban permission are not counted;
- a peer whose counted message stays unfinished for longer than 20 minutes
  (TIMEOUT_INTERVAL) is disconnected, also when its protocol version is too
  old for the pings that ask for a reply, and its bytes stop counting; the
  time counts from the message's first bytes, also for a peer that answers
  the node's pings.
"""

import struct
import time

from test_framework.blocktools import create_block, create_coinbase
from test_framework.messages import (
    MAX_BLOCK_MESSAGE_LENGTH,
    MAX_PROTOCOL_MESSAGE_LENGTH,
)
from test_framework.p2p import P2PInterface
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, p2p_port

HEADER_SIZE = 24
MAX_INBOUND_LARGE_MESSAGES_TOTAL = 128 * 1000 * 1000
TIMEOUT_INTERVAL = 20 * 60  # net.h
BIP0031_VERSION = 60000  # version.h: the node asks for a reply to its pings only from later versions
# The part of its message that each slow peer sends before the others send theirs
SLOW_PEER_PART = 1000 * 1000


class msg_raw:
    """A message of any type with the given payload."""

    def __init__(self, msgtype, payload):
        self.msgtype = msgtype
        self.payload = payload

    def serialize(self):
        return self.payload

    def __repr__(self):
        return "msg_raw(msgtype={}, {} bytes)".format(self.msgtype, len(self.payload))


class NoVerackPeer(P2PInterface):
    """Sends its version message, but never the verack."""

    def on_version(self, message):
        pass


class QuietPeer(P2PInterface):
    """Sends nothing of its own accord, so that a partly sent message stays intact."""

    def on_ping(self, message):
        pass


class AnsweringPeer(P2PInterface):
    """Answers the node's pings until answer_pings is set to False."""

    def __init__(self):
        super().__init__()
        self.answer_pings = True

    def on_ping(self, message):
        if self.answer_pings:
            super().on_ping(message)


class OldVersionPeer(QuietPeer):
    """Announces protocol version BIP0031_VERSION: the node's pings to it ask for no reply, and the node does
    not answer its pings either."""

    def peer_connect_send_version(self, services):
        super().peer_connect_send_version(services)
        self.on_connection_send_msg.nVersion = BIP0031_VERSION


def junk_message(conn, msgtype, length):
    """A complete message whose payload does not deserialize as any message."""
    return conn.build_message(msg_raw(msgtype, b'\xff' * length))


def header_only(conn, msgtype, length):
    """The header of a message of the given length, without its payload."""
    return conn.magic_bytes + msgtype.ljust(12, b'\x00') + struct.pack('<I', length) + b'\x00' * 4


class LargeMessagesTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.setup_clean_chain = True

    def setup_network(self):
        # Besides its usual port (the framework's bind=127.0.0.1), the node listens on a second port, where every peer
        # gets the noban permission
        self.noban_port = p2p_port(self.num_nodes)
        self.extra_args = [['-whitebind=noban@127.0.0.1:{}'.format(self.noban_port)]]
        self.setup_nodes()

    def run_test(self):
        self.test_before_handshake()
        self.test_after_handshake()
        self.test_slow_and_honest_peers()
        self.test_inbound_total()
        self.test_unfinished_message_timeout()
        self.test_timeout_counts_from_the_message()

    def newest_peer_id(self):
        return max(peer['id'] for peer in self.nodes[0].getpeerinfo())

    def peer_bytesrecv(self, peer_id):
        for peer in self.nodes[0].getpeerinfo():
            if peer['id'] == peer_id:
                return peer['bytesrecv']
        return None

    def send_accepted(self, conn, peer_id, data):
        """Send data and wait until the node has read it, without refusing it."""
        before = self.peer_bytesrecv(peer_id)

        def read_by_node():
            bytesrecv = self.peer_bytesrecv(peer_id)
            assert bytesrecv is not None, "peer={} disconnected".format(peer_id)
            return bytesrecv >= before + len(data)

        with self.nodes[0].assert_debug_log(expected_msgs=[], unexpected_msgs=['HEADER ERROR', 'LARGE MESSAGES TOTAL']):
            conn.send_raw_message(data)
            self.wait_until(read_by_node)
        assert conn.is_connected

    def send_refused(self, conn, data, log):
        """Send data and check that the node logs the error and disconnects the peer."""
        with self.nodes[0].assert_debug_log([log]):
            conn.send_raw_message(data)
            conn.wait_for_disconnect()

    def test_before_handshake(self):
        node = self.nodes[0]
        self.log.info("Before the version handshake, a block message over 4 MB disconnects the peer")
        conn = node.add_p2p_connection(P2PInterface(), send_version=False, wait_for_verack=False)
        self.send_refused(conn, header_only(conn, b'block', MAX_PROTOCOL_MESSAGE_LENGTH + 1),
                          'HEADER ERROR - SIZE (block, {} bytes)'.format(MAX_PROTOCOL_MESSAGE_LENGTH + 1))

        self.log.info("So does a compact block message over 4 MB from a peer that has not sent its verack")
        conn = node.add_p2p_connection(NoVerackPeer(), wait_for_verack=False)
        conn.wait_for_verack()
        self.send_refused(conn, header_only(conn, b'cmpctblock', MAX_PROTOCOL_MESSAGE_LENGTH + 1),
                          'HEADER ERROR - SIZE (cmpctblock, {} bytes)'.format(MAX_PROTOCOL_MESSAGE_LENGTH + 1))
        node.disconnect_p2ps()

    def test_after_handshake(self):
        node = self.nodes[0]
        self.log.info("After the handshake, a message over 4 MB of another type disconnects the peer")
        for msgtype in [b'tx', b'blocktxn', b'headers', b'mwebheader', b'mwebleafset', b'mwebutxos']:
            conn = node.add_p2p_connection(P2PInterface())
            self.send_refused(conn, header_only(conn, msgtype, MAX_PROTOCOL_MESSAGE_LENGTH + 1),
                              'HEADER ERROR - SIZE ({}, {} bytes)'.format(msgtype.decode(), MAX_PROTOCOL_MESSAGE_LENGTH + 1))

        for msgtype in [b'block', b'cmpctblock']:
            self.log.info("A {} message over 32 MB disconnects the peer".format(msgtype.decode()))
            conn = node.add_p2p_connection(P2PInterface())
            self.send_refused(conn, header_only(conn, msgtype, MAX_BLOCK_MESSAGE_LENGTH + 1),
                              'HEADER ERROR - SIZE ({}, {} bytes)'.format(msgtype.decode(), MAX_BLOCK_MESSAGE_LENGTH + 1))

            self.log.info("A {} message of 32 MB is received and processed".format(msgtype.decode()))
            conn = node.add_p2p_connection(P2PInterface())
            with node.assert_debug_log(['ProcessMessages({}, {} bytes): Exception'.format(msgtype.decode(), MAX_BLOCK_MESSAGE_LENGTH)]):
                conn.send_raw_message(junk_message(conn, msgtype, MAX_BLOCK_MESSAGE_LENGTH))
                conn.sync_with_ping()
            assert_equal(node.getpeerinfo()[-1]['bytesrecv_per_msg'][msgtype.decode()], HEADER_SIZE + MAX_BLOCK_MESSAGE_LENGTH)
        node.disconnect_p2ps()

    def padded_block_message(self, conn, length):
        """A block message of the given length that carries a valid new block on the node's tip.

        The block is followed by zero bytes up to the given length, so that the message has the size of a
        block of that length: the node reads the block from the start of the payload and does not use the
        bytes after it."""
        node = self.nodes[0]
        tip = node.getblock(node.getbestblockhash())
        block = create_block(int(tip['hash'], 16), create_coinbase(tip['height'] + 1), tip['time'] + 1, version=0x20000000)
        block.solve()
        payload = block.serialize()
        return block, conn.build_message(msg_raw(b'block', payload + b'\x00' * (length - len(payload))))

    def test_slow_and_honest_peers(self):
        node = self.nodes[0]
        self.log.info("Four inbound peers start messages of 32 MB and send only their first part")
        slow_peers = []
        for msgtype in [b'block', b'cmpctblock', b'block', b'cmpctblock']:
            conn = node.add_p2p_connection(QuietPeer())
            peer_id = self.newest_peer_id()
            self.send_accepted(conn, peer_id, junk_message(conn, msgtype, MAX_BLOCK_MESSAGE_LENGTH)[:HEADER_SIZE + SLOW_PEER_PART])
            slow_peers.append((conn, msgtype))

        self.log.info("Meanwhile another inbound peer sends a valid block in a block message of 32 MB: it is received and connected")
        conn = node.add_p2p_connection(P2PInterface())
        block, message = self.padded_block_message(conn, MAX_BLOCK_MESSAGE_LENGTH)
        self.send_accepted(conn, self.newest_peer_id(), message)
        conn.sync_with_ping()
        assert_equal(node.getbestblockhash(), block.hash)

        self.log.info("The slow peers then finish their messages, which are received and processed")
        for conn, msgtype in slow_peers:
            message = junk_message(conn, msgtype, MAX_BLOCK_MESSAGE_LENGTH)
            with node.assert_debug_log(['ProcessMessages({}, {} bytes): Exception'.format(msgtype.decode(), MAX_BLOCK_MESSAGE_LENGTH)]):
                conn.send_raw_message(message[HEADER_SIZE + SLOW_PEER_PART:])
                conn.sync_with_ping()
        node.disconnect_p2ps()

    def connect_quiet_peer(self):
        """Connect a QuietPeer; returns the connection and the node's id for the peer."""
        conn = self.nodes[0].add_p2p_connection(QuietPeer())
        return conn, self.newest_peer_id()

    def connect_old_version_peer(self):
        """Connect an OldVersionPeer and wait until the node has completed the version handshake with it; returns the
        connection and the node's id for the peer."""
        conn = self.nodes[0].add_p2p_connection(OldVersionPeer(), wait_for_verack=False)
        conn.wait_for_verack()
        # The node pings a peer only once the handshake is complete (it does not answer this peer's pings)
        conn.wait_until(lambda: conn.message_count['ping'] > 0)
        return conn, self.newest_peer_id()

    def send_all_but_last_byte(self, msgtype, peer=None):
        """Let an inbound peer (connection and id; a new QuietPeer if none is given) send all of a message of 32 MB
        but its last byte."""
        conn, peer_id = peer or self.connect_quiet_peer()
        self.send_accepted(conn, peer_id, junk_message(conn, msgtype, MAX_BLOCK_MESSAGE_LENGTH)[:-1])
        return conn, peer_id, msgtype

    def check_total_reached(self):
        """With 4 bytes left before the total, check that a new inbound peer's message over 4 MB is received up to
        the total, and that its next byte disconnects it."""
        over_4mb = MAX_PROTOCOL_MESSAGE_LENGTH + 1
        conn = self.nodes[0].add_p2p_connection(QuietPeer())
        message = junk_message(conn, b'block', over_4mb)
        self.send_accepted(conn, self.newest_peer_id(), message[:HEADER_SIZE + 4])
        self.send_refused(conn, message[HEADER_SIZE + 4:HEADER_SIZE + 5],
                          'LARGE MESSAGES TOTAL (block, {} bytes, 4 received)'.format(over_4mb))

    def test_inbound_total(self):
        node = self.nodes[0]
        over_4mb = MAX_PROTOCOL_MESSAGE_LENGTH + 1

        self.log.info("Four inbound peers send all but the last byte of messages of 32 MB, 4 bytes short of the total of 128 MB")
        assert_equal(4 * MAX_BLOCK_MESSAGE_LENGTH, MAX_INBOUND_LARGE_MESSAGES_TOTAL)
        peers = [self.send_all_but_last_byte(msgtype) for msgtype in [b'cmpctblock', b'block', b'block', b'block']]

        self.log.info("A fifth inbound peer's message over 4 MB is received up to the total, and its next byte disconnects it")
        self.check_total_reached()

        self.log.info("Messages up to 4 MB are not counted")
        conn = node.add_p2p_connection(P2PInterface())
        with node.assert_debug_log(['ProcessMessages(block, {} bytes): Exception'.format(MAX_PROTOCOL_MESSAGE_LENGTH)]):
            conn.send_raw_message(junk_message(conn, b'block', MAX_PROTOCOL_MESSAGE_LENGTH))
            conn.sync_with_ping()

        self.log.info("Messages from outbound peers are not counted")
        conn = node.add_outbound_p2p_connection(P2PInterface(), p2p_idx=0)
        with node.assert_debug_log(['ProcessMessages(block, {} bytes): Exception'.format(over_4mb)], unexpected_msgs=['HEADER ERROR', 'LARGE MESSAGES TOTAL']):
            conn.send_raw_message(junk_message(conn, b'block', over_4mb))
            conn.sync_with_ping()

        self.log.info("Nor are messages from inbound peers with the noban permission, even of 32 MB")
        conn = node.add_p2p_connection(P2PInterface(), dstport=self.noban_port)
        noban_peer_id = self.newest_peer_id()
        assert 'noban' in [peer for peer in node.getpeerinfo() if peer['id'] == noban_peer_id][0]['permissions']
        message = junk_message(conn, b'block', MAX_BLOCK_MESSAGE_LENGTH)
        with node.assert_debug_log(['ProcessMessages(block, {} bytes): Exception'.format(MAX_BLOCK_MESSAGE_LENGTH)]):
            self.send_accepted(conn, noban_peer_id, message)
            conn.sync_with_ping()

        self.log.info("A completed message stops counting")
        conn, peer_id, msgtype = peers.pop(0)
        with node.assert_debug_log(['ProcessMessages({}, {} bytes): Exception'.format(msgtype.decode(), MAX_BLOCK_MESSAGE_LENGTH)]):
            conn.send_raw_message(junk_message(conn, msgtype, MAX_BLOCK_MESSAGE_LENGTH)[-1:])
            conn.sync_with_ping()
        peers.append(self.send_all_but_last_byte(b'block'))
        self.check_total_reached()

        self.log.info("The message of a peer that disconnects stops counting")
        conn, peer_id, _ = peers.pop(0)
        with node.assert_debug_log(['Cleared nodestate for peer={}'.format(peer_id)]):
            conn.peer_disconnect()
        peers.append(self.send_all_but_last_byte(b'block'))
        self.check_total_reached()
        node.disconnect_p2ps()


    def test_unfinished_message_timeout(self):
        node = self.nodes[0]
        self.log.info("Restart the node with -peertimeout=3, so that its timeouts apply to a connection after 3 seconds")
        self.restart_node(0, extra_args=['-peertimeout=3'])
        mock_time = int(time.time())
        node.setmocktime(mock_time)

        self.log.info("Two inbound peers of the current version and two of version 60000 each send all but the last "
                      "byte of a message of 32 MB, 4 bytes short of the total")
        connects = [self.connect_quiet_peer, self.connect_old_version_peer] * 2
        holders = [self.send_all_but_last_byte(b'block', connect()) for connect in connects]
        assert_equal(sorted(peer['version'] for peer in node.getpeerinfo())[:2], [BIP0031_VERSION] * 2)

        self.log.info("They stay connected while their messages have been unfinished for 20 minutes (TIMEOUT_INTERVAL)")
        node.setmocktime(mock_time + TIMEOUT_INTERVAL)
        time.sleep(4)  # longer than -peertimeout
        # A ping and its answer take at least one pass of the node's socket thread, which checks the timeouts of all peers
        node.add_p2p_connection(P2PInterface()).sync_with_ping()
        for _, peer_id, _ in holders:
            assert self.peer_bytesrecv(peer_id) is not None, "peer={} disconnected".format(peer_id)

        self.log.info("Once that time has passed, all four are disconnected, and their bytes stop counting")
        # The two peers of the current version do not answer the node's ping, so the ping timeout is due for them at
        # the same moment; only the time limit ends the messages of the two older peers, which get no such ping
        expected = ['large message unfinished for {}s, disconnecting peer={}'.format(TIMEOUT_INTERVAL + 1, peer_id)
                    for conn, peer_id, _ in holders if isinstance(conn, OldVersionPeer)]
        expected += ['Cleared nodestate for peer={}'.format(peer_id) for _, peer_id, _ in holders]
        with node.assert_debug_log(expected):
            node.setmocktime(mock_time + TIMEOUT_INTERVAL + 1)
            for conn, _, _ in holders:
                conn.wait_for_disconnect()
        conn = node.add_p2p_connection(P2PInterface())
        with node.assert_debug_log(['ProcessMessages(block, {} bytes): Exception'.format(MAX_BLOCK_MESSAGE_LENGTH)], unexpected_msgs=['LARGE MESSAGES TOTAL']):
            conn.send_raw_message(junk_message(conn, b'block', MAX_BLOCK_MESSAGE_LENGTH))
            conn.sync_with_ping()
        node.disconnect_p2ps()

    def test_timeout_counts_from_the_message(self):
        node = self.nodes[0]
        self.log.info("Restart the node, again with -peertimeout=3")
        self.restart_node(0, extra_args=['-peertimeout=3'])
        mock_time = int(time.time())
        node.setmocktime(mock_time)

        self.log.info("An inbound peer of the current version answers the node's first ping")
        conn = node.add_p2p_connection(AnsweringPeer())
        peer_id = self.newest_peer_id()
        conn.wait_until(lambda: conn.message_count['ping'] >= 1)
        conn.sync_with_ping()

        self.log.info("A minute later it sends all but the last byte of a message of 32 MB and stops answering pings")
        start = mock_time + 60
        node.setmocktime(start)
        conn.answer_pings = False
        self.send_accepted(conn, peer_id, junk_message(conn, b'block', MAX_BLOCK_MESSAGE_LENGTH)[:-1])
        # The node's second ping follows the first after more than PING_INTERVAL (2 minutes) and stays unanswered:
        # its ping timeout would end the message 65 seconds after the time limit does
        node.setmocktime(mock_time + 125)
        conn.wait_until(lambda: conn.message_count['ping'] >= 2)
        time.sleep(4)  # longer than -peertimeout

        self.log.info("It stays connected while its message has been unfinished for 20 minutes (TIMEOUT_INTERVAL)")
        node.setmocktime(start + TIMEOUT_INTERVAL)
        node.add_p2p_connection(P2PInterface()).sync_with_ping()
        assert self.peer_bytesrecv(peer_id) is not None, "peer={} disconnected".format(peer_id)

        self.log.info("One second later the time limit disconnects it, before the timeout of the unanswered ping")
        expected = ['large message unfinished for {}s, disconnecting peer={}'.format(TIMEOUT_INTERVAL + 1, peer_id)]
        with node.assert_debug_log(expected, unexpected_msgs=['ping timeout']):
            node.setmocktime(start + TIMEOUT_INTERVAL + 1)
            conn.wait_for_disconnect()
        node.disconnect_p2ps()


if __name__ == '__main__':
    LargeMessagesTest().main()
