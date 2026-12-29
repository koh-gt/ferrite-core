#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that an encrypted wallet does not store the keys that spend its MWEB coins, and can spend all of them.

A wallet that is not encrypted stores that key with each coin. An encrypted
wallet calculates it from the private key of the coin's address when it builds
a payment. The address can come from an earlier HD seed of the wallet, which
gets a new one with sethdseed.
"""
import os

from test_framework.bdb import BTREE_LEAF, PAGESIZE, dump_leaf_page, extract_kv_pairs
from test_framework.fec_util import setup_mweb_chain
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

COIN_RECORD = b'\x09mweb_coin'
# The start of a private key that is not encrypted, as a wallet stores it (see CKey::GetPrivKey())
UNENCRYPTED_KEY = bytes.fromhex('3081d30201010420')


def has_spend_key(coin):
    """Whether a stored coin holds its spend key: a flag after the version (one byte) and the address index (varint)."""
    pos = 1
    while coin[pos] & 0x80:
        pos += 1
    return coin[pos + 1] == 1


class MWEBWalletSpendKeysTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def connect_to_wallets(self):
        self.miner = self.nodes[0].get_wallet_rpc(self.default_wallet_name)
        self.wallet = self.nodes[0].get_wallet_rpc('spender')

    def stored_coins(self):
        """The MWEB coins in a backup of the wallet, by output ID."""
        path = os.path.join(self.options.tmpdir, 'backup.dat')
        self.wallet.backupwallet(path)
        coins = {}
        with open(path, 'rb') as f:
            for page in iter(lambda: f.read(PAGESIZE), b''):
                # The header of a page ends with its type. A record that is larger than a page has pages of other types.
                if page[25] == BTREE_LEAF:
                    records = extract_kv_pairs(dump_leaf_page(page))
                    coins.update({key[len(COIN_RECORD):]: value for key, value in records.items() if key.startswith(COIN_RECORD)})
        return coins

    def wallet_path(self, *names):
        return os.path.join(self.nodes[0].datadir, self.chain, 'wallets', *names)

    def files_hold_unencrypted_key(self, wallet_name='spender'):
        """Whether a file in the wallet's directory holds a private key that is not encrypted, also outside a record."""
        found = False
        for directory, _, names in os.walk(self.wallet_path(wallet_name)):
            for name in names:
                with open(os.path.join(directory, name), 'rb') as f:
                    found = found or UNENCRYPTED_KEY in f.read()
        return found

    def receive(self, amount, address=None):
        """The wallet receives a coin at the address, or else at a new MWEB address, in a block."""
        balance = self.wallet.getbalance()
        self.miner.sendtoaddress(address or self.wallet.getnewaddress(address_type='mweb'), amount)
        self.nodes[0].generate(1)
        assert_equal(self.wallet.getbalance(), balance + amount)

    def check_no_spend_keys(self, count):
        coins = self.stored_coins()
        assert_equal(len(coins), count)
        assert not any(has_spend_key(coin) for coin in coins.values())

    def run_test(self):
        node = self.nodes[0]
        setup_mweb_chain(node)
        node.createwallet(wallet_name='spender', descriptors=False)
        self.connect_to_wallets()

        self.log.info("A wallet that is not encrypted stores the key with the coin")
        self.receive(1)
        self.receive(2)
        coins = self.stored_coins()
        assert_equal(len(coins), 2)
        assert all(has_spend_key(coin) for coin in coins.values())
        assert self.files_hold_unencrypted_key()

        self.log.info("Encrypting the wallet removes the keys, and it stores none for a coin that it receives while locked")
        assert "Warning" not in self.wallet.encryptwallet('passphrase')
        assert not self.files_hold_unencrypted_key()
        self.check_no_spend_keys(2)
        self.wallet.walletpassphrase('passphrase', 6000)
        address = self.wallet.getnewaddress(address_type='mweb')
        self.wallet.walletlock()
        self.receive(3, address)
        self.check_no_spend_keys(3)
        assert_raises_rpc_error(-13, "Please enter the wallet passphrase", self.wallet.sendtoaddress, self.miner.getnewaddress(), 1)

        self.log.info("Nor for coins that it receives or makes while unlocked, with this HD seed or the next one")
        self.wallet.walletpassphrase('passphrase', 6000)
        self.receive(4)
        self.receive(6, self.wallet.getnewaddress())
        self.wallet.sendtoaddress(self.wallet.getnewaddress(address_type='mweb'), 5)  # moves a transparent coin into MWEB
        node.generate(1)
        self.wallet.sethdseed()
        self.receive(7)
        count = len(self.stored_coins())
        self.check_no_spend_keys(count)
        balance = self.wallet.getbalance()

        self.log.info("After a restart the unlocked wallet spends all of its coins in one payment")
        self.restart_node(0)
        with node.assert_debug_log(expected_msgs=['Wallet File Version'], unexpected_msgs=['the file of the encrypted wallet']):
            node.loadwallet('spender')
        self.connect_to_wallets()
        self.check_no_spend_keys(count)
        self.wallet.walletpassphrase('passphrase', 6000)
        assert_equal(self.wallet.getbalance(), balance)
        assert all(utxo['spendable'] for utxo in self.wallet.listunspent())
        txid = self.wallet.sendtoaddress(address=self.miner.getnewaddress(), amount=balance, subtractfeefromamount=True)
        node.generate(1)
        assert_equal(self.wallet.gettransaction(txid)['confirmations'], 1)
        assert_equal(self.wallet.getbalance(), 0)

        self.log.info("If the keys from before the encryption cannot be removed from the file, the user is told until it works")
        node.createwallet(wallet_name='retry', descriptors=False)
        in_the_way = [self.wallet_path('retry', 'wallet.dat.rewrite-{}'.format(i)) for i in range(1, 101)]
        for path in in_the_way:
            os.mkdir(path)
        warning = "can still hold private keys that are not encrypted, because removing them did not work"
        assert warning in node.get_wallet_rpc('retry').encryptwallet('passphrase')
        assert_raises_rpc_error(-15, "running with an encrypted wallet", node.get_wallet_rpc('retry').encryptwallet, 'passphrase')
        node.unloadwallet('retry')
        assert warning in node.loadwallet('retry')['warning']
        assert self.files_hold_unencrypted_key('retry')
        node.unloadwallet('retry')
        for path in in_the_way:
            os.rmdir(path)
        assert_equal(node.loadwallet('retry')['warning'], '')
        assert not self.files_hold_unencrypted_key('retry')


if __name__ == '__main__':
    MWEBWalletSpendKeysTest().main()
