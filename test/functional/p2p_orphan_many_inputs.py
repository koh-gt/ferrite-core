#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that an orphan transaction with many inputs is kept until its parent arrives.

A transaction that spends hundreds or thousands of outputs of one parent
takes some hundred kilobytes in memory. Sent before its parent, it is kept as
an orphan, and enters the mempool with the parent if the mempool's limits on
packages allow.
"""
from decimal import Decimal

from test_framework.messages import (
    COIN,
    COutPoint,
    CTransaction,
    CTxIn,
    CTxInWitness,
    CTxOut,
    msg_tx,
)
from test_framework.p2p import P2PInterface
from test_framework.script import CScript, OP_TRUE
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_greater_than, hex_str_to_bytes
from test_framework.wallet import MiniWallet


class OrphanManyInputsTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.setup_clean_chain = True

    def parent_and_child(self, num_inputs):
        """A parent with num_inputs outputs, and a child that spends all of them."""
        utxo = self.wallet.get_utxo()
        parent = CTransaction()
        parent.vin = [CTxIn(COutPoint(int(utxo['txid'], 16), utxo['vout']))]
        parent.wit.vtxinwit = [CTxInWitness()]
        parent.wit.vtxinwit[0].scriptWitness.stack = [CScript([OP_TRUE])]
        each = int((utxo['value'] - Decimal("0.01")) * COIN) // num_inputs
        parent.vout = [CTxOut(each, self.script_pubkey) for _ in range(num_inputs)]
        parent.rehash()

        child = CTransaction()
        child.vin = [CTxIn(COutPoint(parent.sha256, i)) for i in range(num_inputs)]
        child.wit.vtxinwit = [CTxInWitness() for _ in range(num_inputs)]
        for wit in child.wit.vtxinwit:
            wit.scriptWitness.stack = [CScript([OP_TRUE])]
        child.vout = [CTxOut(each * num_inputs - 1000000, self.script_pubkey)]
        child.rehash()
        weight = len(child.serialize_without_witness()) * 3 + len(child.serialize())
        self.log.info("Child with %d inputs, weight %d" % (num_inputs, weight))
        return parent, child

    def run_test(self):
        node = self.nodes[0]
        self.wallet = MiniWallet(node)
        self.wallet.generate(2)
        node.generate(100)
        self.script_pubkey = hex_str_to_bytes(node.validateaddress(self.wallet._address)['scriptPubKey'])
        peer = node.add_p2p_connection(P2PInterface())

        self.log.info("An orphan of 2000 inputs, close to the most weight a standard transaction has, is kept")
        _, child = self.parent_and_child(2000)
        assert_greater_than(len(child.serialize_without_witness()) * 3 + len(child.serialize()), 300000)
        with node.assert_debug_log(["stored orphan tx %s" % child.hash], unexpected_msgs=["ignoring orphan tx"]):
            peer.send_and_ping(msg_tx(child))
        assert child.hash not in node.getrawmempool()

        self.log.info("An orphan of 600 inputs is kept, and enters the mempool with its parent")
        parent, child = self.parent_and_child(600)
        with node.assert_debug_log(["stored orphan tx %s" % child.hash], unexpected_msgs=["ignoring orphan tx"]):
            peer.send_and_ping(msg_tx(child))
        assert child.hash not in node.getrawmempool()
        peer.send_and_ping(msg_tx(parent))
        self.wait_until(lambda: child.hash in node.getrawmempool())
        assert_equal(sorted(node.getrawmempool()), sorted([parent.hash, child.hash]))


if __name__ == '__main__':
    OrphanManyInputsTest().main()
