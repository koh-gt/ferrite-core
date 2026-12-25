#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that the wallet confirms only the MWEB spends that a block holds, when the block arrives and in a rescan.

A block that spends one of the wallet's MWEB coins holds either a transaction of the wallet, which the wallet finds
by its kernel, or a transaction that the wallet does not have, whose spend the wallet records in an entry of its
own. A transaction of the wallet that spends the same coin but was never mined, kept or abandoned, conflicts with
that block. A rescan marked such a transaction as confirmed in that block instead: the wallet then showed its
change, which does not exist, and counted its other inputs as spent. A wallet that followed the chain left a kept
transaction unconfirmed, with its other inputs counted as spent, and after abandontransaction showed the coin that
the block spent. Now the wallet records the spend and marks the transaction conflicted, as for a transparent coin,
when the block arrives and in a rescan, and it shows the balances and coins of a copy that never made it, also
after the block is disconnected and connected again, after another block that holds the same transaction takes its
place, after a restart and after a second rescan. A transaction that the block holds stays confirmed.

Six copies of a wallet, restored from its seed on a node that does not broadcast their transactions, each spend two
coins that the original holds as well; the original then spends one of them in a block. Of each three copies, one
keeps its transaction, one abandons it, and one abandons it and sends again, so that two of its transactions spend
the coins. Three copies follow the chain; the other three are not loaded when the block arrives, and catch up in
the rescan that loading a wallet does. removeprunedfunds of a copy's transactions then removes only their own spends:
the coin that the block spent stays spent, without loading the wallet again.

A transaction of a wallet that was abandoned and is mined all the same, unseen by the wallet's node, is confirmed,
and no record of the block's spend is added for it. The record of a block's spend goes when the block is
disconnected; a transaction that the wallet learns meanwhile is confirmed when the block returns, without a record,
also after a rescan.
"""

from decimal import Decimal

from test_framework.test_framework import BitcoinTestFramework
from test_framework.fec_util import setup_mweb_chain
from test_framework.util import assert_equal, assert_raises_rpc_error
from test_framework.wallet_util import get_generate_key

KINDS = ('kept', 'abandoned', 'retried')
FOLLOWING = tuple('following_' + kind for kind in KINDS)
UNLOADED = tuple('unloaded_' + kind for kind in KINDS)
COPIES = FOLLOWING + UNLOADED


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

    def view(self, wallet):
        """What a rescan and a reload must leave as it is: balances, coins, and every entry with its confirmations."""
        entries = sorted((entry['txid'], entry.get('category', ''), str(entry.get('amount', '')),
                          entry.get('confirmations'), entry.get('abandoned', False))
                         for entry in wallet.listwallettransactions())
        return {'state': self.state(wallet), 'entries': entries}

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
        have it. The wallet finds it by its kernel and confirms it; the block's spend of the coin is not recorded in
        an entry of its own. A rescan keeps the transaction confirmed."""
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
        assert_equal(self.spend_records(wallet), [])
        assert_equal(wallet.gettransaction(txid)['confirmations'], 1)
        mined = self.state(wallet)
        wallet.rescanblockchain()
        assert_equal(wallet.gettransaction(txid)['confirmations'], 1)
        assert_equal(self.state(wallet), mined)

    def learned_while_disconnected(self):
        """A copy of a wallet sees a transaction of the original that spends a coin of both only in a block, and
        records that spend. The record goes when the block is disconnected. While the block is disconnected, the copy
        learns the transaction from its node's mempool; when the block returns, the transaction is confirmed and no
        record is added. A rescan keeps it so."""
        node, copy_node = self.nodes
        funder = node.get_wallet_rpc(self.default_wallet_name)
        seed = get_generate_key()
        original = self.seeded_wallet(node, 'learned_original', seed)
        funder.sendtoaddress(original.getnewaddress(address_type='mweb'), 2)
        node.generate(1)
        self.sync_all()
        wallet = self.seeded_wallet(copy_node, 'learned_copy', seed)
        wallet.rescanblockchain()
        # The copy's node learns of the transaction from the block alone, not from its mempool first.
        self.disconnect_nodes(0, 1)
        txid = original.sendtoaddress(address=funder.getnewaddress(address_type='mweb'), amount=2, subtractfeefromamount=True)
        block = node.generate(1)[0]
        self.connect_nodes(0, 1)
        self.sync_blocks()
        copy_node.syncwithvalidationinterfacequeue()
        records = self.spend_records(wallet)
        assert_equal(len(records), 1)
        self.disconnect_nodes(0, 1)
        copy_node.invalidateblock(block)
        copy_node.syncwithvalidationinterfacequeue()
        assert_equal(self.spend_records(wallet), [])
        assert_raises_rpc_error(-5, "Invalid or non-wallet transaction id", wallet.gettransaction, records[0])
        copy_node.sendrawtransaction(original.gettransaction(txid)['hex'])
        copy_node.syncwithvalidationinterfacequeue()
        assert_equal(wallet.gettransaction(txid)['confirmations'], 0)
        copy_node.reconsiderblock(block)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        copy_node.syncwithvalidationinterfacequeue()
        for _ in range(2):
            assert_equal(wallet.gettransaction(txid)['confirmations'], 1)
            assert_equal(self.spend_records(wallet), [])
            assert_equal(wallet.getbalances(), original.getbalances())
            wallet.rescanblockchain()

    def run_test(self):
        node, copy_node = self.nodes
        setup_mweb_chain(node)
        self.sync_all()
        funder = node.get_wallet_rpc(self.default_wallet_name)
        seed = get_generate_key()

        self.log.info("A transaction that was abandoned and is mined all the same is confirmed, and no spend recorded")
        self.abandoned_and_mined()

        self.log.info("A transaction that the wallet learns while its block is disconnected is confirmed without a record")
        self.learned_while_disconnected()

        self.log.info("The original wallet receives two MWEB coins, and six copies of it find them in a rescan")
        self.original = self.seeded_wallet(node, 'original', seed)
        funder.sendtoaddress(self.original.getnewaddress(address_type='mweb'), 3)
        funder.sendtoaddress(self.original.getnewaddress(address_type='mweb'), 1)
        node.generate(1)
        self.sync_all()
        copies = {name: self.seeded_wallet(copy_node, name, seed) for name in COPIES}
        for wallet in copies.values():
            wallet.rescanblockchain()
            assert_equal(self.state(wallet), self.state(self.original))

        self.log.info("Each copy spends both coins in a transaction that no node sees; some abandon it")
        self.stuck = {}
        for name, wallet in copies.items():
            # More than either coin, so both are spent: a peg-out, and a payment to an MWEB address.
            address_type = 'mweb' if name.endswith('_abandoned') else 'bech32'
            self.stuck[name] = [wallet.sendtoaddress(funder.getnewaddress(address_type=address_type), Decimal('3.5'))]
            if not name.endswith('_kept'):
                wallet.abandontransaction(self.stuck[name][0])
            if name.endswith('_retried'):
                # The usual way out of a transaction that nodes do not take: abandon it and send again. Two
                # transactions of this copy then spend the same coins, an abandoned one and one that is kept.
                self.stuck[name].append(wallet.sendtoaddress(funder.getnewaddress(address_type='mweb'), Decimal('3.5')))
        for name, wallet in copies.items():
            for txid in self.stuck[name]:
                assert txid not in copy_node.getrawmempool()
                assert_equal(wallet.gettransaction(txid)['confirmations'], 0)

        self.log.info("The original spends the coin of 3 alone, in a block, while three copies are not loaded")
        for name in UNLOADED:
            copies[name].unloadwallet()
        # The copies' node learns of the spend from the block alone, not from its mempool first.
        self.disconnect_nodes(0, 1)
        txid = self.original.sendtoaddress(funder.getnewaddress(address_type='mweb'), Decimal('2.5'))
        decoded = self.original.gettransaction(txid=txid, verbose=True)['decoded']
        assert_equal(sum(1 for txin in decoded['vin'] if txin['ismweb']), 1)
        block = node.generate(1)[0]
        self.connect_nodes(0, 1)
        self.sync_blocks()
        copy_node.syncwithvalidationinterfacequeue()

        self.log.info("The copies that follow the chain mark their transactions conflicted as the block arrives")
        following = {name: copies[name] for name in FOLLOWING}
        self.check_copies(following)
        for name, wallet in following.items():
            for stuck in self.stuck[name]:
                assert_raises_rpc_error(-5, "Transaction not eligible for abandonment", wallet.abandontransaction, stuck)

        self.log.info("The other copies do so in the rescan that loading them does, and a rescan keeps that view")
        for name in UNLOADED:
            copy_node.loadwallet(name)
        copies = {name: copy_node.get_wallet_rpc(name) for name in COPIES}
        self.check_copies(copies)
        for wallet in copies.values():
            wallet.rescanblockchain()
        self.check_copies(copies)

        self.log.info("They keep that view when the block is disconnected and connected again")
        self.disconnect_nodes(0, 1)
        copy_node.invalidateblock(block)
        copy_node.reconsiderblock(block)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        copy_node.syncwithvalidationinterfacequeue()
        self.check_copies(copies)

        self.log.info("They keep it when another block that holds the same transaction takes the block's place")
        # The commonest reorganisation: a competing block at the same height holds the same transaction. The miner
        # mines the transaction again while the copies' node is apart, and that node drops the block for it.
        self.disconnect_nodes(0, 1)
        node.invalidateblock(block)
        node.sendrawtransaction(self.original.gettransaction(txid)['hex'])
        competing = node.generatetoaddress(1, funder.getnewaddress())[0]
        copy_node.invalidateblock(block)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        copy_node.syncwithvalidationinterfacequeue()
        assert_equal(self.original.gettransaction(txid)['blockhash'], competing)
        self.check_copies(copies)

        self.log.info("And after a restart and another rescan")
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

        self.log.info("removeprunedfunds of a copy's transactions keeps the record of the block's spend of the same coin")
        for name, wallet in copies.items():
            spend_records = self.spend_records(wallet)
            for stuck in self.stuck[name]:
                wallet.removeprunedfunds(stuck)
            entries = [entry['txid'] for entry in wallet.listwallettransactions()]
            assert not set(self.stuck[name]) & set(entries)
            assert_equal(self.spend_records(wallet), spend_records)
            assert_equal(self.state(wallet), self.state(self.original))

        self.log.info("A copy spends its coins in a transaction that nodes accept")
        sent = copies['following_kept'].sendtoaddress(funder.getnewaddress(address_type='mweb'), Decimal('1.2'))
        self.sync_mempools()
        assert sent in node.getrawmempool()
        node.generate(1)
        self.sync_blocks()
        assert_equal(copies['following_kept'].gettransaction(sent)['confirmations'], 1)
        for wallet in copies.values():
            assert_equal(self.state(wallet), self.state(self.original))

        self.log.info("A rescan and a reload of each wallet change nothing")
        for name, wallet_node in [(name, copy_node) for name in COPIES] + [('original', node)]:
            before = self.view(wallet_node.get_wallet_rpc(name))
            wallet_node.get_wallet_rpc(name).rescanblockchain()
            wallet_node.unloadwallet(name)
            wallet_node.loadwallet(name)
            assert_equal(self.view(wallet_node.get_wallet_rpc(name)), before)


if __name__ == '__main__':
    MWEBWalletRescanConflictTest().main()
