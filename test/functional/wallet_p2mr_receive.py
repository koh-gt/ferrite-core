#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test the wallet's own P2MR addresses (BIP 360): when it gives them out, and what it does with their coins.

The p2mr deployment signals from block 288 (-vbparams) and is locked in from block 432; the rules apply from block 576.
In the blocks before that one anyone can spend a P2MR output. So the wallet gives out no P2MR address, neither for
receiving nor for change, and an output that pays the P2MR address of one of its keys does not count as its own. Both
work once the rules have applied to 10 blocks, so that no short reorganisation brings back a block without the rules. That
needs no restart, and a longer reorganisation takes both back.

The address of a key has a script tree with one leaf, <32-byte x-only key> OP_CHECKSIG. This test builds the tree
itself. The keys come from the seed and the key pool like those of the other addresses, so a wallet that is restored
from an old backup or from its seed finds the coins again.

Tested with such coins: balances and history, spending with and without the fee taken off, each kind of change, bumpfee,
PSBTs, also with a watch-only wallet that funds and another one that signs, an encrypted wallet, the export and import
of keys, payments into and out of MWEB, and coinbase outputs.
"""

from decimal import Decimal
import os
import re

from test_framework.address import program_to_witness
from test_framework.fec_util import setup_mweb_chain
from test_framework.key import compute_xonly_pubkey
from test_framework.messages import CTransaction, FromHex
from test_framework.script import CScript, OP_CHECKSIG, p2mr_construct
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_fee_amount, assert_greater_than, assert_raises_rpc_error
from test_framework.wallet_util import bytes_to_wif, get_generate_key

START_HEIGHT = 288
ACTIVATION_HEIGHT = START_HEIGHT + 2 * 144
WALLET_HEIGHT = ACTIVATION_HEIGHT + 9  # the lowest height of the tip at which the wallet gives out P2MR addresses
NOT_YET = "P2MR addresses are not available until the p2mr soft fork has been active for 10 blocks, because anyone can spend coins sent to one before it is active"
NO_KEYS = "P2MR addresses are not available in a wallet without private keys"
PASSPHRASE = "passphrase"
FEE_RATE = Decimal("0.001")

# A key of this test only, whose P2MR address is paid before the rules apply.
EARLY_KEY = bytes.fromhex("5f" * 32)


def key_tree(xonly_pubkey):
    return p2mr_construct([("key", CScript([xonly_pubkey, OP_CHECKSIG]))])


class WalletP2MRReceiveTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 2
        deployment = "-vbparams=p2mr:0:0:{}:99999999".format(START_HEIGHT)
        # Replacements are relayed only with -mempoolreplacement.
        common = [deployment, "-keypool=20", "-mempoolreplacement=1", "-paytxfee={}".format(FEE_RATE)]
        self.extra_args = [common, common + ["-addresstype=p2mr", "-changetype=p2mr"]]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def new_wallet(self, name, node=0, **options):
        self.nodes[node].createwallet(wallet_name=name, descriptors=False, **options)
        return self.nodes[node].get_wallet_rpc(name)

    def mine(self, blocks=1):
        self.nodes[0].generate(blocks)
        self.sync_all()

    def pay(self, address, amount):
        """Pay from the funded wallet and mine the payment."""
        txid = self.funds.sendtoaddress(address, amount)
        self.sync_mempools()
        self.mine()
        return txid

    def p2mr_active(self):
        return self.nodes[0].getblockchaininfo()['softforks']['p2mr']['active']

    def check_witness(self, wallet, tx_hex, address, size=64):
        """Each input that spends the address has the signature, the leaf of the address's key and a control block of
        one byte as its witness, and nothing else. Return the number of such inputs."""
        info = wallet.getaddressinfo(address)
        leaf = key_tree(bytes.fromhex(info['pubkey'])[1:]).leaves["key"]
        found = 0
        tx = FromHex(CTransaction(), tx_hex)
        for i, txin in enumerate(tx.vin):
            stack = tx.wit.vtxinwit[i].scriptWitness.stack
            if len(stack) != 3 or stack[1] != leaf.script:
                continue
            assert_equal((len(stack[0]), stack[2], txin.scriptSig), (size, b'\xc1', b''))
            found += 1
        return found

    def run_test(self):
        node = self.nodes[0]
        self.funds = node.get_wallet_rpc(self.default_wallet_name)
        self.other = self.nodes[1].get_wallet_rpc(self.default_wallet_name)

        setup_mweb_chain(node)
        self.sync_all()
        assert_equal(node.getblockchaininfo()['softforks']['p2mr']['bip8']['status'], 'locked_in')
        self.test_before_activation()

        self.log.info("The rules apply from block {}: addresses are available when block {} is the tip".format(ACTIVATION_HEIGHT, WALLET_HEIGHT))
        for height in (ACTIVATION_HEIGHT - 2, ACTIVATION_HEIGHT - 1, WALLET_HEIGHT - 1):
            self.mine(height - node.getblockcount())
            assert_equal(self.p2mr_active(), height >= ACTIVATION_HEIGHT - 1)
            assert_raises_rpc_error(-4, NOT_YET, self.funds.getnewaddress, "", "p2mr")
            assert_raises_rpc_error(-4, NOT_YET, self.other.getnewaddress)
            assert_raises_rpc_error(-4, NOT_YET, self.funds.send, outputs={self.funds.getnewaddress(): 1}, options={"change_type": "p2mr"})
            self.check_early_output(active=False)
        self.mine()
        self.check_early_output(active=True)

        self.test_address()
        self.test_receive_and_spend()
        self.test_change()
        self.test_avoid_reuse()
        self.test_psbt()
        self.test_encrypted()
        self.test_keys()
        self.test_mweb()
        self.test_restore()
        self.test_reorg()

    def test_before_activation(self):
        self.log.info("Before the rules apply the wallet gives out no P2MR address")
        node = self.nodes[0]
        before = self.funds.getwalletinfo()['keypoolsize']
        for call in (lambda: self.funds.getnewaddress("", "p2mr"), lambda: self.funds.getnewaddress(address_type="p2mr"),
                     lambda: self.funds.getrawchangeaddress("p2mr"), lambda: self.other.getnewaddress()):
            assert_raises_rpc_error(-4, NOT_YET, call)
        assert_equal(self.funds.getwalletinfo()['keypoolsize'], before)
        raw = node.createrawtransaction([], {self.funds.getnewaddress(): 1})
        assert_raises_rpc_error(-4, NOT_YET, self.funds.fundrawtransaction, raw, {"change_type": "p2mr"})
        assert_raises_rpc_error(-4, NOT_YET, self.funds.walletcreatefundedpsbt, [], {self.funds.getnewaddress(): 1}, 0, {"change_type": "p2mr"})
        assert_raises_rpc_error(-4, NOT_YET, self.funds.send, outputs={self.funds.getnewaddress(): 1}, options={"change_type": "p2mr"})
        assert_raises_rpc_error(-5, "P2MR address type not supported for multi-sig", self.other.addmultisigaddress, 1, [get_generate_key().pubkey])
        assert_raises_rpc_error(-5, "P2MR address type not supported for multi-sig", node.createmultisig, 1, [get_generate_key().pubkey], "p2mr")

        self.log.info("With -addresstype=p2mr -changetype=p2mr the other types work, and change is bech32 until then")
        address = self.other.getnewaddress("", "bech32")
        assert_equal(self.other.getaddressinfo(address)['witness_version'], 0)
        assert_equal(self.other.getaddressinfo(self.other.getrawchangeaddress())['witness_version'], 0)
        self.pay(address, 5)
        txid = self.other.sendtoaddress(self.funds.getnewaddress("", "legacy"), 1)
        change = [out for out in self.other.gettransaction(txid=txid, verbose=True)['decoded']['vout'] if out['value'] > 1]
        assert_equal([out['scriptPubKey']['type'] for out in change], ['witness_v0_keyhash'])
        self.sync_mempools()

        self.log.info("An output that pays the P2MR address of a key of the wallet does not count as its own")
        self.early = self.new_wallet("early", blank=True)
        self.early.importprivkey(bytes_to_wif(EARLY_KEY), "early")
        tree = key_tree(compute_xonly_pubkey(EARLY_KEY)[0])
        self.early_address = program_to_witness(2, tree.merkle_root)
        assert self.early_address not in self.early.getaddressesbylabel("early")
        assert_equal(len(self.early.getaddressesbylabel("early")), 3)
        # The wallet has this transaction because it also pays another address of the same key.
        bech32 = next(a for a in self.early.getaddressesbylabel("early") if a.startswith("rfec1q"))
        coin = next(u for u in self.funds.listunspent() if u['amount'] > 5 and u['spendable'] and 'txid' in u and 'vout' in u)
        raw = node.createrawtransaction([{'txid': coin['txid'], 'vout': coin['vout']}],
                                        {self.early_address: 2, bech32: 1, self.funds.getnewaddress(): coin['amount'] - 3 - Decimal("0.01")})
        signed = self.funds.signrawtransactionwithwallet(raw)
        assert_equal(signed['complete'], True)
        node.sendrawtransaction(signed['hex'])
        self.mine()
        self.check_early_output(active=False)

    def check_early_output(self, active):
        info = self.early.getaddressinfo(self.early_address)
        assert_equal((info['ismine'], info['iswatchonly']), (active, False))
        assert_equal(self.early.getbalance(), 3 if active else 1)
        assert_equal(sorted(coin['amount'] for coin in self.early.listunspent()), [1, 2] if active else [1])

    def test_address(self):
        self.log.info("The address is the one-leaf script tree of a key of the wallet")
        assert_raises_rpc_error(-4, "This wallet has no available keys", self.new_wallet("empty", disable_private_keys=True).getnewaddress, "", "p2mr")
        for wallet, args in ((self.funds, ("label", "p2mr")), (self.other, ("label",)), (self.other, ())):
            address = wallet.getnewaddress(*args)
            assert address.startswith("rfec1z")
            info = wallet.getaddressinfo(address)
            pubkey = bytes.fromhex(info['pubkey'])
            tree = key_tree(pubkey[1:])
            assert_equal(info['scriptPubKey'], tree.scriptPubKey.hex())
            assert_equal(address, program_to_witness(2, tree.merkle_root))
            assert_equal((info['witness_version'], info['witness_program']), (2, tree.merkle_root.hex()))
            assert_equal((info['ismine'], info['solvable'], info['iswatchonly'], info['ischange']), (True, True, False, False))
            assert_equal(info['labels'], [args[0] if args else ""])
            assert re.fullmatch(r"m/0'/0'/\d+'", info['hdkeypath']), info['hdkeypath']
            assert address not in (wallet.getnewaddress(*args), wallet.getrawchangeaddress("p2mr"))
        change = self.funds.getrawchangeaddress("p2mr")
        info = self.funds.getaddressinfo(change)
        assert change.startswith("rfec1z") and info['ismine'] and info['ischange']
        assert info['hdkeypath'].startswith("m/0'/1'/")
        # Without -changetype=p2mr change stays bech32, with it it is P2MR now
        assert self.funds.getrawchangeaddress().startswith("rfec1q")
        assert self.other.getrawchangeaddress().startswith("rfec1z")
        # The other wallet of this node, and the wallet of another node, know nothing of the address
        for wallet in (self.early, self.other):
            info = wallet.getaddressinfo(change)
            assert_equal((info['ismine'], info['solvable'], 'pubkey' in info), (False, False, False))

        self.log.info("A wallet without private keys gives out none, also with public keys in its key pool")
        watch = self.nodes[0].get_wallet_rpc("empty")
        key = get_generate_key()
        result = watch.importmulti([{"desc": self.nodes[0].getdescriptorinfo("wpkh({})".format(key.pubkey))['descriptor'], "timestamp": "now", "keypool": True, "watchonly": True}])
        assert_equal(result[0]['success'], True)
        assert_raises_rpc_error(-4, NO_KEYS, watch.getnewaddress, "", "p2mr")
        assert_equal(watch.getnewaddress("", "bech32"), key.p2wpkh_addr)

    def test_receive_and_spend(self):
        self.log.info("Coins paid to a P2MR address: balances and history")
        node = self.nodes[0]
        wallet = self.new_wallet("p2mr")
        first, second = wallet.getnewaddress("first", "p2mr"), wallet.getnewaddress("second", "p2mr")
        txid = self.funds.sendtoaddress(first, 10)
        self.sync_mempools()  # also waits until the wallets of the node have seen the transaction
        assert_equal(wallet.getbalances()['mine']['untrusted_pending'], 10)
        assert_equal([(coin['address'], coin['spendable'], coin['solvable'], coin['label']) for coin in wallet.listunspent(minconf=0)], [(first, True, True, "first")])
        self.mine()
        assert_equal(wallet.getbalance(), 10)
        self.pay(second, 5)
        assert_equal(wallet.getbalance(), 15)
        entry = next(entry for entry in wallet.listtransactions() if entry['txid'] == txid)
        assert_equal((entry['category'], entry['address'], entry['amount'], entry['label']), ('receive', first, 10, "first"))
        assert_equal(wallet.getreceivedbyaddress(first), 10)
        assert_equal(wallet.getreceivedbylabel("second"), 5)
        assert_equal({entry['address']: entry['amount'] for entry in wallet.listreceivedbyaddress()}, {first: 10, second: 5})

        self.log.info("... and spending them, with the fee for the size that the transaction has")
        txid = wallet.sendtoaddress(self.funds.getnewaddress(), 12)
        tx = wallet.gettransaction(txid=txid, verbose=True)
        assert_equal((self.check_witness(wallet, tx['hex'], first), self.check_witness(wallet, tx['hex'], second)), (1, 1))
        assert_fee_amount(-tx['fee'], tx['decoded']['vsize'], FEE_RATE)
        self.sync_mempools()  # the other node accepts it as well
        self.mine()
        assert_equal(wallet.gettransaction(txid)['confirmations'], 1)
        assert_equal(wallet.getbalance(), 15 - 12 + tx['fee'])
        everything = wallet.getbalance()
        txid = wallet.sendtoaddress(wallet.getnewaddress("", "p2mr"), everything, "", "", True)
        self.mine()
        assert_equal(wallet.getbalance(), everything + wallet.gettransaction(txid)['fee'])

        self.log.info("bumpfee replaces a transaction with P2MR inputs")
        address = wallet.getnewaddress("", "p2mr")
        self.pay(address, 10)
        coin = wallet.listunspent(addresses=[address])[0]
        sent = wallet.send(outputs={self.funds.getnewaddress(): 3}, options={"inputs": [{'txid': coin['txid'], 'vout': coin['vout']}], "add_inputs": False, "replaceable": True, "change_type": "p2mr"})
        bumped = wallet.bumpfee(sent['txid'])
        assert_equal(self.check_witness(wallet, wallet.gettransaction(bumped['txid'])['hex'], address), 1)
        self.sync_mempools()
        assert_equal(node.getrawmempool(), [bumped['txid']])
        self.mine()

        self.log.info("signrawtransactionwithkey signs with the exported key, with every signature type")
        address = wallet.getnewaddress("", "p2mr")
        self.pay(address, 1)
        coin = wallet.listunspent(addresses=[address])[0]
        raw = node.createrawtransaction([{'txid': coin['txid'], 'vout': coin['vout']}], {self.funds.getnewaddress(): Decimal("0.99")})
        prevtx = {'txid': coin['txid'], 'vout': coin['vout'], 'scriptPubKey': coin['scriptPubKey'], 'amount': 1}
        for sighash in ("ALL", "NONE", "SINGLE", "ALL|ANYONECANPAY", "NONE|ANYONECANPAY", "SINGLE|ANYONECANPAY"):
            signed = node.signrawtransactionwithkey(raw, [wallet.dumpprivkey(address)], [prevtx], sighash)
            assert_equal(signed['complete'], True)
            assert_equal(self.check_witness(wallet, signed['hex'], address, 64 if sighash == "ALL" else 65), 1)
            assert_equal(node.testmempoolaccept([signed['hex']])[0]['allowed'], True)
            assert_equal(wallet.signrawtransactionwithwallet(raw, None, sighash)['hex'], signed['hex'])
        node.sendrawtransaction(signed['hex'])
        self.mine()

        self.log.info("A coinbase output that pays a P2MR address can be spent once it is mature")
        miner = self.new_wallet("miner")
        node.generatetoaddress(1, miner.getnewaddress("", "p2mr"))
        reward = miner.getbalances()['mine']['immature']
        assert_greater_than(reward, 0)
        self.mine(10)
        assert_equal(miner.getbalance(), reward)
        txid = miner.sendtoaddress(self.funds.getnewaddress(), reward, "", "", True)
        self.mine()
        assert_equal(miner.gettransaction(txid)['confirmations'], 1)

    def test_change(self):
        self.log.info("Change goes to a P2MR address when the change type asks for it, and only then")
        node = self.nodes[0]
        wallet = node.get_wallet_rpc("p2mr")
        self.pay(wallet.getnewaddress("", "p2mr"), 20)
        raw = node.createrawtransaction([], {self.funds.getnewaddress(): 1})
        for options, version in (({}, 0), ({"change_type": "p2mr"}, 2), ({"change_type": "bech32"}, 0)):
            funded = wallet.fundrawtransaction(raw, options)
            change = node.decoderawtransaction(funded['hex'])['vout'][funded['changepos']]['scriptPubKey']
            info = wallet.getaddressinfo(change['addresses'][0])
            assert_equal((info['witness_version'], info['ismine'], info['ischange']), (version, True, True))
            assert_equal(change['type'], 'witness_v2_p2mr' if version == 2 else 'witness_v0_keyhash')
        # -changetype=p2mr on the other node
        txid = self.other.sendtoaddress(self.funds.getnewaddress(), 1)
        types = [out['scriptPubKey']['type'] for out in self.other.gettransaction(txid=txid, verbose=True)['decoded']['vout']]
        assert_equal(types.count('witness_v2_p2mr'), 1)
        self.sync_mempools()
        self.mine()

    def test_avoid_reuse(self):
        self.log.info("With avoid_reuse, a coin is marked once a coin of the same key was spent, whatever the type of the address")
        node = self.nodes[0]
        wallet = self.new_wallet("reuse", avoid_reuse=True)
        for spent_type in ("p2mr", "bech32"):
            spent = wallet.getnewaddress("", spent_type)
            pubkey = wallet.getaddressinfo(spent)['pubkey']
            addresses = [node.deriveaddresses(node.getdescriptorinfo(desc.format(pubkey))['descriptor'])[0] for desc in ("pkh({})", "wpkh({})", "sh(wpkh({}))")]
            addresses.append(program_to_witness(2, key_tree(bytes.fromhex(pubkey)[1:]).merkle_root))
            assert spent in addresses
            self.pay(spent, 2)
            assert_equal([coin['reused'] for coin in wallet.listunspent(addresses=addresses)], [False])
            wallet.sendtoaddress(self.funds.getnewaddress(), 2, "", "", True)
            self.mine()
            for address in addresses:
                self.pay(address, 1)
                assert_equal([coin['reused'] for coin in wallet.listunspent(addresses=[address])], [True])
        assert_equal(wallet.getbalances()['mine']['trusted'], 0)
        assert_equal(wallet.getbalances()['mine']['used'], 8)

    def test_psbt(self):
        self.log.info("PSBTs with P2MR inputs")
        node = self.nodes[0]
        signer = self.new_wallet("signer")
        address = signer.getnewaddress("", "p2mr")
        self.pay(address, 4)
        payee = self.funds.getnewaddress()
        psbt = signer.walletcreatefundedpsbt([], {payee: 1})['psbt']
        processed = signer.walletprocesspsbt(psbt)
        assert_equal(processed['complete'], True)
        final = node.finalizepsbt(processed['psbt'])
        assert_equal((final['complete'], self.check_witness(signer, final['hex'], address)), (True, 1))
        assert_equal(node.testmempoolaccept([final['hex']])[0]['allowed'], True)

        self.log.info("... that a watch-only wallet funds and another wallet signs")
        watch = self.new_wallet("watch", node=1, disable_private_keys=True)
        watch.importpubkey(signer.getaddressinfo(address)['pubkey'])
        info = watch.getaddressinfo(address)
        assert_equal((info['ismine'], info['iswatchonly'], info['solvable']), (False, True, True))
        assert_equal(watch.getbalances()['watchonly']['trusted'], 4)
        funded = watch.walletcreatefundedpsbt([], {payee: 1}, 0, {"includeWatching": True, "changeAddress": address})['psbt']
        assert_equal(watch.walletprocesspsbt(funded)['complete'], False)
        analysis = node.analyzepsbt(funded)
        assert_equal((analysis['next'], analysis['inputs'][0]['is_final']), ('signer', False))
        signed = signer.walletprocesspsbt(funded)
        assert_equal(signed['complete'], True)
        final = node.finalizepsbt(signed['psbt'])
        assert_equal(analysis['estimated_vsize'], node.decoderawtransaction(final['hex'])['vsize'])
        node.sendrawtransaction(final['hex'])
        self.mine()

        self.log.info("... and that two wallets sign: a P2MR input is signed when the PSBT has the outputs of all inputs")
        theirs = self.other.getnewaddress()
        self.pay(theirs, 2)
        coins = [signer.listunspent(addresses=[address])[0], self.other.listunspent(addresses=[theirs])[0]]
        created = node.createpsbt([{'txid': coin['txid'], 'vout': coin['vout']} for coin in coins], [{payee: sum(coin['amount'] for coin in coins) - Decimal("0.001")}])
        alone = signer.walletprocesspsbt(created)['psbt']
        assert 'final_scriptwitness' not in node.decodepsbt(alone)['inputs'][0]
        updated = node.utxoupdatepsbt(created)
        parts = [signer.walletprocesspsbt(updated)['psbt'], self.other.walletprocesspsbt(updated)['psbt']]
        for i, part in enumerate(parts):
            assert_equal(['final_scriptwitness' in psbt_input for psbt_input in node.decodepsbt(part)['inputs']], [i == 0, i == 1])
        final = node.finalizepsbt(node.combinepsbt(parts))
        assert_equal(final['complete'], True)
        node.sendrawtransaction(final['hex'])
        self.mine()

    def test_encrypted(self):
        self.log.info("An encrypted wallet receives while it is locked, and spends once it is unlocked")
        wallet = self.new_wallet("encrypted")
        before = wallet.getnewaddress("", "p2mr")
        self.pay(before, 2)
        wallet.encryptwallet(PASSPHRASE)
        after = wallet.getnewaddress("", "p2mr")
        assert_equal([wallet.getaddressinfo(address)['ismine'] for address in (before, after)], [True, True])
        self.pay(after, 3)
        assert_equal(wallet.getbalance(), 5)
        payee = self.funds.getnewaddress()
        assert_raises_rpc_error(-13, "Please enter the wallet passphrase", wallet.sendtoaddress, payee, 4)
        funded = wallet.walletcreatefundedpsbt([], {payee: 4})['psbt']
        assert_equal(wallet.walletprocesspsbt(funded)['complete'], False)
        wallet.unloadwallet()
        self.nodes[0].loadwallet("encrypted")
        assert_equal(wallet.getbalance(), 5)
        wallet.walletpassphrase(PASSPHRASE, 600)
        txid = wallet.sendtoaddress(payee, 4)
        tx = wallet.gettransaction(txid)['hex']
        assert_equal((self.check_witness(wallet, tx, before), self.check_witness(wallet, tx, after)), (1, 1))
        wallet.walletlock()
        self.mine()

    def test_keys(self):
        self.log.info("Coins move with the key: dumpprivkey and importprivkey, dumpwallet and importwallet")
        wallet = self.new_wallet("exported")
        address = wallet.getnewaddress("label of the address", "p2mr")
        self.pay(address, 3)
        by_key = self.new_wallet("by_key", node=1, blank=True)
        by_key.importprivkey(wallet.dumpprivkey(address), "imported")
        assert address in by_key.getaddressesbylabel("imported")
        assert_equal(by_key.getbalance(), 3)
        assert_equal(by_key.listtransactions()[0]['address'], address)

        dump = os.path.join(self.options.tmpdir, "exported.dump")
        wallet.dumpwallet(dump)
        with open(dump, encoding='utf8') as dump_file:
            lines = dump_file.read().splitlines()
        line = next(line for line in lines if address in line)
        assert "label=label%20of%20the%20address" in line, line
        assert_equal(line.split()[0], wallet.dumpprivkey(address))
        by_file = self.new_wallet("by_file", node=1, blank=True)
        by_file.importwallet(dump)
        assert_equal(by_file.getbalance(), 3)
        txid = by_file.sendtoaddress(self.funds.getnewaddress(), 3, "", "", True)
        assert_equal(self.check_witness(by_file, by_file.gettransaction(txid)['hex'], address), 1)
        self.sync_mempools()
        self.mine()

        # With -addresstype=p2mr a dump names the keys that have no address yet by their bech32 address
        dump = os.path.join(self.options.tmpdir, "other.dump")
        self.other.dumpwallet(dump)
        with open(dump, encoding='utf8') as dump_file:
            reserve = [line for line in dump_file if " reserve=1 " in line and " hdkeypath=m" in line]
        assert_greater_than(len(reserve), 0)
        for line in reserve:
            assert " addr=rfec1q" in line, line

    def test_mweb(self):
        self.log.info("P2MR coins pay an MWEB address, and MWEB coins pay a P2MR address")
        wallet = self.new_wallet("to_mweb")
        address = wallet.getnewaddress("", "p2mr")
        self.pay(address, 6)
        mweb = wallet.getnewaddress("", "mweb")
        txid = wallet.sendtoaddress(mweb, 5)
        assert_equal(self.check_witness(wallet, wallet.gettransaction(txid)['hex'], address), 1)
        self.sync_mempools()
        self.mine()
        assert_equal(wallet.gettransaction(txid)['confirmations'], 1)
        assert_equal([coin for coin in wallet.listunspent() if coin['address'] == address], [])

        back = wallet.getnewaddress("", "p2mr")
        wallet.sendtoaddress(back, 2)
        self.mine(7)
        coins = wallet.listunspent(addresses=[back])
        assert_equal([(coin['amount'], coin['spendable']) for coin in coins], [(2, True)])
        sent = wallet.send(outputs={self.funds.getnewaddress(): 1}, options={"inputs": [{'txid': coins[0]['txid'], 'vout': coins[0]['vout']}], "add_inputs": False})
        self.sync_mempools()
        self.mine()
        assert_equal(wallet.gettransaction(sent['txid'])['confirmations'], 1)

    def state(self, wallet):
        return (wallet.getbalance(), sorted((coin['txid'], coin['vout'], coin['amount'], coin['address']) for coin in wallet.listunspent()))

    def test_restore(self):
        self.log.info("A wallet that is restored from an old backup, or from its seed, finds its P2MR coins")
        seed = get_generate_key()
        wallet = self.new_wallet("original", blank=True)
        wallet.sethdseed(True, seed.privkey)
        backup = os.path.join(self.options.tmpdir, "original.bak")
        wallet.backupwallet(backup)
        # More addresses than the key pool holds, so the copies have to refill it on the way
        for i in range(30):
            address = wallet.getnewaddress("", "p2mr")
            if i % 6 == 5:
                self.funds.sendtoaddress(address, 1)
                self.mine()
        sent = wallet.send(outputs={self.funds.getnewaddress(): Decimal("2.5")}, options={"change_type": "p2mr"})
        self.mine()
        assert 'witness_v2_p2mr' in [out['scriptPubKey']['type'] for out in wallet.gettransaction(txid=sent['txid'], verbose=True)['decoded']['vout']]
        expected = self.state(wallet)
        assert_greater_than(len(expected[1]), 2)

        restored = self.new_wallet("from_seed", node=1, blank=True)
        restored.sethdseed(True, seed.privkey)
        restored.rescanblockchain()
        assert_equal(self.state(restored), expected)

        path = os.path.join(self.nodes[1].datadir, self.chain, "wallets", "from_backup")
        os.makedirs(path)
        with open(backup, 'rb') as source, open(os.path.join(path, self.wallet_data_filename), 'wb') as target:
            target.write(source.read())
        self.nodes[1].loadwallet("from_backup")
        copy = self.nodes[1].get_wallet_rpc("from_backup")
        assert_equal(self.state(copy), expected)
        # The next address of the copy is one that the original has not given out
        address = copy.getnewaddress("", "p2mr")
        info = wallet.getaddressinfo(address)
        assert_equal((info['ismine'], info['labels']), (True, []))
        txid = copy.sendtoaddress(self.funds.getnewaddress(), copy.getbalance(), "", "", True)
        self.sync_mempools()
        self.mine()
        assert_equal(copy.gettransaction(txid)['confirmations'], 1)
        assert_equal([w.getbalance() for w in (wallet, restored, copy)], [0, 0, 0])

    def test_reorg(self):
        self.log.info("A reorganisation to before activation takes the addresses back; the coins return with the blocks")
        node = self.nodes[0]
        wallet = self.new_wallet("reorg")
        address = wallet.getnewaddress("", "p2mr")
        self.pay(address, 1)
        early = self.state(self.early)
        block = node.getblockhash(ACTIVATION_HEIGHT - 1)
        node.invalidateblock(block)
        assert_equal((node.getblockcount(), self.p2mr_active()), (ACTIVATION_HEIGHT - 2, False))
        assert_equal((wallet.getbalance(), wallet.getbalances()['mine']['untrusted_pending']), (0, 0))
        self.check_early_output(active=False)
        assert_equal(wallet.getaddressinfo(address)['ismine'], False)
        assert_raises_rpc_error(-4, NOT_YET, wallet.getnewaddress, "", "p2mr")
        assert_raises_rpc_error(-4, NOT_YET, wallet.getrawchangeaddress, "p2mr")
        node.reconsiderblock(block)
        assert_equal(self.p2mr_active(), True)
        self.sync_all()
        assert_equal(wallet.getbalance(), 1)
        assert_equal(self.state(self.early), early)
        self.check_early_output(active=True)
        assert wallet.getnewaddress("", "p2mr").startswith("rfec1z")

        self.log.info("The coins are there after a restart, and after a rescan of the whole chain")
        self.restart_node(0, self.extra_args[0] + ["-wallet=reorg", "-wallet=early"])
        for _ in range(2):
            assert_equal(node.get_wallet_rpc("reorg").getbalance(), 1)
            assert_equal(self.state(node.get_wallet_rpc("early")), early)
            node.get_wallet_rpc("reorg").rescanblockchain()
            node.get_wallet_rpc("early").rescanblockchain()


if __name__ == '__main__':
    WalletP2MRReceiveTest().main()
