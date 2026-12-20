#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test wallet transactions that spend one output twice, for a transparent and an MWEB output.

A wallet can hold two transactions that spend the same output: one that it abandoned and one that it sent after
it, or a payment and its replacement. When the transaction that created the output is marked as conflicted with a
block, or is abandoned, both of them are its descendants and are marked too. Before, the wallet followed only the
first of them and left the other one unconfirmed, or not abandoned, with its inputs counted as spent.

An abandoned spend and a mined spend of one coin keep their state through a rescan, a restart and a
reorganisation. The test ends with a rescan and a reload of every wallet, after which nothing has changed.
"""

from decimal import Decimal
import time

from test_framework.test_framework import BitcoinTestFramework
from test_framework.fec_util import setup_mweb_chain
from test_framework.util import assert_equal
from test_framework.wallet_util import get_generate_key

# The address type of each kind of output that the test spends twice.
KINDS = {'transparent': 'bech32', 'mweb': 'mweb'}
# More than the default -mempoolexpiry (336 hours).
EXPIRY_HOURS = 400


class MWEBWalletTwoSpendsTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 2
        # Node 1's wallets make transactions that no node sees unless the test sends them.
        self.extra_args = [['-keypool=100'], ['-keypool=100', '-walletbroadcast=0']]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def seeded_wallet(self, node, name, seed):
        """A legacy wallet with the given HD seed, loaded once more to load its MWEB keys."""
        node.createwallet(wallet_name=name, descriptors=False, blank=True)
        wallet = node.get_wallet_rpc(name)
        wallet.sethdseed(True, seed.privkey)
        wallet.unloadwallet()
        node.loadwallet(name)
        return node.get_wallet_rpc(name)

    def view(self, wallet):
        """What a rescan, a restart, a reorganisation and a reload must leave as it is: balances, coins, and every
        entry with its confirmations."""
        unspent = sorted((coin['amount'], coin['confirmations'], coin['address']) for coin in wallet.listunspent(minconf=0))
        entries = sorted((entry['txid'], entry.get('category', ''), str(entry.get('amount', '')),
                          entry.get('confirmations'), entry.get('abandoned', False))
                         for entry in wallet.listwallettransactions())
        return {'balances': wallet.getbalances()['mine'], 'unspent': unspent, 'entries': entries}

    def abandoned(self, wallet, txid):
        return any(entry.get('abandoned', False) for entry in wallet.listtransactions(count=1000) if entry['txid'] == txid)

    def fund(self, wallet, kind):
        """Pay one coin of 1 of the given kind to the wallet, in a block; returns the block's hash."""
        self.funder.sendtoaddress(wallet.getnewaddress(address_type=KINDS[kind]), 1)
        block = self.nodes[0].generate(1)[0]
        self.sync_blocks()
        self.nodes[1].syncwithvalidationinterfacequeue()
        return block

    def parent_and_two_children(self, wallet, kind):
        """The wallet on node 1 pays its whole balance to itself (the parent, with one output), spends that output,
        abandons that spend and spends the output again (the two children). Returns the parent and the children."""
        node = self.nodes[1]
        address = wallet.getnewaddress(address_type=KINDS[kind])
        parent = wallet.sendtoaddress(address=address, amount=wallet.getbalance(), subtractfeefromamount=True)
        payee = self.funder.getnewaddress(address_type=KINDS[kind])
        children = []
        for amount in (Decimal('0.5'), Decimal('0.4')):
            if kind == 'mweb':
                # The wallet spends an unconfirmed MWEB output only where its transaction is in the memory pool.
                if parent not in node.getrawmempool():
                    node.sendrawtransaction(wallet.gettransaction(parent)['hex'])
                    node.syncwithvalidationinterfacequeue()
                children.append(wallet.sendtoaddress(payee, amount))
            else:
                # A transparent output is spent by name, so the parent need not reach a memory pool.
                decoded = wallet.gettransaction(txid=parent, verbose=True)['decoded']
                vout = [out['n'] for out in decoded['vout'] if address in out['scriptPubKey'].get('addresses', [])]
                assert_equal(len(vout), 1)
                inputs = [{'txid': parent, 'vout': vout[0]}]
                children.append(wallet.send(outputs={payee: amount}, options={'inputs': inputs, 'add_inputs': False})['txid'])
            if len(children) == 1:
                wallet.abandontransaction(children[0])
        return parent, children

    def conflicted_by_block(self, kind):
        """A copy of a wallet makes the parent and its children; the original spends the parent's input in a block.
        The parent and both children are marked conflicted with that block."""
        node, copy_node = self.nodes
        seed = get_generate_key()
        original = self.seeded_wallet(node, kind + '_original', seed)
        self.fund(original, kind)
        copy = self.seeded_wallet(copy_node, kind + '_copy', seed)
        copy.rescanblockchain()
        # The copy's transactions stay on node 1, which is apart while node 0 mines the original's spend.
        self.disconnect_nodes(0, 1)
        parent, children = self.parent_and_two_children(copy, kind)
        original.sendtoaddress(self.funder.getnewaddress(address_type=KINDS[kind]), Decimal('0.3'))
        node.generate(1)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        copy_node.syncwithvalidationinterfacequeue()
        for txid in [parent] + children:
            assert_equal(copy.gettransaction(txid)['confirmations'], -1)
        assert_equal(copy.getbalances()['mine'], original.getbalances()['mine'])

    def abandoned_parent(self, kind):
        """A wallet makes the parent and its children and abandons the parent: both children are abandoned too."""
        node, wallet_node = self.nodes
        name = kind + '_abandoned'
        wallet_node.createwallet(wallet_name=name, descriptors=False)
        wallet = wallet_node.get_wallet_rpc(name)
        self.fund(wallet, kind)
        self.disconnect_nodes(0, 1)
        parent, children = self.parent_and_two_children(wallet, kind)
        if kind == 'mweb':
            # To be abandoned, the parent leaves node 1's memory pool. It expires there: node 1's clock is set past
            # the expiry, and the next transaction that the node accepts removes it. That transaction is the
            # funder's, made known to node 0 too, so that the funder does not spend its coins again.
            raw = self.funder.fundrawtransaction(self.funder.createrawtransaction([], {self.funder.getnewaddress(): 1}))
            signed = self.funder.signrawtransactionwithwallet(raw['hex'])['hex']
            node.sendrawtransaction(signed)
            wallet_node.setmocktime(int(time.time()) + EXPIRY_HOURS * 3600)
            wallet_node.sendrawtransaction(signed)
            wallet_node.setmocktime(0)
            wallet_node.syncwithvalidationinterfacequeue()
            assert parent not in wallet_node.getrawmempool()
        wallet.abandontransaction(parent)
        for txid in [parent] + children:
            assert_equal(wallet.gettransaction(txid)['confirmations'], 0)
            assert self.abandoned(wallet, txid)
        assert_equal(wallet.getbalances()['mine']['trusted'], 1)
        self.connect_nodes(0, 1)
        self.sync_blocks()

    def abandoned_and_mined(self, kind):
        """A wallet abandons a spend of its coin and spends the coin again; the second spend is mined.
        Returns the wallet's name and the block."""
        node, wallet_node = self.nodes
        name = kind + '_two_spends'
        wallet_node.createwallet(wallet_name=name, descriptors=False)
        wallet = wallet_node.get_wallet_rpc(name)
        self.fund(wallet, kind)
        payee = self.funder.getnewaddress(address_type=KINDS[kind])
        abandoned = wallet.sendtoaddress(payee, Decimal('0.5'))
        wallet.abandontransaction(abandoned)
        mined = wallet.sendtoaddress(payee, Decimal('0.4'))
        node.sendrawtransaction(wallet.gettransaction(mined)['hex'])
        block = node.generate(1)[0]
        self.sync_blocks()
        wallet_node.syncwithvalidationinterfacequeue()
        assert_equal(wallet.gettransaction(mined)['confirmations'], 1)
        assert_equal(wallet.gettransaction(abandoned)['confirmations'], -1)
        return name, block

    def run_test(self):
        node, wallet_node = self.nodes
        setup_mweb_chain(node)
        self.sync_all()
        self.funder = node.get_wallet_rpc(self.default_wallet_name)

        for kind in KINDS:
            self.log.info("A block conflicts with a parent: both its children are conflicted (%s output)" % kind)
            self.conflicted_by_block(kind)
            self.log.info("A parent is abandoned: both its children are abandoned (%s output)" % kind)
            self.abandoned_parent(kind)

        self.log.info("An abandoned spend and a mined spend of one coin, through a rescan, a restart and a reorganisation")
        spends = [self.abandoned_and_mined(kind) for kind in KINDS]
        views = {name: self.view(wallet_node.get_wallet_rpc(name)) for name, _ in spends}

        def check():
            for name, view in views.items():
                assert_equal(self.view(wallet_node.get_wallet_rpc(name)), view)

        for name in views:
            wallet_node.get_wallet_rpc(name).rescanblockchain()
        check()
        loaded = wallet_node.listwallets()
        self.restart_node(1, extra_args=['-keypool=100', '-walletbroadcast=0'])
        self.connect_nodes(0, 1)
        for name in loaded:
            if name not in wallet_node.listwallets():
                wallet_node.loadwallet(name)
        check()
        self.disconnect_nodes(0, 1)
        wallet_node.invalidateblock(spends[0][1])
        wallet_node.reconsiderblock(spends[0][1])
        self.connect_nodes(0, 1)
        self.sync_blocks()
        wallet_node.syncwithvalidationinterfacequeue()
        check()

        self.log.info("A rescan and a reload of every wallet change nothing")
        for each_node in self.nodes:
            for name in each_node.listwallets():
                before = self.view(each_node.get_wallet_rpc(name))
                each_node.get_wallet_rpc(name).rescanblockchain()
                each_node.unloadwallet(name)
                each_node.loadwallet(name)
                assert_equal(self.view(each_node.get_wallet_rpc(name)), before)


if __name__ == '__main__':
    MWEBWalletTwoSpendsTest().main()
