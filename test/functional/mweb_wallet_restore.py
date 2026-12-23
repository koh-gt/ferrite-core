#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that a wallet restored from its seed knows which of its MWEB coins were spent.

A wallet restored from its seed and rescanned finds its MWEB coins in blocks, without the transactions that
created them, and it finds their spends in blocks as well. It must show the balances and unspent coins of the
original wallet, keep that view when it is loaded again, and spend its coins in transactions that nodes
accept. The same holds for a wallet that sees a coin and its spend only in blocks while it follows the chain,
also where one block holds both the coin and its spend.
Both unencrypted and encrypted wallets are tested. The wallet file must keep such a spend in a record of its
own type, next to the receipt of the coin; removeprunedfunds removes the spend with its record, and a rescan
records it again. Only legacy wallets hold MWEB coins: createwallet refuses descriptor wallets.

The wallets are restored with sethdseed in a blank wallet, which must give them their MWEB keys at once. One
also imports the dump of the original wallet: it then holds keys that its seed gives again later, and every
key that it derives after them must be stored with its own derivation path, so that the wallet is loaded
without a warning and keeps its MWEB keys.
"""

from decimal import Decimal
import os
import re

from test_framework.bdb import dump_bdb_kv
from test_framework.test_framework import BitcoinTestFramework
from test_framework.fec_util import setup_mweb_chain
from test_framework.util import assert_equal, assert_raises_rpc_error
from test_framework.wallet_util import get_generate_key

PASSPHRASE = 'passphrase'
WALLETS = ('restored', 'encrypted', 'watcher')


class MWEBWalletRestoreTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 2
        # Enough addresses ahead for a restored wallet to find every coin of the original one.
        self.extra_args = [['-keypool=100'], ['-keypool=100']]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def seeded_wallet(self, node, name, seed, passphrase=''):
        """A legacy wallet with the given HD seed, locked if it has a passphrase. It is not loaded again: the seed
        gives it its MWEB keys at once."""
        node.createwallet(wallet_name=name, descriptors=False, blank=True, passphrase=passphrase)
        wallet = node.get_wallet_rpc(name)
        if passphrase:
            wallet.walletpassphrase(passphrase, 600)
        wallet.sethdseed(True, seed.privkey)
        if passphrase:
            wallet.walletlock()
        return wallet

    def state(self, wallet):
        """Balances and unspent coins."""
        unspent = sorted((coin['amount'], coin['confirmations'], coin['address']) for coin in wallet.listunspent(minconf=0))
        return {
            'balance': wallet.getbalance(),
            'balances': wallet.getbalances()['mine'],
            'unspent': unspent,
        }

    def check_copies(self, wallets):
        """Every copy of the wallet shows the balances and coins of the original."""
        expected = self.state(self.original)
        assert len(expected['unspent']) > 0
        for wallet in wallets:
            assert_equal(self.state(wallet), expected)

    def check_records(self, name):
        """The entry for a spend that the wallet found only in a block, of a coin whose receipt it also knows only
        from a block, has a hash of its own and is kept in a record of its own type. Every other entry is kept in
        a transaction record. The file is read directly, which only works while it holds no large transaction.
        Returns the number of such spends."""
        node = self.nodes[1]
        wallet = node.get_wallet_rpc(name)
        entries = {entry['txid']: entry for entry in wallet.listwallettransactions()}
        assert_equal(len(entries), wallet.getwalletinfo()['txcount'])
        receipts = {entry['partial_mweb']['received']['output_id'] for entry in entries.values()
                    if 'received' in entry.get('partial_mweb', {})}
        expected = {}
        for txid, entry in entries.items():
            spent = entry.get('partial_mweb', {}).get('spent')
            if spent is not None and spent['output_id'] in receipts:
                assert txid != spent['output_id']
                expected[txid] = 'mweb_spend'
            else:
                expected[txid] = 'tx'

        wallet.unloadwallet()
        records = {}
        for key in dump_bdb_kv(os.path.join(node.datadir, self.chain, 'wallets', name, self.wallet_data_filename)):
            kind = key[1:1 + key[0]].decode()
            if kind in ('tx', 'mweb_spend'):
                records[key[1 + key[0]:][::-1].hex()] = kind
        node.loadwallet(name)
        assert_equal(records, expected)
        return list(expected.values()).count('mweb_spend')

    def mweb_inputs(self, wallet, txid):
        return sum(1 for txin in wallet.gettransaction(txid=txid, verbose=True)['decoded']['vin'] if txin['ismweb'])

    def send(self, wallet, amount):
        """Send from the wallet, see the transaction reach the other node and get into a block. Returns the
        number of MWEB inputs."""
        node = self.nodes[0]
        txid = wallet.sendtoaddress(self.funder.getnewaddress(address_type='mweb'), amount)
        self.sync_mempools()
        assert txid in node.getrawmempool()
        node.generate(1)
        self.sync_all()
        assert_equal(wallet.gettransaction(txid)['confirmations'], 1)
        return self.mweb_inputs(wallet, txid)

    def restart_restore_node(self):
        """Restart the node of the restored wallets and load them. The encrypted wallet stays locked."""
        node = self.nodes[1]
        self.restart_node(1)
        self.connect_nodes(0, 1)
        for name in WALLETS:
            if os.path.isdir(os.path.join(node.datadir, self.chain, 'wallets', name)):
                node.loadwallet(name)
        return [node.get_wallet_rpc(name) for name in WALLETS]

    def dumped_key_indexes(self, wallet, name):
        """Dump the wallet. Returns, for each chain of an HD seed, the indexes of the keys that the dump lists with
        a derivation path. Every path must be that of one key: m/0'/<chain>'/<index>', or x/<index> for MWEB."""
        dump = os.path.join(self.options.tmpdir, name)
        wallet.dumpwallet(dump)
        with open(dump, encoding='utf8') as dump_file:
            paths = re.findall(r' hdkeypath=(\S+)', dump_file.read())
        indexes = {'external': set(), 'internal': set(), 'mweb': set()}
        for path in paths:
            match = re.fullmatch(r"m/0'/([01])'/(\d+)'|x/(\d+)", path)
            assert match, "%s is not the derivation path of one key" % path
            if match.group(3) is not None:
                chain, index = 'mweb', match.group(3)
            else:
                chain, index = ('external', 'internal')[int(match.group(1))], match.group(2)
            assert int(index) not in indexes[chain]
            indexes[chain].add(int(index))
        return dump, indexes

    def test_seed_and_dump(self, seed):
        self.log.info("Restore it from its seed and its dump, which holds keys that the seed gives again later")
        node = self.nodes[1]
        key_pool = 100
        # The original wallet has handed out addresses, so the key pool in its dump reaches further than the key
        # pool of a new wallet with the same seed.
        used = [self.original.getnewaddress(address_type='bech32') for _ in range(3)]
        used += [self.original.getrawchangeaddress(address_type='bech32') for _ in range(2)]
        dump, original_keys = self.dumped_key_indexes(self.original, 'original.dump')
        for chain in original_keys:
            assert max(original_keys[chain]) >= key_pool + 2
        wallet = self.seeded_wallet(node, 'dumped', seed)
        wallet.importwallet(dump)
        self.check_copies([wallet])
        # With an address of each chain taken, the wallet derives the next key of each chain for its key pool. The
        # keys of the dump come first: the wallet has them already and skips them.
        taken = [wallet.getnewaddress(address_type='bech32'), wallet.getrawchangeaddress(address_type='bech32'),
                 wallet.getnewaddress(address_type='mweb')]
        wallet.keypoolrefill()
        for address in used + taken:
            assert_equal(wallet.getaddressinfo(address)['ismine'], True)
        # Derived from the seed: the first key pool of each chain (and the MWEB keys for change and peg-ins before
        # it), and keys after those of the dump: one for the address of each chain taken above, and for MWEB one more
        # for each of the four MWEB addresses of the original wallet that received a coin (10, 3, 2 and 5). The rescan
        # of importwallet finds those coins, their keys are used, and the key pool is topped up after the dump's keys.
        # Each key is stored with its own path.
        _, keys = self.dumped_key_indexes(wallet, 'dumped.dump')
        assert_equal(keys['external'], set(range(key_pool)) | {max(original_keys['external']) + 1})
        assert_equal(keys['internal'], set(range(key_pool)) | {max(original_keys['internal']) + 1})
        after_dump = max(original_keys['mweb']) + 1
        assert_equal(keys['mweb'], set(range(2 + key_pool)) | set(range(after_dump, after_dump + 4 + 1)))

        self.log.info("It is loaded again without a warning, and receives and spends MWEB coins")
        wallet.unloadwallet()
        assert_equal(node.loadwallet('dumped')['warning'], '')
        assert_equal(wallet.getaddressinfo(taken[2])['ismine'], True)
        self.check_copies([wallet])
        self.funder.sendtoaddress(self.original.getnewaddress(address_type='mweb'), 1)
        self.nodes[0].generate(1)
        self.sync_all()
        self.check_copies([wallet])
        self.send(wallet, Decimal('0.5'))
        self.check_copies([wallet])
        wallet.unloadwallet()

    def run_test(self):
        node, restore_node = self.nodes
        setup_mweb_chain(node)
        self.sync_all()
        self.funder = node.get_wallet_rpc(self.default_wallet_name)
        seed = get_generate_key()

        self.log.info("Fund a wallet with MWEB coins and spend some of them")
        self.original = self.seeded_wallet(node, 'original', seed)
        self.funder.sendtoaddress(self.original.getnewaddress(address_type='mweb'), 10)
        self.funder.sendtoaddress(self.original.getnewaddress(address_type='mweb'), 3)
        node.generate(1)
        self.original.sendtoaddress(self.funder.getnewaddress(address_type='mweb'), 4)
        node.generate(1)
        # A peg-out spends MWEB coins as well.
        self.original.sendtoaddress(self.funder.getnewaddress(address_type='bech32'), 7)
        node.generate(1)
        self.funder.sendtoaddress(self.original.getnewaddress(address_type='mweb'), 2)
        node.generate(1)
        self.sync_all()
        # Left: the change of the peg-out and the last coin.
        assert_equal(len(self.original.listunspent()), 2)

        self.log.info("Restore it from its seed, unencrypted and encrypted, and rescan")
        restored = self.seeded_wallet(restore_node, 'restored', seed)
        encrypted = self.seeded_wallet(restore_node, 'encrypted', seed, PASSPHRASE)
        for wallet in (restored, encrypted):
            assert_equal(self.state(wallet), {
                'balance': 0,
                'balances': {'trusted': 0, 'untrusted_pending': 0, 'immature': 0},
                'unspent': [],
            })
        restored.rescanblockchain()
        self.check_copies([restored])
        # The encrypted wallet is locked: it rescans with the keys it has without the passphrase.
        assert_equal(encrypted.getwalletinfo()['unlocked_until'], 0)
        encrypted.rescanblockchain()
        self.check_copies([encrypted])
        encrypted.walletpassphrase(PASSPHRASE, 600)
        self.check_copies([restored, encrypted])

        self.log.info("The wallet file keeps the spends that the rescan found next to the receipts")
        # The coins of 10 and 3 and the change of 5.999961 were spent, and the wallet knows them from blocks only.
        assert_equal(self.check_records('restored'), 3)
        assert_equal(self.check_records('encrypted'), 3)

        self.log.info("removeprunedfunds removes such a spend with its record, and a rescan records it again")
        spend = next(entry for entry in restored.listwallettransactions()
                     if 'spent' in entry.get('partial_mweb', {}) and entry['amount'] == -10)
        restored.removeprunedfunds(spend['txid'])
        assert_equal(self.check_records('restored'), 2)
        assert spend['txid'] not in [entry['txid'] for entry in restored.listwallettransactions()]
        # The coin of 10 shows as unspent again.
        assert_equal(restored.getbalance(), self.original.getbalance() + 10)
        assert Decimal('10') in [coin['amount'] for coin in restored.listunspent()]
        restored.rescanblockchain()
        assert_equal(self.check_records('restored'), 3)
        assert_equal(restored.gettransaction(spend['txid'])['partial_mweb'], spend['partial_mweb'])
        self.check_copies([restored])

        self.log.info("The restored wallets keep that view when they are loaded again and after a restart")
        restored, encrypted, _ = self.restart_restore_node()
        assert_equal(encrypted.getwalletinfo()['unlocked_until'], 0)
        self.check_copies([restored, encrypted])
        encrypted.walletpassphrase(PASSPHRASE, 600)

        self.log.info("The restored wallets spend their coins in transactions that nodes accept")
        # More than either coin, so the transaction spends both.
        assert_equal(self.send(restored, Decimal('2.5')), 2)
        self.check_copies([restored, encrypted])
        self.send(encrypted, Decimal('1'))
        self.check_copies([restored, encrypted])

        self.log.info("A wallet that sees a coin and its spend only in blocks while it follows the chain")
        # Restored only now, this wallet knows every coin from blocks only, so its file can be read below.
        watcher = self.seeded_wallet(restore_node, 'watcher', seed)
        watcher.rescanblockchain()
        wallets = [restored, encrypted, watcher]
        self.check_copies(wallets)
        spends = self.check_records('watcher')
        self.disconnect_nodes(0, 1)
        self.funder.sendtoaddress(self.original.getnewaddress(address_type='mweb'), 5)
        node.generate(1)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        # Reading the balances makes the wallets cache them in the entries that received the coins; the
        # block with the spend must update them.
        self.check_copies(wallets)
        self.disconnect_nodes(0, 1)
        txid = self.original.sendtoaddress(self.funder.getnewaddress(address_type='mweb'), Decimal('5.2'))
        node.generate(1)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        self.check_copies(wallets)
        # The coin of 5 and at least one more, which the watcher also knows from a block only.
        inputs = self.mweb_inputs(self.original, txid)
        assert inputs > 1
        spends += inputs
        assert_equal(self.check_records('watcher'), spends)

        self.log.info("They see a coin for the first time in the block that also spends it")
        # The encrypted copy is locked, as after a restart: it finds coins and spends without the passphrase.
        encrypted.walletlock()
        balance = self.original.getbalance()
        # The original wallet has one coin, so the second of two payments in a row spends the change of the first.
        assert_equal(len(self.original.listunspent()), 1)
        self.disconnect_nodes(0, 1)
        first, second = [self.original.sendtoaddress(self.funder.getnewaddress(address_type='mweb'), Decimal('0.01')) for _ in range(2)]
        created = {txout['output_id'] for txout in self.original.gettransaction(txid=first, verbose=True)['decoded']['vout'] if txout['ismweb']}
        spent = {txin['output_id'] for txin in self.original.gettransaction(txid=second, verbose=True)['decoded']['vin']}
        assert_equal(len(created & spent), 1)
        # One block holds both payments. The other node was not connected when they were sent, so its wallets
        # learn of them from that block.
        block_hash = node.generate(1)[0]
        assert_equal([self.original.gettransaction(txid)['blockhash'] for txid in (first, second)], [block_hash] * 2)
        self.connect_nodes(0, 1)
        self.sync_blocks()
        self.check_copies(wallets)
        # Two more spends that the watcher knows from a block only: of the coin that the first payment spent, and
        # of the change of the first payment.
        spends += 2
        assert_equal(self.check_records('watcher'), spends)
        # Without that block the copies have the coin that the first payment spent, and no change of either
        # payment. With the block again they agree with the original wallet.
        restore_node.invalidateblock(block_hash)
        for wallet in wallets:
            assert_equal(wallet.getbalance(), balance)
            assert_equal(len(wallet.listunspent()), 1)
        restore_node.reconsiderblock(block_hash)
        self.check_copies(wallets)
        assert_equal(self.check_records('watcher'), spends)
        # A rescan finds the same coins and spends, and adds no record.
        for wallet in wallets:
            wallet.rescanblockchain()
        self.check_copies(wallets)
        assert_equal(self.check_records('watcher'), spends)

        self.log.info("All of them keep that view after a restart and can spend")
        wallets = self.restart_restore_node()
        restored, encrypted, watcher = wallets
        encrypted.walletpassphrase(PASSPHRASE, 600)
        self.check_copies(wallets)
        self.send(watcher, Decimal('0.2'))
        self.check_copies(wallets)

        self.test_seed_and_dump(seed)

        self.log.info("Descriptor wallets cannot be created, so they hold no MWEB coins")
        assert_raises_rpc_error(-4, "Descriptor wallets not supported.", restore_node.createwallet, wallet_name='descriptors', descriptors=True)


if __name__ == '__main__':
    MWEBWalletRestoreTest().main()
