#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that a rescan confirms only the MWEB spends that a block holds.

A block that spends one of the wallet's MWEB coins holds either a transaction of the wallet, which the rescan finds
by its kernel, or a transaction that the wallet does not have, whose spend the wallet records in an entry of its
own. A transaction of the wallet that spends the same coin but was never mined, kept or abandoned, conflicts with
that block. The rescan marked such a transaction as confirmed in that block instead: the wallet then showed its
change, which does not exist, and counted its other inputs as spent. Now the rescan records the spend and marks the
transaction conflicted, as for a transparent coin, and the wallet shows the balances and coins of a copy that never
made it, also after a restart and a second rescan. A transaction that the block holds stays confirmed.

Three copies of a wallet, restored from its seed on a node that does not broadcast their transactions, each spend two
coins that the original holds as well; the original then spends one of them in a block. One copy keeps its
transaction, one abandons it, and one abandons it and sends again, so that two of its transactions spend the coins.

A transaction of a wallet that was abandoned and is mined all the same, unseen by the wallet's node, stays confirmed
through a rescan, although the wallet recorded the block's spend of its coin before it found the transaction.
"""

from decimal import Decimal

from test_framework.test_framework import BitcoinTestFramework
from test_framework.fec_util import setup_mweb_chain
from test_framework.util import assert_equal
from test_framework.wallet_util import get_generate_key

COPIES = ('kept', 'abandoned', 'retried')


class MWEBWalletRescanConflictTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 2
        # The copies on node 1 make transactions that no node ever sees, as a transaction that nodes refused.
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

    def state(self, wallet):
        """Balances and unspent coins."""
        unspent = sorted((coin['amount'], coin['confirmations'], coin['address']) for coin in wallet.listunspent(minconf=0))
        return {
            'balance': wallet.getbalance(),
            'balances': wallet.getbalances()['mine'],
            'unspent': unspent,
        }

    def spend_records(self, wallet):
        """The wallet's entries for spends of its MWEB coins by transactions that it does not have."""
        return [entry['txid'] for entry in wallet.listwallettransactions() if 'spent' in entry.get('partial_mweb', {})]

    def check_copies(self, copies):
        """Every copy shows the balances and coins of the original, and each of its transactions conflicts with the
        spend that the block holds, which the copy keeps in an entry of its own, and with its other transactions."""
        expected = self.state(self.original)
        assert len(expected['unspent']) > 0
        for name, wallet in copies.items():
            assert_equal(self.state(wallet), expected)
            spends = self.spend_records(wallet)
            assert_equal(len(spends), 1)
            assert_equal(wallet.gettransaction(spends[0])['confirmations'], 1)
            for txid in self.stuck[name]:
                stuck = wallet.gettransaction(txid)
                assert_equal(stuck['confirmations'], -1)
                others = [other for other in self.stuck[name] if other != txid]
                assert_equal(sorted(stuck['walletconflicts']), sorted(spends + others))

    def abandoned_and_mined(self):
        """A wallet abandons a transaction, and the transaction is mined all the same while the wallet's node does not
        have it. The wallet records the block's spend of the coin first and then finds the transaction by its kernel:
        the record conflicts with the transaction. A rescan keeps the transaction confirmed, not the record."""
        node, copy_node = self.nodes
        funder = node.get_wallet_rpc(self.default_wallet_name)
        copy_node.createwallet(wallet_name='mined_unseen', descriptors=False)
        wallet = copy_node.get_wallet_rpc('mined_unseen')
        funder.sendtoaddress(wallet.getnewaddress(address_type='mweb'), 1)
        node.generate(1)
        self.sync_all()
        txid = wallet.sendtoaddress(funder.getnewaddress(address_type='mweb'), Decimal('0.5'))
        wallet.abandontransaction(txid)
        self.disconnect_nodes(0, 1)
        node.sendrawtransaction(wallet.gettransaction(txid)['hex'])
        node.generate(1)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        copy_node.syncwithvalidationinterfacequeue()
        records = self.spend_records(wallet)
        assert_equal(len(records), 1)
        assert_equal(wallet.gettransaction(records[0])['confirmations'], -1)
        assert_equal(wallet.gettransaction(txid)['confirmations'], 1)
        mined = self.state(wallet)
        wallet.rescanblockchain()
        assert_equal(wallet.gettransaction(txid)['confirmations'], 1)
        assert_equal(self.state(wallet), mined)

    def run_test(self):
        node, copy_node = self.nodes
        setup_mweb_chain(node)
        self.sync_all()
        funder = node.get_wallet_rpc(self.default_wallet_name)
        seed = get_generate_key()

        self.log.info("A rescan keeps a transaction confirmed that was abandoned and is mined all the same")
        self.abandoned_and_mined()

        self.log.info("The original wallet receives two MWEB coins, and three copies of it find them in a rescan")
        self.original = self.seeded_wallet(node, 'original', seed)
        funder.sendtoaddress(self.original.getnewaddress(address_type='mweb'), 3)
        funder.sendtoaddress(self.original.getnewaddress(address_type='mweb'), 1)
        node.generate(1)
        self.sync_all()
        copies = {name: self.seeded_wallet(copy_node, name, seed) for name in COPIES}
        for wallet in copies.values():
            wallet.rescanblockchain()
            assert_equal(self.state(wallet), self.state(self.original))

        self.log.info("Each copy spends both coins in a transaction that no node sees; two of them abandon it")
        # More than either coin, so both are spent: a peg-out, and a payment to an MWEB address.
        self.stuck = {
            'kept': [copies['kept'].sendtoaddress(funder.getnewaddress(address_type='bech32'), Decimal('3.5'))],
            'abandoned': [copies['abandoned'].sendtoaddress(funder.getnewaddress(address_type='mweb'), Decimal('3.5'))],
            'retried': [copies['retried'].sendtoaddress(funder.getnewaddress(address_type='bech32'), Decimal('3.5'))],
        }
        copies['abandoned'].abandontransaction(self.stuck['abandoned'][0])
        # The usual way out of a transaction that nodes do not take: abandon it and send again. Two transactions of
        # this copy then spend the same coins, an abandoned one and one that is kept.
        copies['retried'].abandontransaction(self.stuck['retried'][0])
        self.stuck['retried'].append(copies['retried'].sendtoaddress(funder.getnewaddress(address_type='mweb'), Decimal('3.5')))
        for name, wallet in copies.items():
            for txid in self.stuck[name]:
                assert txid not in copy_node.getrawmempool()
                assert_equal(wallet.gettransaction(txid)['confirmations'], 0)

        self.log.info("The original spends the coin of 3 alone, in a block")
        # The copies' node learns of the spend from the block alone, not from its mempool first.
        self.disconnect_nodes(0, 1)
        txid = self.original.sendtoaddress(funder.getnewaddress(address_type='mweb'), Decimal('2.5'))
        decoded = self.original.gettransaction(txid=txid, verbose=True)['decoded']
        assert_equal(sum(1 for txin in decoded['vin'] if txin['ismweb']), 1)
        node.generate(1)
        self.connect_nodes(0, 1)
        self.sync_blocks()

        self.log.info("After a rescan the copies' transactions are conflicted, and the copies show the original's coins")
        for wallet in copies.values():
            wallet.rescanblockchain()
        self.check_copies(copies)

        self.log.info("They keep that view after a restart and another rescan")
        self.restart_node(1, extra_args=['-keypool=100'])
        self.connect_nodes(0, 1)
        for name in COPIES:
            copy_node.loadwallet(name)
        copies = {name: copy_node.get_wallet_rpc(name) for name in COPIES}
        self.check_copies(copies)
        for wallet in copies.values():
            wallet.rescanblockchain()
        self.check_copies(copies)

        self.log.info("A rescan keeps the original's transaction, which the block holds, confirmed")
        self.original.rescanblockchain()
        assert_equal(self.original.gettransaction(txid)['confirmations'], 1)
        self.check_copies(copies)

        self.log.info("A copy spends its coins in a transaction that nodes accept")
        sent = copies['kept'].sendtoaddress(funder.getnewaddress(address_type='mweb'), Decimal('1.2'))
        self.sync_mempools()
        assert sent in node.getrawmempool()
        node.generate(1)
        self.sync_blocks()
        assert_equal(copies['kept'].gettransaction(sent)['confirmations'], 1)
        for wallet in copies.values():
            assert_equal(self.state(wallet), self.state(self.original))


if __name__ == '__main__':
    MWEBWalletRescanConflictTest().main()
