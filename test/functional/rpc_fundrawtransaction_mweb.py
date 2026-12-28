#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that the calls that keep only the transparent part of a transaction refuse to spend MWEB coins.

fundrawtransaction, walletcreatefundedpsbt and send fund a transaction and return, or send, only its transparent
part; psbtbumpfee returns a PSBT, which cannot carry an MWEB part. Where the transparent coins did not pay the
outputs, the wallet added MWEB coins and the MWEB part was dropped: the result had no inputs, or a wrong amount in
place of the one asked for, and send committed a transaction without inputs to the wallet. Now these calls fail with
an error and leave the wallet as it was. Where the transparent coins are enough they work as before, and bumpfee,
which keeps the MWEB part, still adds MWEB coins.

The change of these calls is a transparent output as well, so they refuse an MWEB change type, which used to end in an
internal error, and an MWEB change address.
"""

from decimal import Decimal

from test_framework.test_framework import BitcoinTestFramework
from test_framework.fec_util import setup_mweb_chain
from test_framework.util import assert_equal, assert_raises_rpc_error

NO_MWEB_ERROR = ("This call cannot spend MWEB coins, and the wallet's available transparent (non-MWEB) coins are not enough. Use "
                 "sendtoaddress or sendmany, or first send MWEB coins to a transparent address of this wallet.")
CHANGE_TYPE_ERROR = 'This call cannot send change to an MWEB address. Use the change type "legacy", "p2sh-segwit", "bech32" or "p2mr".'
CHANGE_ADDRESS_ERROR = "Custom MWEB change addresses not yet supported"
MWEB_COIN = Decimal('1')


class RPCFundRawTransactionMWEBTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1
        # Lets the mempool take the replacement that bumpfee makes at the end.
        self.extra_args = [['-mempoolreplacement=1']]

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

    def check_refused(self, wallet, call, *args, code=-4, message=NO_MWEB_ERROR):
        """The call fails with the error, and neither the wallet nor the mempool changes."""
        before = self.wallet_state(wallet)
        assert_raises_rpc_error(code, message, call, *args)
        assert_equal(self.wallet_state(wallet), before)

    def new_wallet(self, name, transparent_amount=None):
        """A wallet holding one confirmed MWEB coin of MWEB_COIN, and one confirmed transparent coin if asked."""
        node = self.nodes[0]
        node.createwallet(wallet_name=name)
        wallet = node.get_wallet_rpc(name)
        self.funder.sendtoaddress(wallet.getnewaddress(address_type='mweb'), MWEB_COIN)
        if transparent_amount is not None:
            self.funder.sendtoaddress(wallet.getnewaddress(address_type='bech32'), transparent_amount)
        node.generate(1)
        return wallet

    def run_test(self):
        node = self.nodes[0]
        setup_mweb_chain(node)
        self.funder = node.get_wallet_rpc(self.default_wallet_name)
        address = self.funder.getnewaddress(address_type='bech32')

        self.log.info("With only MWEB coins, each funding call is refused")
        wallet = self.new_wallet('mweb_only')
        raw = node.createrawtransaction([], {address: Decimal('0.4')})
        self.check_refused(wallet, wallet.fundrawtransaction, raw)
        self.check_refused(wallet, wallet.fundrawtransaction, raw, {'lockUnspents': True, 'subtractFeeFromOutputs': [0]})
        self.check_refused(wallet, wallet.walletcreatefundedpsbt, [], {address: Decimal('0.4')})
        # send used to add a transaction without inputs to the wallet.
        self.check_refused(wallet, wallet.send, {address: Decimal('0.4')})

        self.log.info("Where the transparent coin pays the outputs, fundrawtransaction works as before")
        wallet = self.new_wallet('mixed', Decimal('0.5'))
        transparent_coin = [coin for coin in wallet.listunspent() if coin['amount'] == Decimal('0.5')][0]
        funded = wallet.fundrawtransaction(node.createrawtransaction([], {address: Decimal('0.3')}))
        decoded = node.decoderawtransaction(funded['hex'])
        assert_equal([(txin['txid'], txin['vout']) for txin in decoded['vin']], [(transparent_coin['txid'], transparent_coin['vout'])])
        script = self.funder.getaddressinfo(address)['scriptPubKey']
        assert_equal([txout['value'] for txout in decoded['vout'] if txout['scriptPubKey']['hex'] == script], [Decimal('0.3')])

        self.log.info("Each funding call refuses an MWEB change type and an MWEB change address")
        # The transparent coin pays these, so only the change makes them fail.
        mweb_change = wallet.getnewaddress(address_type='mweb')
        raw = node.createrawtransaction([], {address: Decimal('0.3')})
        for options, code, message in [({'change_type': 'mweb'}, -5, CHANGE_TYPE_ERROR), ({'changeAddress': mweb_change}, -4, CHANGE_ADDRESS_ERROR)]:
            self.check_refused(wallet, wallet.fundrawtransaction, raw, options, code=code, message=message)
            self.check_refused(wallet, wallet.walletcreatefundedpsbt, [], {address: Decimal('0.3')}, 0, options, code=code, message=message)
        self.check_refused(wallet, wallet.send, {address: Decimal('0.3')}, None, 'unset', None, {'change_type': 'mweb'}, code=-5, message=CHANGE_TYPE_ERROR)
        self.check_refused(wallet, wallet.send, {address: Decimal('0.3')}, None, 'unset', None, {'change_address': mweb_change}, code=-4, message=CHANGE_ADDRESS_ERROR)
        assert_raises_rpc_error(-5, "MWEB address type not yet supported for raw transactions", wallet.getrawchangeaddress, 'mweb')
        # A transparent change type works as before.
        funded = node.decoderawtransaction(wallet.fundrawtransaction(raw, {'change_type': 'legacy'})['hex'])
        change = [txout for txout in funded['vout'] if txout['scriptPubKey']['hex'] != script]
        assert_equal([txout['scriptPubKey']['type'] for txout in change], ['pubkeyhash'])

        self.log.info("Where the transparent coin does not pay them, the call is refused, also with that coin as a given input")
        given_input = [{'txid': transparent_coin['txid'], 'vout': transparent_coin['vout']}]
        # With the given input, fundrawtransaction used to replace the 0.9 asked for with what was left of that input.
        self.check_refused(wallet, wallet.fundrawtransaction, node.createrawtransaction(given_input, {address: Decimal('0.9')}))
        self.check_refused(wallet, wallet.fundrawtransaction, node.createrawtransaction([], {address: Decimal('0.9')}))
        self.check_refused(wallet, wallet.walletcreatefundedpsbt, given_input, {address: Decimal('0.9')}, 0, {'add_inputs': True})
        # send used to broadcast this with 0.9 replaced by what was left of the given input.
        self.check_refused(wallet, wallet.send, {address: Decimal('0.9')}, None, 'unset', None, {'inputs': given_input, 'add_inputs': True})

        self.log.info("The refusal comes before the MWEB part is built: a given input worth less than its share of the fee gets the same error")
        wallet = self.new_wallet('small', Decimal('0.0001'))
        small_coin = [coin for coin in wallet.listunspent() if coin['amount'] == Decimal('0.0001')][0]
        small_input = [{'txid': small_coin['txid'], 'vout': small_coin['vout']}]
        # Building the MWEB part writes a record of its change coin to the wallet, which no RPC shows, so the refusal has
        # to come first. Building it fails on this input with the fee-share error, so the error shows where the refusal is.
        self.check_refused(wallet, wallet.fundrawtransaction, node.createrawtransaction(small_input, {address: Decimal('0.5')}), {'fee_rate': 200})

        self.log.info("psbtbumpfee is refused where the bump needs the MWEB coin; bumpfee adds it")
        wallet = self.new_wallet('bump', Decimal('0.001'))
        # The transparent coin pays this alone, so the payment spends only that coin.
        txid = wallet.sendtoaddress(address=address, amount=Decimal('0.00095'), replaceable=True, fee_rate=10)
        assert_equal(len(wallet.gettransaction(txid=txid, verbose=True)['decoded']['vin']), 1)
        # At 100 sat/vB the transparent coin no longer pays the payment and the fee, so the replacement adds the MWEB
        # coin. psbtbumpfee used to return a PSBT without the payment, which had moved into the dropped MWEB part.
        self.check_refused(wallet, wallet.psbtbumpfee, txid, {'fee_rate': 100}, message="Unable to create transaction. " + NO_MWEB_ERROR)
        bumped = wallet.bumpfee(txid, {'fee_rate': 100})['txid']
        assert bumped in node.getrawmempool()
        assert_equal(sum(1 for txin in wallet.gettransaction(txid=bumped, verbose=True)['decoded']['vin'] if txin['ismweb']), 1)
        node.generate(1)
        assert_equal(wallet.gettransaction(bumped)['confirmations'], 1)


if __name__ == '__main__':
    RPCFundRawTransactionMWEBTest().main()
