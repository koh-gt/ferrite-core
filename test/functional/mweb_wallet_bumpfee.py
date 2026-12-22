#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that bumpfee and psbtbumpfee refuse transactions whose replacement they cannot rebuild.

The fee bumper rebuilds the replacement from the outputs of the original transaction. A transaction with an MWEB
part does not list its payments there (a peg-out is paid through its kernel, and its peg-in output is not a
payment), and every such transaction that can signal replacement has a peg-in output, which has no address. For
those the fee bumper failed without an error text, and both calls stopped the node when they read the missing text.
Now both calls refuse a transaction with an MWEB part, whichever way it was made: a peg-in to another wallet's MWEB
address or to the wallet's own, a peg-out that also spends a transparent coin, and the replacement that bumpfee
itself makes when it has to add an MWEB coin. A transparent transaction with an output that has no address, such as
an OP_RETURN output, is refused with an error that names it. In each case the wallet and the mempool stay as they
were and the node keeps running. A transparent payment is still bumped.
"""

from decimal import Decimal

from test_framework.test_framework import BitcoinTestFramework
from test_framework.fec_util import setup_mweb_chain
from test_framework.util import assert_equal, assert_raises_rpc_error

MWEB_PART_ERROR = "Transaction has an MWEB part, so its fee cannot be bumped"
NO_ADDRESS_ERROR = "Transaction has an output whose address the wallet cannot determine, such as an OP_RETURN output"
ORIGINAL_FEE_RATE = 10
BUMPED_FEE_RATE = 20


class MWEBWalletBumpFeeTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1
        # Lets replacements into the mempool: the first bump below has to be relayed to be bumped again.
        self.extra_args = [['-mempoolreplacement=1']]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def wallet_state(self, wallet):
        # A wallet hears of mempool changes from the node's notification thread, a moment after the call that made
        # them has returned: after a bumpfee, for example, the replaced transaction still counts as in the mempool,
        # and its change output is listed, until the wallet is told that it left. So every picture is taken once the
        # notifications are delivered, and two pictures differ only by what a call between them changed.
        self.nodes[0].syncwithvalidationinterfacequeue()
        return {
            'unspent': wallet.listunspent(minconf=0),
            'balances': wallet.getbalances()['mine'],
            'transactions': wallet.listwallettransactions(),
            'locked': wallet.listlockunspent(),
            'mempool': self.nodes[0].getrawmempool(),
        }

    def new_wallet(self, name, transparent=Decimal('1'), mweb=None):
        """A wallet holding one confirmed transparent coin and, if asked, one confirmed MWEB coin."""
        node = self.nodes[0]
        node.createwallet(wallet_name=name)
        wallet = node.get_wallet_rpc(name)
        self.funder.sendtoaddress(wallet.getnewaddress(address_type='bech32'), transparent)
        if mweb is not None:
            self.funder.sendtoaddress(wallet.getnewaddress(address_type='mweb'), mweb)
        node.generate(1)
        return wallet

    def check_refused(self, wallet, txid, code, message, fee_rate=BUMPED_FEE_RATE):
        """Both calls fail with the error, and neither the wallet nor the mempool changes."""
        assert txid in self.nodes[0].getrawmempool()
        before = self.wallet_state(wallet)
        for method in (wallet.bumpfee, wallet.psbtbumpfee):
            assert_raises_rpc_error(code, message, method, txid, {'fee_rate': fee_rate})
            # Before the fix the node stopped inside the call; these RPCs also show that it is still running.
            assert_equal(self.wallet_state(wallet), before)

    def run_test(self):
        node = self.nodes[0]
        setup_mweb_chain(node)
        self.funder = node.get_wallet_rpc(self.default_wallet_name)
        transparent_address = self.funder.getnewaddress(address_type='bech32')

        self.log.info("A replaceable peg-in to another wallet's MWEB address is refused")
        wallet = self.new_wallet('pegin_other')
        txid = wallet.sendtoaddress(address=self.funder.getnewaddress(address_type='mweb'), amount=Decimal('0.5'),
                                    replaceable=True, fee_rate=ORIGINAL_FEE_RATE)
        self.check_refused(wallet, txid, -4, MWEB_PART_ERROR)
        # The older checks keep their place before the new one: once mined, the peg-in gets their error.
        node.generate(1)
        for method in (wallet.bumpfee, wallet.psbtbumpfee):
            assert_raises_rpc_error(-4, "Transaction has been mined, or is conflicted with a mined transaction", method, txid)

        self.log.info("So is a peg-in to the wallet's own MWEB address")
        wallet = self.new_wallet('pegin_own')
        txid = wallet.sendtoaddress(address=wallet.getnewaddress(address_type='mweb'), amount=Decimal('0.5'),
                                    replaceable=True, fee_rate=ORIGINAL_FEE_RATE)
        self.check_refused(wallet, txid, -4, MWEB_PART_ERROR)

        self.log.info("So is a peg-out that also spends a transparent coin")
        wallet = self.new_wallet('pegout', transparent=Decimal('0.5'), mweb=Decimal('1'))
        # More than either coin, so the payment spends both, and the transparent coin lets it signal replacement.
        txid = wallet.sendtoaddress(address=transparent_address, amount=Decimal('1.2'), replaceable=True,
                                    fee_rate=ORIGINAL_FEE_RATE)
        assert_equal(len(wallet.gettransaction(txid=txid, verbose=True)['decoded']['vin']), 2)
        self.check_refused(wallet, txid, -4, MWEB_PART_ERROR)

        self.log.info("So is the replacement that bumpfee makes when it has to add an MWEB coin")
        wallet = self.new_wallet('bumped', transparent=Decimal('0.001'), mweb=Decimal('1'))
        # The transparent coin pays this alone at the original fee rate, but not at 100 sat/vB: the bump adds the MWEB
        # coin, and its replacement has an MWEB part. The transparent coin still pays its share of the fee there.
        txid = wallet.sendtoaddress(address=transparent_address, amount=Decimal('0.00095'), replaceable=True,
                                    fee_rate=ORIGINAL_FEE_RATE)
        assert_equal(len(wallet.gettransaction(txid=txid, verbose=True)['decoded']['vin']), 1)
        replacement = wallet.bumpfee(txid, {'fee_rate': 100})['txid']
        assert_equal(len(wallet.gettransaction(txid=replacement, verbose=True)['decoded']['vin']), 2)
        self.check_refused(wallet, replacement, -4, MWEB_PART_ERROR, fee_rate=200)

        self.log.info("A transparent payment with an OP_RETURN output is refused with an error that names the output")
        wallet = self.new_wallet('op_return')
        raw = wallet.createrawtransaction([], [{'data': '00ff'}, {transparent_address: Decimal('0.1')}])
        funded = wallet.fundrawtransaction(raw, {'replaceable': True, 'fee_rate': ORIGINAL_FEE_RATE})
        txid = node.sendrawtransaction(wallet.signrawtransactionwithwallet(funded['hex'])['hex'])
        self.check_refused(wallet, txid, -5, NO_ADDRESS_ERROR)

        self.log.info("A transparent payment is still bumped by both calls")
        wallet = self.new_wallet('transparent')
        txid = wallet.sendtoaddress(address=transparent_address, amount=Decimal('0.5'), replaceable=True,
                                    fee_rate=ORIGINAL_FEE_RATE)
        psbt = wallet.psbtbumpfee(txid, {'fee_rate': BUMPED_FEE_RATE})
        assert_equal(psbt['errors'], [])
        assert_equal(len(node.decodepsbt(psbt['psbt'])['tx']['vout']), 2)
        bumped = wallet.bumpfee(txid, {'fee_rate': BUMPED_FEE_RATE})
        assert_equal(bumped['errors'], [])
        assert bumped['txid'] in node.getrawmempool()
        assert txid not in node.getrawmempool()


if __name__ == '__main__':
    MWEBWalletBumpFeeTest().main()
