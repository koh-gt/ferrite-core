#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that the wallet refuses a transaction whose peg-in output would be below the dust threshold.

A transaction that spends MWEB coins together with transparent coins pegs in what the transparent inputs leave after
their share of the fee. Nodes do not relay it where that amount is below the dust threshold of the peg-in output.
The wallet made such a transaction anyway and kept it unsent, with its inputs counted as spent, until
abandontransaction. Now sendtoaddress, sendmany and bumpfee fail with an error, and the wallet and the mempool stay
as they were. The threshold is the node's own: a peg-in of exactly the threshold is made and relayed, one of a
satoshi less is refused, and with a lower -dustrelayfee the refused send is made and relayed.
"""

from decimal import Decimal

from test_framework.test_framework import BitcoinTestFramework
from test_framework.fec_util import setup_mweb_chain
from test_framework.util import assert_equal, assert_raises_rpc_error

DUST_ERROR = ("The transparent (non-MWEB) inputs leave less than the dust threshold to move into MWEB, so nodes would not "
              "relay the transaction. Send a smaller amount so that small transparent coins are not needed, or use a lower "
              "fee rate; with a custom change address, choose other coins or none.")
SATOSHI = Decimal('0.00000001')
MWEB_COIN = Decimal('1')
# The dust threshold of a peg-in output at the default -dustrelayfee of 30 sat/vB: 110 vB (the 43 bytes of the
# output and the 67 vB that spending it takes) times 30.
DUST_THRESHOLD_SAT = 3300
# In a transaction that also spends MWEB coins, one P2WPKH input pays the fee of 163 vB: the input, the peg-in output
# that it pays and the HogEx input that spends that output. At 1 sat/vB it pegs in its value less 163 sat.
FEE_SHARE_SAT = 163
FEE_RATE = 1


class MWEBWalletPeginDustTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1
        # Lets the fee bump's replacement into the mempool.
        self.extra_args = [['-mempoolreplacement=1']]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def wallet_state(self, wallet):
        return {
            'unspent': wallet.listunspent(minconf=0),
            'balances': wallet.getbalances()['mine'],
            'transactions': wallet.listwallettransactions(),
            'locked': wallet.listlockunspent(),
            'mempool': self.nodes[0].getrawmempool(),
        }

    def new_wallet(self, name, small_coin_sat):
        """A wallet holding one confirmed MWEB coin of MWEB_COIN and one confirmed transparent coin of the given size."""
        node = self.nodes[0]
        node.createwallet(wallet_name=name)
        wallet = node.get_wallet_rpc(name)
        self.funder.sendtoaddress(wallet.getnewaddress(address_type='mweb'), MWEB_COIN)
        self.funder.sendtoaddress(wallet.getnewaddress(address_type='bech32'), small_coin_sat * SATOSHI)
        node.generate(1)
        return wallet

    def check_refused(self, wallet, code, message, call, *args, **kwargs):
        """The call fails with the error, and neither the wallet nor the mempool changes."""
        before = self.wallet_state(wallet)
        assert_raises_rpc_error(code, message, call, *args, **kwargs)
        assert_equal(self.wallet_state(wallet), before)

    def check_relayed(self, wallet, txid, pegin_sat):
        """The transaction pegs in the given amount, is in the mempool and confirms."""
        node = self.nodes[0]
        vout = wallet.gettransaction(txid=txid, verbose=True)['decoded']['vout']
        pegins = [out['value'] for out in vout if out.get('scriptPubKey', {}).get('type') == 'witness_mweb_pegin']
        assert_equal(pegins, [pegin_sat * SATOSHI])
        assert txid in node.getrawmempool()
        node.generate(1)
        assert_equal(wallet.gettransaction(txid)['confirmations'], 1)

    def run_test(self):
        node = self.nodes[0]
        setup_mweb_chain(node)
        self.funder = node.get_wallet_rpc(self.default_wallet_name)
        transparent_address = self.funder.getnewaddress(address_type='bech32')
        mweb_address = self.funder.getnewaddress(address_type='mweb')

        self.log.info("Sending the whole balance with the fee subtracted would peg in 1 sat less than the threshold: refused")
        below = DUST_THRESHOLD_SAT - 1 + FEE_SHARE_SAT
        wallet = self.new_wallet('below', below)
        balance = wallet.getbalance()
        for address in (transparent_address, mweb_address):
            self.check_refused(wallet, -6, DUST_ERROR, wallet.sendtoaddress,
                               address=address, amount=balance, subtractfeefromamount=True, fee_rate=FEE_RATE)
        self.check_refused(wallet, -6, DUST_ERROR, wallet.sendmany,
                           amounts={transparent_address: balance}, subtractfeefrom=[transparent_address], fee_rate=FEE_RATE)

        self.log.info("With the fee added on top, a payment that needs the small coin as well is refused too")
        wallet = self.new_wallet('on_top', 3000)
        self.check_refused(wallet, -6, DUST_ERROR, wallet.sendtoaddress,
                           address=transparent_address, amount=MWEB_COIN + SATOSHI, fee_rate=FEE_RATE)

        self.log.info("A peg-in of exactly the threshold is made and relayed")
        wallet = self.new_wallet('threshold', DUST_THRESHOLD_SAT + FEE_SHARE_SAT)
        txid = wallet.sendtoaddress(address=transparent_address, amount=wallet.getbalance(), subtractfeefromamount=True,
                                    fee_rate=FEE_RATE)
        self.check_relayed(wallet, txid, DUST_THRESHOLD_SAT)

        self.log.info("A fee bump that has to add the MWEB coin and would peg in less than the threshold is refused")
        wallet = self.new_wallet('bump', 10000)
        # The small coin pays this payment alone, so the original spends only that coin.
        txid = wallet.sendtoaddress(address=transparent_address, amount=Decimal('0.00005'), replaceable=True, fee_rate=10)
        assert_equal(len(wallet.gettransaction(txid=txid, verbose=True)['decoded']['vin']), 1)
        # At 50 sat/vB the small coin does not pay the payment and its fee any more, so the bump adds the MWEB coin, and
        # the small coin then pegs in 10,000 - 163 * 50 = 1,850 sat. At 41 sat/vB it pegs in 3,317 sat.
        self.check_refused(wallet, -4, "Unable to create transaction. " + DUST_ERROR, wallet.bumpfee, txid, {'fee_rate': 50})
        replacement = wallet.bumpfee(txid, {'fee_rate': 41})['txid']
        self.check_relayed(wallet, replacement, 10000 - FEE_SHARE_SAT * 41)

        self.log.info("The threshold is the node's own: with a lower -dustrelayfee the refused send is made")
        # At 1 sat/vB the threshold of a peg-in output is 110 sat.
        self.restart_node(0, extra_args=['-mempoolreplacement=1', '-dustrelayfee=0.00001'])
        node.loadwallet('below')
        wallet = node.get_wallet_rpc('below')
        txid = wallet.sendtoaddress(address=transparent_address, amount=balance, subtractfeefromamount=True,
                                    fee_rate=FEE_RATE)
        self.check_relayed(wallet, txid, DUST_THRESHOLD_SAT - 1)


if __name__ == '__main__':
    MWEBWalletPeginDustTest().main()
