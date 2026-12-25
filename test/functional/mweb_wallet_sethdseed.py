#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test MWEB coins of a wallet whose HD seed is replaced with sethdseed.

A wallet with MWEB keys can get a new seed only with a new key pool: its old pool holds MWEB keys of the old seed, and
the addresses made from them would combine both seeds, so that the wallet could not spend coins sent to them. With a new
seed the wallet spends the MWEB coins that it received before, also when it was encrypted and locked when they arrived,
and receives and spends at its new MWEB addresses. It no longer recognises the MWEB addresses that it gave out before.
"""
from decimal import Decimal

from test_framework.fec_util import setup_mweb_chain
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

KEY_POOL = 5
PASSPHRASE = 'passphrase'


class MWEBWalletSethdseedTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1
        # The test framework's key pool of 1 would hide the mixed addresses that newkeypool false makes.
        self.extra_args = [['-keypool=%d' % KEY_POOL]]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def spend(self, wallet, amount):
        """Spend from the wallet; the payment must be mined."""
        node = self.nodes[0]
        txid = wallet.sendtoaddress(self.miner.getnewaddress(), amount)
        node.generate(1)
        assert_equal(wallet.gettransaction(txid)['confirmations'], 1)

    def check(self, name, encrypted):
        node = self.nodes[0]
        node.createwallet(wallet_name=name, descriptors=False, passphrase=PASSPHRASE if encrypted else '')
        wallet = node.get_wallet_rpc(name)
        if encrypted:
            wallet.walletpassphrase(PASSPHRASE, 600)
        old_address = wallet.getnewaddress(address_type='mweb')
        if encrypted:
            # The coin arrives while the wallet is locked.
            wallet.walletlock()
        self.miner.sendtoaddress(old_address, 3)
        node.generate(1)
        if encrypted:
            wallet.walletpassphrase(PASSPHRASE, 600)
        seed = wallet.getwalletinfo()['hdseedid']

        self.log.info("%s: a new seed that keeps the key pool is refused and changes nothing" % name)
        assert_raises_rpc_error(-4, "Cannot keep the keypool when replacing the HD seed of an MWEB-enabled wallet",
                                wallet.sethdseed, False)
        assert_equal(wallet.getwalletinfo()['hdseedid'], seed)

        self.log.info("%s: with a new key pool the wallet gets the new seed and spends the coin of before" % name)
        wallet.sethdseed()
        assert wallet.getwalletinfo()['hdseedid'] != seed
        assert_equal(wallet.getbalance(), 3)
        self.spend(wallet, Decimal('2'))

        self.log.info("%s: its new MWEB address receives and spends; the one of before is no longer its own" % name)
        new_address = wallet.getnewaddress(address_type='mweb')
        assert_equal(wallet.getaddressinfo(new_address)['hdseedid'], wallet.getwalletinfo()['hdseedid'])
        self.miner.sendtoaddress(new_address, 4)
        node.generate(1)
        self.spend(wallet, Decimal('4.5'))
        assert_equal(wallet.getaddressinfo(old_address)['ismine'], False)

    def run_test(self):
        node = self.nodes[0]
        setup_mweb_chain(node)
        self.miner = node.get_wallet_rpc(self.default_wallet_name)
        self.check('plain', encrypted=False)
        self.check('encrypted', encrypted=True)


if __name__ == '__main__':
    MWEBWalletSethdseedTest().main()
