#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that an MWEB coin whose spend a reorganisation drops is shown again and can be spent.

When a block spends one of the wallet's MWEB coins by a transaction that the wallet does not have, such as a
payment of a copy of the wallet (one seed), the wallet records the spend. When that block is disconnected, the
wallet erases the record, as nothing holds that spend any more: if the spend is dropped for good, the coin is
shown again and can be spent; if a block holds the spend again, the wallet records it again and the coin is
spent. Before, an unconfirmed record kept the coin hidden. A transaction of the wallet that spends the coin
hides it also while it is unconfirmed. A rescan and a restart change nothing in each state, and the test ends
with a rescan and a reload.
"""

from decimal import Decimal

from test_framework.test_framework import BitcoinTestFramework
from test_framework.fec_util import setup_mweb_chain
from test_framework.util import assert_equal, assert_raises_rpc_error
from test_framework.wallet_util import get_generate_key


class MWEBWalletSpendDroppedTest(BitcoinTestFramework):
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

    def view(self):
        """What must not change through a rescan, a restart and a reload."""
        holder = self.nodes[1].get_wallet_rpc('holder')
        unspent = sorted((coin['amount'], coin['confirmations']) for coin in holder.listunspent(minconf=0))
        entries = sorted((entry['txid'], entry.get('category', ''), str(entry.get('amount', '')),
                          entry.get('confirmations'))
                         for entry in holder.listwallettransactions())
        return {'balances': holder.getbalances()['mine'], 'unspent': unspent, 'entries': entries}

    def log_values(self, step):
        holder = self.nodes[1].get_wallet_rpc('holder')
        balances = holder.getbalances()['mine']
        self.log.info("  %s: getbalance %s, trusted %s, untrusted_pending %s, listunspent %s" % (
            step, holder.getbalance(), balances['trusted'], balances['untrusted_pending'],
            [str(coin['amount']) for coin in holder.listunspent(minconf=0)]))

    def spend_records(self):
        """The holder's entries for spends of its MWEB coins by transactions that it does not have."""
        holder = self.nodes[1].get_wallet_rpc('holder')
        return sorted(entry['txid'] for entry in holder.listwallettransactions() if 'spent' in entry.get('partial_mweb', {}))

    def amounts(self, minconf=1):
        """The holder's unspent coins of value above 0. The copy's payment has an MWEB change output of 0."""
        holder = self.nodes[1].get_wallet_rpc('holder')
        return sorted(coin['amount'] for coin in holder.listunspent(minconf=minconf) if coin['amount'] > 0)

    def rescan_and_restart(self):
        """A rescan and a restart of node 1 leave the holder's view as it is. Returns the holder's RPC handle, which
        the restart renews."""
        node1 = self.nodes[1]
        view = self.view()
        node1.get_wallet_rpc('holder').rescanblockchain()
        assert_equal(self.view(), view)
        self.restart_node(1)
        if 'holder' not in node1.listwallets():
            node1.loadwallet('holder')
        assert_equal(self.view(), view)
        return node1.get_wallet_rpc('holder')

    def run_test(self):
        node0, node1 = self.nodes
        setup_mweb_chain(node0)
        self.sync_all()
        funder = node0.get_wallet_rpc(self.default_wallet_name)
        payee_address = funder.getnewaddress(address_type='mweb')

        seed = get_generate_key()
        spender = self.seeded_wallet(node0, 'spender', seed)
        holder = self.seeded_wallet(node1, 'holder', seed)
        funder.sendtoaddress(spender.getnewaddress(address_type='mweb'), 1)
        node0.generate(1)
        self.sync_blocks()
        holder.rescanblockchain()
        assert_equal(holder.getbalance(), 1)

        self.log.info("A copy of the wallet spends the coin in a block of node 0, which node 1 takes")
        self.disconnect_nodes(0, 1)
        spender.sendtoaddress(address=payee_address, amount=1, subtractfeefromamount=True)
        block = node0.generate(1)[0]
        self.connect_nodes(0, 1)
        self.sync_blocks()
        node1.syncwithvalidationinterfacequeue()
        self.log_values("spent in a block")
        assert_equal(holder.getbalance(), 0)
        assert_equal(self.amounts(minconf=0), [])
        records = self.spend_records()
        assert_equal(len(records), 1)
        assert_equal(holder.gettransaction(records[0])['confirmations'], 1)

        self.log.info("Node 1 disconnects the block and the spend is dropped: the coin is shown")
        self.disconnect_nodes(0, 1)
        node1.invalidateblock(block)
        node1.syncwithvalidationinterfacequeue()
        self.log_values("spend dropped")
        assert_equal(holder.getbalance(), 1)
        assert_equal(self.amounts(), [1])
        holder = self.rescan_and_restart()
        # The wallet's record of the dropped spend went with the block: no entry claims a spend that no block holds.
        assert_equal(self.spend_records(), [])
        assert_raises_rpc_error(-5, "Invalid or non-wallet transaction id", holder.gettransaction, records[0])
        assert_equal(holder.getbalance(), 1)

        self.log.info("A block holds the spend again: the coin is spent")
        node1.reconsiderblock(block)
        node1.syncwithvalidationinterfacequeue()
        self.log_values("spend mined again")
        assert_equal(holder.getbalance(), 0)
        assert_equal(self.amounts(minconf=0), [])
        # Recorded again, under the same hash.
        assert_equal(self.spend_records(), records)
        holder = self.rescan_and_restart()

        self.log.info("The spend is dropped again and the wallet spends the coin itself")
        node1.invalidateblock(block)
        node1.syncwithvalidationinterfacequeue()
        holder.sendtoaddress(payee_address, Decimal('0.5'))
        node1.syncwithvalidationinterfacequeue()
        self.log_values("the wallet's own spend unconfirmed")
        # The wallet's own spend hides the coin while it is unconfirmed: only its change is listed.
        unspent = self.amounts(minconf=0)
        assert_equal(len(unspent), 1)
        assert unspent[0] < Decimal('0.5')
        assert_equal(self.amounts(), [])
        node1.generate(1)
        node1.syncwithvalidationinterfacequeue()
        self.log_values("the wallet's own spend mined")
        assert_equal(self.amounts(), unspent)
        holder = self.rescan_and_restart()

        self.log.info("A rescan and a reload change nothing")
        view = self.view()
        holder.rescanblockchain()
        node1.unloadwallet('holder')
        node1.loadwallet('holder')
        assert_equal(self.view(), view)


if __name__ == '__main__':
    MWEBWalletSpendDroppedTest().main()
