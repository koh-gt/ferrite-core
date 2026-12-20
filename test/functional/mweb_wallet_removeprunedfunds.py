#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that removeprunedfunds leaves nothing of a removed MWEB transaction that a later send trips over.

The wallet finds the entry that holds an MWEB coin through the origin of the coin's output: the first entry that
listed it. removeprunedfunds left a removed entry as the origin of its MWEB outputs and kernels. A rescan then lists
such a coin under a new entry, but the origin still named the removed one, and the next send of the coin stopped the
node. Now the removed entry's origins are erased and another entry that lists the output becomes its origin: the
payment is made and confirmed, and the balance is the coin less the payment and the fee.

A wallet that found a coin in a block and then learned the transaction that created it listed the coin under two
entries, and removing the one that was the origin had the same effect. The transaction now takes the place of the
entry for the coin alone (see mweb_wallet_receipt_replaced.py): removeprunedfunds finds no such entry, and the
payment is made.
"""

from decimal import Decimal

from test_framework.test_framework import BitcoinTestFramework
from test_framework.fec_util import setup_mweb_chain
from test_framework.util import assert_equal, assert_raises_rpc_error

PAYMENT = Decimal('0.4')


class MWEBWalletRemovePrunedFundsTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 3
        self.extra_args = [['-keypool=100']] * self.num_nodes

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def new_wallet(self, node, name):
        node.createwallet(wallet_name=name, descriptors=False)
        return node.get_wallet_rpc(name)

    def check_payment(self, node, wallet):
        """The wallet pays from its coins, the payment confirms, and the balance falls by the payment and its fee."""
        before = wallet.getbalance()
        txid = wallet.sendtoaddress(self.funder.getnewaddress(address_type='mweb'), PAYMENT)
        self.wait_until(lambda: txid in self.nodes[0].getrawmempool())
        self.nodes[0].generate(1)
        self.sync_blocks()
        node.syncwithvalidationinterfacequeue()
        payment = wallet.gettransaction(txid)
        assert_equal(payment['confirmations'], 1)
        assert_equal(payment['amount'], -PAYMENT)
        assert_equal(wallet.getbalance(), before - PAYMENT + payment['fee'])

    def run_test(self):
        node = self.nodes[0]
        setup_mweb_chain(node)
        self.sync_all()
        self.funder = node.get_wallet_rpc(self.default_wallet_name)

        self.log.info("The transaction that paid an MWEB coin to the wallet is removed, and a rescan finds the coin")
        wallet = self.new_wallet(node, 'received')
        received = self.funder.sendtoaddress(wallet.getnewaddress(address_type='mweb'), 1)
        node.generate(1)
        node.syncwithvalidationinterfacequeue()
        assert received in [entry['txid'] for entry in wallet.listwallettransactions()]
        wallet.removeprunedfunds(received)
        assert_equal(wallet.getbalance(), 0)
        wallet.rescanblockchain()
        assert_equal(wallet.getbalance(), 1)
        self.check_payment(node, wallet)

        self.log.info("The wallet's own payment is removed, and a rescan finds its MWEB change")
        wallet = self.new_wallet(node, 'sent')
        self.funder.sendtoaddress(wallet.getnewaddress(address_type='mweb'), 1)
        node.generate(1)
        sent = wallet.sendtoaddress(self.funder.getnewaddress(address_type='mweb'), Decimal('0.3'))
        node.generate(1)
        node.syncwithvalidationinterfacequeue()
        change = wallet.getbalance()
        wallet.removeprunedfunds(sent)
        wallet.rescanblockchain()
        assert_equal(wallet.getbalance(), change)
        self.check_payment(node, wallet)

        self.log.info("A wallet finds a coin in a block and then learns its transaction: one entry lists the coin")
        # The wallet's node sees the payment first in a block, and the wallet adds an entry for the coin alone. A
        # longer chain without that block follows, the sender sends the payment again, and the wallet now adds the
        # whole transaction, which is mined again.
        wallet_node, other = self.nodes[1], self.nodes[2]
        wallet = self.new_wallet(wallet_node, 'listed_twice')
        self.disconnect_nodes(0, 1)
        self.disconnect_nodes(0, 2)
        self.disconnect_nodes(1, 2)
        payment = self.funder.sendtoaddress(wallet.getnewaddress(address_type='mweb'), 1)
        node.generate(1)
        self.connect_nodes(0, 1)
        self.sync_blocks([node, wallet_node])
        wallet_node.syncwithvalidationinterfacequeue()
        coin_entries = [entry['txid'] for entry in wallet.listwallettransactions() if 'partial_mweb' in entry]
        assert_equal(len(coin_entries), 1)
        other.generate(2)
        self.connect_nodes(0, 2)
        self.connect_nodes(1, 2)
        self.sync_blocks()
        wallet_node.sendrawtransaction(self.funder.gettransaction(payment)['hex'])
        self.sync_mempools()
        wallet_node.syncwithvalidationinterfacequeue()
        node.generate(1)
        self.sync_blocks()
        wallet_node.syncwithvalidationinterfacequeue()
        assert payment in [entry['txid'] for entry in wallet.listwallettransactions()]
        assert_raises_rpc_error(-8, "Transaction does not exist in wallet.", wallet.removeprunedfunds, coin_entries[0])
        assert_equal(wallet.getbalance(), 1)
        self.check_payment(wallet_node, wallet)


if __name__ == '__main__':
    MWEBWalletRemovePrunedFundsTest().main()
