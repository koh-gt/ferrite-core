#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that an MWEB coin counts once when the wallet learns the transaction that created a coin found in a block.

A wallet that finds one of its MWEB coins in a block without the transaction that created it (a block holds an
MWEB transaction only as part of its MWEB data) keeps an entry for the coin alone, under the coin's output ID. When
it later learns that transaction, for example from its node's memory pool after a reorganisation, the transaction
takes the place of that entry once it is confirmed. Before, the wallet kept both and counted the coin twice, also
after a rescan and a restart, and a send could then fail.

Two cases: a payment from another wallet, and a payment of a wallet to itself that a copy of the wallet (one seed)
finds. In each, node 1 finds the coin in a block of node 0, disconnects that block, learns the transaction through
its memory pool and mines it again. In the second case the copy also pays from the coin before the transaction is
mined again: its balances then count the coins that it lists as unspent, and not the spent coin. The coins are then
spent, and the test ends with a reorganisation out and back, a rescan, a restart and a reload, after which nothing
has changed.
"""

from decimal import Decimal

from test_framework.test_framework import BitcoinTestFramework
from test_framework.fec_util import setup_mweb_chain
from test_framework.util import assert_equal, assert_raises_rpc_error
from test_framework.wallet_util import get_generate_key


class MWEBWalletReceiptReplacedTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 2
        self.extra_args = [['-keypool=100'], ['-keypool=100']]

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
        """What must not change through a rescan, a restart, a reorganisation and a reload."""
        unspent = sorted((coin['amount'], coin['confirmations'], coin['address']) for coin in wallet.listunspent(minconf=0))
        entries = sorted((entry['txid'], entry.get('category', ''), str(entry.get('amount', '')),
                          entry.get('confirmations'))
                         for entry in wallet.listwallettransactions())
        return {'balances': wallet.getbalances()['mine'], 'unspent': unspent, 'entries': entries}

    def receipts(self, wallet):
        """The ids of the wallet's entries for coins found in a block without their transaction."""
        return sorted({entry['txid'] for entry in wallet.listwallettransactions()
                       if 'received' in entry.get('partial_mweb', {})})

    def log_values(self, wallet, step):
        balances = wallet.getbalances()['mine']
        self.log.info("  %s: getbalance %s, trusted %s, untrusted_pending %s, listunspent %s, txcount %s" % (
            step, wallet.getbalance(), balances['trusted'], balances['untrusted_pending'],
            [str(coin['amount']) for coin in wallet.listunspent(minconf=0)], wallet.getwalletinfo()['txcount']))

    def found_then_learned(self, sender, wallet, address, amount, payment_to=None):
        """The sender pays amount to address while node 1 is apart, and node 1 finds the coin in node 0's block.
        Node 1 disconnects that block, learns the transaction through its memory pool and mines it again; node 0
        then takes node 1's chain. With payment_to, the wallet pays 0.5 to it before the transaction is mined again.
        Returns the transaction's id."""
        node0, node1 = self.nodes
        # A coin that the wallet found earlier, such as the coin that the sender spends, keeps its entry.
        earlier = self.receipts(wallet)
        self.disconnect_nodes(0, 1)
        txid = sender.sendtoaddress(address, amount)
        block = node0.generate(1)[0]
        self.connect_nodes(0, 1)
        self.sync_blocks()
        node1.syncwithvalidationinterfacequeue()
        receipts = sorted(set(self.receipts(wallet)) - set(earlier))
        assert len(receipts) > 0
        trusted = wallet.getbalances()['mine']['trusted']
        unspent = sorted(coin['amount'] for coin in wallet.listunspent(minconf=0))
        self.log_values(wallet, "coin found in a block")

        self.disconnect_nodes(0, 1)
        node1.invalidateblock(block)
        if txid not in node1.getrawmempool():
            node1.sendrawtransaction(sender.gettransaction(txid)['hex'])
        node1.syncwithvalidationinterfacequeue()
        self.log_values(wallet, "block disconnected, transaction in the memory pool")
        # The entry for the coin stays until the transaction is confirmed. It is not in the memory pool, so it counts
        # nowhere: the coin counts once, through the transaction, which is also the only one of the two that the
        # wallet's list of transactions (the GUI's list) shows the coin in.
        for receipt in receipts:
            assert_equal(wallet.gettransaction(receipt)['confirmations'], 0)
        assert_equal(sorted(set(self.receipts(wallet)) - set(earlier)), [])
        assert_equal(sorted(coin['amount'] for coin in wallet.listunspent(minconf=0)), unspent)
        payment = None
        if payment_to is not None:
            # The transaction counts each coin that it creates while it is in the memory pool. A payment from such a
            # coin takes it out of the balances at once. Until the transaction is confirmed, the payment's change can
            # count as untrusted pending; once both are mined, the coins listed now are the trusted balance.
            payment = wallet.sendtoaddress(payment_to, Decimal('0.5'))
            node1.syncwithvalidationinterfacequeue()
            self.log_values(wallet, "after a payment from the coin")
            balances = wallet.getbalances()['mine']
            trusted = sum(coin['amount'] for coin in wallet.listunspent(minconf=0))
            assert_equal(balances['trusted'] + balances['untrusted_pending'], trusted)
        node1.generate(2)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        node1.syncwithvalidationinterfacequeue()
        self.log_values(wallet, "transaction mined again")

        assert_equal(wallet.gettransaction(txid)['confirmations'], 2)
        if payment is not None:
            assert_equal(wallet.gettransaction(payment)['confirmations'], 2)
        assert_equal(wallet.getbalances()['mine']['trusted'], trusted)
        for receipt in receipts:
            assert_raises_rpc_error(-5, "Invalid or non-wallet transaction id", wallet.gettransaction, receipt)
        assert_equal(self.receipts(wallet), earlier)
        return txid

    def run_test(self):
        node0, node1 = self.nodes
        setup_mweb_chain(node0)
        self.sync_all()
        funder = node0.get_wallet_rpc(self.default_wallet_name)

        self.log.info("A payment found in a block, then learned through the memory pool")
        # The sender holds MWEB coins only, so that its payment is an MWEB transaction, which a block holds only as
        # part of its MWEB data. The transaction of a peg-in is in the block itself.
        node0.createwallet(wallet_name='sender', descriptors=False)
        sender = node0.get_wallet_rpc('sender')
        funder.sendtoaddress(sender.getnewaddress(address_type='mweb'), 5)
        node0.generate(1)
        node1.createwallet(wallet_name='payee', descriptors=False)
        payee = node1.get_wallet_rpc('payee')
        self.sync_blocks()
        self.found_then_learned(sender, payee, payee.getnewaddress(address_type='mweb'), 1)
        assert_equal(payee.getbalance(), 1)
        assert_equal([coin['amount'] for coin in payee.listunspent()], [1])
        assert_raises_rpc_error(-6, "Insufficient funds", payee.sendtoaddress, funder.getnewaddress(address_type='mweb'), Decimal('1.5'))

        self.log.info("A payment of a wallet to itself, found by a copy of the wallet")
        seed = get_generate_key()
        original = self.seeded_wallet(node0, 'original', seed)
        copy = self.seeded_wallet(node1, 'copy', seed)
        funder.sendtoaddress(original.getnewaddress(address_type='mweb'), 2)
        node0.generate(1)
        self.sync_blocks()
        copy.rescanblockchain()
        self.found_then_learned(original, copy, original.getnewaddress(address_type='mweb'), 1,
                                payment_to=funder.getnewaddress(address_type='mweb'))
        assert_equal(copy.getbalances()['mine'], original.getbalances()['mine'])
        assert_equal(copy.getbalance(), original.getbalance())

        self.log.info("The coins are spent; the spends are mined")
        payee.sendtoaddress(funder.getnewaddress(address_type='mweb'), Decimal('0.5'))
        copy.sendtoaddress(funder.getnewaddress(address_type='mweb'), Decimal('0.5'))
        node1.generate(1)
        self.sync_blocks()
        node1.syncwithvalidationinterfacequeue()
        assert_equal(len(payee.listunspent()), 1)
        node0.syncwithvalidationinterfacequeue()
        assert_equal(copy.getbalances()['mine'], original.getbalances()['mine'])

        self.log.info("A reorganisation out and back, a rescan, a restart and a reload change nothing")
        names = ('payee', 'copy')
        views = {name: self.view(node1.get_wallet_rpc(name)) for name in names}

        def check():
            node1.syncwithvalidationinterfacequeue()
            for name in names:
                assert_equal(self.view(node1.get_wallet_rpc(name)), views[name])

        tip = node1.getbestblockhash()
        node1.invalidateblock(tip)
        node1.reconsiderblock(tip)
        check()
        for name in names:
            node1.get_wallet_rpc(name).rescanblockchain()
        check()
        self.restart_node(1)
        for name in names:
            node1.loadwallet(name)
        check()
        for name in names:
            node1.unloadwallet(name)
            node1.loadwallet(name)
        check()


if __name__ == '__main__':
    MWEBWalletReceiptReplacedTest().main()
