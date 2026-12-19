#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that the wallet refuses a transaction whose transparent inputs do not pay their share of the fee.

A transaction that spends MWEB coins together with transparent coins pays the fee of its transparent part from the
transparent inputs, and pegs in what is left of them. Coin selection keeps a transparent coin that is worth less than
that share when the fee is subtracted from the amount (as the GUI's "Use available balance" does), and it keeps the
inputs of a transaction that bumpfee replaces. Creating such a transaction stopped the node with a failed assertion.
Now the call fails with an error, the wallet stays as it was, and the node keeps running. A lower fee rate, or an
amount that the MWEB coin pays alone, still works.
"""

from decimal import Decimal

from test_framework.test_framework import BitcoinTestFramework
from test_framework.fec_util import setup_mweb_chain
from test_framework.util import assert_equal, assert_raises_rpc_error

FEE_SHARE_ERROR = ("The transparent (non-MWEB) inputs are worth less than their share of the fee. Send a smaller amount so that small "
                   "transparent coins are not needed, or use a lower fee rate.")
MWEB_COIN = Decimal('1')
SMALL_COIN = Decimal('0.0001')
# In a transaction that also spends MWEB coins, one P2WPKH input pays the fee of about 163 vB: the input, the peg-in
# output that it pays and the HogEx input that spends that output. At HIGH_FEE_RATE (sat/vB) that is 16,300 sat, more
# than SMALL_COIN (10,000 sat). At LOW_FEE_RATE it is 3,260 sat, and the 6,740 sat left are pegged in: more than the
# dust threshold of a peg-in output (3,300 sat), so the transaction is relayed.
HIGH_FEE_RATE = 100
LOW_FEE_RATE = 20


class MWEBWalletFeeShareTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def wallet_state(self, wallet):
        return {
            'unspent': wallet.listunspent(minconf=0),
            'balances': wallet.getbalances()['mine'],
            'txcount': wallet.getwalletinfo()['txcount'],
            'locked': wallet.listlockunspent(),
            'mempool': self.nodes[0].getrawmempool(),
        }

    def new_wallet(self, name):
        """A wallet holding one confirmed MWEB coin of MWEB_COIN and one confirmed transparent coin of SMALL_COIN."""
        node = self.nodes[0]
        node.createwallet(wallet_name=name)
        wallet = node.get_wallet_rpc(name)
        self.funder.sendtoaddress(wallet.getnewaddress(address_type='mweb'), MWEB_COIN)
        self.funder.sendtoaddress(wallet.getnewaddress(address_type='bech32'), SMALL_COIN)
        node.generate(1)
        assert_equal(sorted(coin['amount'] for coin in wallet.listunspent()), [SMALL_COIN, MWEB_COIN])
        return wallet

    def check_refused(self, wallet, code, message, call, **kwargs):
        """The call fails with the error, and neither the wallet nor the mempool changes."""
        before = self.wallet_state(wallet)
        assert_raises_rpc_error(code, message, call, **kwargs)
        # Before the fix the node stopped inside the call; these RPCs also show that it is still running.
        assert_equal(self.wallet_state(wallet), before)

    def check_confirms(self, wallet, txid):
        node = self.nodes[0]
        assert txid in node.getrawmempool()
        node.generate(1)
        assert_equal(wallet.gettransaction(txid)['confirmations'], 1)

    def run_test(self):
        node = self.nodes[0]
        setup_mweb_chain(node)
        self.funder = node.get_wallet_rpc(self.default_wallet_name)
        transparent_address = self.funder.getnewaddress(address_type='bech32')
        mweb_address = self.funder.getnewaddress(address_type='mweb')

        self.log.info("Sending the whole balance with the fee subtracted needs the small coin: refused, to either kind of address")
        wallet = self.new_wallet('max')
        balance = wallet.getbalance()
        for address in (transparent_address, mweb_address):
            self.check_refused(wallet, -6, FEE_SHARE_ERROR, wallet.sendtoaddress,
                               address=address, amount=balance, subtractfeefromamount=True, fee_rate=HIGH_FEE_RATE)

        self.log.info("At a fee rate where the small coin pays its share, the same send is made and confirms")
        txid = wallet.sendtoaddress(address=transparent_address, amount=balance, subtractfeefromamount=True, fee_rate=LOW_FEE_RATE)
        self.check_confirms(wallet, txid)
        assert_equal(wallet.getbalance(), 0)

        self.log.info("An amount that the MWEB coin pays alone does not need the small coin, which stays in the wallet")
        wallet = self.new_wallet('part')
        txid = wallet.sendtoaddress(address=transparent_address, amount=MWEB_COIN, subtractfeefromamount=True, fee_rate=HIGH_FEE_RATE)
        self.check_confirms(wallet, txid)
        # The MWEB coin paid the amount exactly, so the transaction's MWEB change output has no value.
        assert_equal([coin['amount'] for coin in wallet.listunspent() if coin['amount'] > 0], [SMALL_COIN])

        self.log.info("A fee bump that has to add the MWEB coin to a payment from the small coin is refused")
        wallet = self.new_wallet('bump')
        # The small coin pays this alone (with change), so the payment spends only that coin.
        txid = wallet.sendtoaddress(address=transparent_address, amount=Decimal('0.00005'), replaceable=True, fee_rate=10)
        assert_equal(len(wallet.gettransaction(txid=txid, verbose=True)['decoded']['vin']), 1)
        assert txid in node.getrawmempool()
        # At HIGH_FEE_RATE the small coin no longer pays the payment and its fee, so the bump keeps it as an input and
        # adds the MWEB coin; the share of the small coin is then more than it is worth.
        self.check_refused(wallet, -4, "Unable to create transaction. " + FEE_SHARE_ERROR, wallet.bumpfee,
                           txid=txid, options={'fee_rate': HIGH_FEE_RATE})


if __name__ == '__main__':
    MWEBWalletFeeShareTest().main()
