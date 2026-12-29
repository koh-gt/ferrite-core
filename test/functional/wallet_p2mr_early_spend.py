#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test P2MR outputs (BIP 360) of a wallet that somebody else spent, or paid, while the wallet did not count them.

Before the p2mr soft fork is active anyone can spend a P2MR output, and the wallet does not count one as its own. Whoever
knows a public key of the wallet can pay the P2MR address of that key, together with an ordinary address of the wallet, so
that the wallet has the transaction, and take the P2MR output back at once. The wallet does not have the transaction that
does so. Once the soft fork is active it counts the P2MR outputs of its keys, but must not count that one: a payment that
spends it could never confirm.

The same happens when a version that does not know P2MR addresses runs the wallet for a while. Here a node without the
deployment stands for it, because the wallet then counts no P2MR output either.

MWEB is switched off, so that the test can put such spends into blocks of its own.
"""

from decimal import Decimal

from test_framework.address import program_to_witness
from test_framework.messages import CTransaction, FromHex
from test_framework.script import CScript, OP_CHECKSIG, p2mr_construct
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

START_HEIGHT = 288
ACTIVATION_HEIGHT = START_HEIGHT + 2 * 144
WALLET_HEIGHT = ACTIVATION_HEIGHT + 9  # the rules have applied to 10 blocks
NOT_YET = "P2MR addresses are not available until the p2mr soft fork has been active for 10 blocks"
FEE = Decimal("0.01")


class WalletP2MREarlySpendTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1
        self.without_p2mr = ["-vbparams=mweb:-2:0", "-keypool=20", "-paytxfee=0.001"]
        self.with_p2mr = self.without_p2mr + ["-vbparams=p2mr:0:0:{}:99999999".format(START_HEIGHT)]
        self.extra_args = [self.with_p2mr]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def restart(self, args):
        self.restart_node(0, args)
        self.funds = self.nodes[0].get_wallet_rpc("")
        self.wallet = self.nodes[0].get_wallet_rpc("wallet")

    def mine_to(self, height):
        self.nodes[0].generatetoaddress(height - self.nodes[0].getblockcount(), self.elsewhere)

    def key_address(self):
        """An ordinary address of the wallet, and the P2MR address of the same key, which the wallet does not name."""
        address = self.wallet.getnewaddress("", "bech32")
        pubkey = bytes.fromhex(self.wallet.getaddressinfo(address)['pubkey'])
        tree = p2mr_construct([("key", CScript([pubkey[1:], OP_CHECKSIG]))])
        return address, program_to_witness(2, tree.merkle_root)

    def pay(self, outputs):
        """A signed payment from the funded wallet, which is not sent; {address: (txid, vout)} of its outputs."""
        node = self.nodes[0]
        total = sum(outputs.values()) + FEE
        coin = next(u for u in self.funds.listunspent() if u['amount'] > total + 1 and u['confirmations'] > 20)
        raw = node.createrawtransaction([{'txid': coin['txid'], 'vout': coin['vout']}], {**outputs, self.elsewhere: coin['amount'] - total})
        signed = self.funds.signrawtransactionwithwallet(raw)
        assert_equal(signed['complete'], True)
        decoded = node.decoderawtransaction(signed['hex'])
        return signed['hex'], {out['scriptPubKey']['addresses'][0]: (decoded['txid'], out['n']) for out in decoded['vout']}

    def take(self, outpoint, amount):
        """A spend of a P2MR output without a witness, which is valid before the soft fork is active."""
        raw = self.nodes[0].createrawtransaction([{'txid': outpoint[0], 'vout': outpoint[1]}], {self.elsewhere: amount - FEE})
        assert FromHex(CTransaction(), raw).wit.is_null()
        return raw

    def unspent(self):
        return sorted(coin['amount'] for coin in self.wallet.listunspent(0))

    def check(self, amounts):
        assert_equal(self.unspent(), sorted(amounts))
        assert_equal(self.wallet.getbalance(), sum(amounts))

    def run_test(self):
        node = self.nodes[0]
        self.funds = node.get_wallet_rpc(self.default_wallet_name)
        self.elsewhere = self.funds.getnewaddress("", "bech32")
        self.mine_to(ACTIVATION_HEIGHT - 30)
        node.createwallet(wallet_name="wallet", descriptors=False, load_on_startup=True)
        self.wallet = node.get_wallet_rpc("wallet")

        self.log.info("Before the soft fork is active, somebody pays P2MR addresses of the wallet's keys and takes one output back")
        ordinary, taken = self.key_address()
        _, left = self.key_address()
        _, unseen = self.key_address()
        payment, outpoints = self.pay({ordinary: 5, taken: 50, left: 3})
        block = node.generateblock(self.elsewhere, [payment, self.take(outpoints[taken], 50)])['hash']
        assert_equal(node.gettxout(*outpoints[taken]), None)
        assert node.gettxout(*outpoints[left]) is not None
        # Two payments that the wallet has no reason to keep, each in a block of its own, and taken back in a later one
        later = {amount: self.key_address()[1] for amount in (20, 30)}
        payments, paid_in = {}, {}
        for amount in later:
            payments[amount] = self.pay({later[amount]: amount})
            paid_in[amount] = node.generateblock(self.elsewhere, [payments[amount][0]])['hash']
        node.generateblock(self.elsewhere, [self.take(payments[amount][1][later[amount]], amount) for amount in later])
        node.sendrawtransaction(self.pay({unseen: 4})[0])
        self.mine_to(ACTIVATION_HEIGHT - 2)
        self.check([5])

        self.log.info("The wallet waits until the rules have applied to 10 blocks")
        for height in (ACTIVATION_HEIGHT - 2, ACTIVATION_HEIGHT - 1, ACTIVATION_HEIGHT, WALLET_HEIGHT - 1):
            self.mine_to(height)
            assert_equal(node.getblockchaininfo()['softforks']['p2mr']['active'], height >= ACTIVATION_HEIGHT - 1)
            assert_raises_rpc_error(-4, NOT_YET, self.wallet.getnewaddress, "", "p2mr")
            assert_equal(self.wallet.getaddressinfo(left)['ismine'], False)
            self.check([5])

        self.log.info("Then it counts the output that is left, and not the one that was taken")
        with node.assert_debug_log(["1 P2MR outputs were spent by transactions that the wallet does not have"]):
            self.mine_to(WALLET_HEIGHT)
            self.check([3, 5])
        assert_equal(self.wallet.getaddressinfo(taken)['ismine'], True)
        assert self.wallet.getnewaddress("", "p2mr").startswith("rfec1z")

        self.log.info("... also after a restart, and after a reorganisation across the activation")
        self.restart(self.with_p2mr)
        self.check([3, 5])
        node.invalidateblock(block)
        assert_equal(self.wallet.getaddressinfo(left)['ismine'], False)
        node.reconsiderblock(block)
        assert_equal(node.getblockcount(), WALLET_HEIGHT)
        self.check([3, 5])
        # One block less is enough to wait again: the block that takes its place could be the first of a longer branch
        tip = node.getbestblockhash()
        node.invalidateblock(tip)
        assert_raises_rpc_error(-4, NOT_YET, self.wallet.getnewaddress, "", "p2mr")
        self.check([5])
        node.reconsiderblock(tip)
        self.check([3, 5])

        self.log.info("A rescan that ends before the spend finds a payment, but does not count what it paid")
        assert_equal(len(self.wallet.listtransactions("*", 100)), 3)
        height = node.getblockheader(paid_in[20])['height']
        assert_equal(self.wallet.rescanblockchain(height, height), {'start_height': height, 'stop_height': height})
        assert_equal(len(self.wallet.listtransactions("*", 100)), 4)
        self.check([3, 5])

        self.log.info("... and so does importprunedfunds")
        txid = payments[30][1][later[30]][0]
        self.wallet.importprunedfunds(payments[30][0], node.gettxoutproof([txid], paid_in[30]))
        assert_equal(len(self.wallet.listtransactions("*", 100)), 5)
        self.check([3, 5])

        self.log.info("A rescan finds the payment that the wallet had no reason to keep, and the spends that it did not have")
        self.wallet.rescanblockchain()
        self.check([3, 4, 5])
        sent = [entry for entry in self.wallet.listtransactions("*", 100) if entry['category'] == 'send']
        assert_equal(sorted(entry['amount'] for entry in sent), [-(50 - FEE), -(30 - FEE), -(20 - FEE)])

        self.log.info("A payment of the whole balance reaches the memory pool and a block")
        txid = self.wallet.sendtoaddress(self.elsewhere, self.wallet.getbalance(), "", "", True)
        assert txid in node.getrawmempool()
        self.mine_to(node.getblockcount() + 1)
        assert_equal(self.wallet.gettransaction(txid)['confirmations'], 1)
        self.check([])

        self.log.info("A version without P2MR addresses runs the wallet: it does not see what is paid to one and what is spent")
        first, second = (self.wallet.getnewaddress("", "p2mr") for _ in range(2))
        ordinary = self.wallet.getnewaddress("", "bech32")
        self.funds.sendtoaddress(first, 6)
        self.mine_to(node.getblockcount() + 1)
        coin = self.wallet.listunspent()[0]
        spend = self.wallet.signrawtransactionwithwallet(node.createrawtransaction([{'txid': coin['txid'], 'vout': coin['vout']}], {self.elsewhere: 6 - FEE}))
        assert_equal(spend['complete'], True)
        self.check([6])
        self.restart(self.without_p2mr)
        self.check([])
        node.sendrawtransaction(self.pay({ordinary: 8})[0])
        payment, _ = self.pay({second: 7})
        node.generateblock(self.elsewhere, [payment, spend['hex']])
        self.mine_to(node.getblockcount() + 1)
        self.check([8])

        self.log.info("Back in this version the spent coin does not count; the payment shows after a rescan")
        self.restart(self.with_p2mr)
        self.check([8])
        self.wallet.rescanblockchain()
        self.check([7, 8])
        txid = self.wallet.sendtoaddress(self.elsewhere, 15, "", "", True)
        assert txid in node.getrawmempool()
        self.mine_to(node.getblockcount() + 1)
        self.check([])

        self.log.info("A payment to a P2MR address that no block holds yet counts after a restart, and once a block holds it")
        self.funds.sendtoaddress(self.wallet.getnewaddress("", "p2mr"), 9)
        node.syncwithvalidationinterfacequeue()  # Wait for the receiving wallet to process the payment.
        assert_equal(self.unspent(), [9])
        self.restart(self.with_p2mr)  # the wallet is loaded before the memory pool
        self.wait_until(lambda: node.getmempoolinfo()['loaded'])
        node.syncwithvalidationinterfacequeue()
        assert_equal(self.unspent(), [9])
        assert_equal(self.wallet.getbalances()['mine']['untrusted_pending'], 9)
        self.mine_to(node.getblockcount() + 1)
        self.check([9])

        self.log.info("A coin that such a version did not see spent counts again when only the block of the spend is gone")
        coin = self.wallet.listunspent()[0]
        # The lock time keeps the spend out of the next block, and out of the memory pool until that block is there
        raw = node.createrawtransaction([{'txid': coin['txid'], 'vout': coin['vout']}], {self.elsewhere: 9 - FEE}, node.getblockcount() + 1)
        spend = self.wallet.signrawtransactionwithwallet(raw)
        assert_equal(spend['complete'], True)
        txid = node.decoderawtransaction(spend['hex'])['txid']
        self.restart(self.without_p2mr)
        self.mine_to(node.getblockcount() + 1)
        block = node.getbestblockhash()
        node.generateblock(self.elsewhere, [spend['hex']])
        self.restart(self.with_p2mr)
        self.check([])
        node.invalidateblock(block)
        assert self.wallet.getnewaddress("", "p2mr").startswith("rfec1z")  # the wallet still counts P2MR outputs
        assert_equal(node.getrawmempool(), [])
        # The wallet has the spend now, and expects it in another block until the user gives it up
        assert_equal(self.wallet.gettransaction(txid)['confirmations'], 0)
        self.check([])
        self.wallet.abandontransaction(txid)
        self.check([9])
        node.reconsiderblock(block)
        assert_equal(self.wallet.gettransaction(txid)['confirmations'], 1)
        self.check([])


if __name__ == '__main__':
    WalletP2MREarlySpendTest().main()
