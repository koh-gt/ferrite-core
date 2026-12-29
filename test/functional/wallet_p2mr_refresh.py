#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Re-evaluate pending receipts and a disconnected P2MR spend without a rescan."""

from wallet_p2mr_early_spend import FEE, WALLET_HEIGHT, WalletP2MREarlySpendTest
from test_framework.util import assert_equal


class WalletP2MRRefreshTest(WalletP2MREarlySpendTest):
    def set_test_params(self):
        super().set_test_params()

    def run_test(self):
        node = self.nodes[0]
        self.funds = node.get_wallet_rpc(self.default_wallet_name)
        self.elsewhere = self.funds.getnewaddress("", "bech32")
        self.mine_to(WALLET_HEIGHT)
        node.createwallet(wallet_name="wallet", descriptors=False, load_on_startup=True)
        self.wallet = node.get_wallet_rpc("wallet")
        address = self.wallet.getnewaddress("", "p2mr")

        self.log.info("An unconfirmed P2MR receipt is still pending after a restart")
        txid = self.funds.sendtoaddress(address, 6)
        node.syncwithvalidationinterfacequeue()
        assert_equal(self.wallet.getbalances()["mine"]["untrusted_pending"], 6)
        self.restart(self.with_p2mr)
        node.syncwithvalidationinterfacequeue()
        assert txid in node.getrawmempool()
        assert_equal(self.wallet.getbalances()["mine"]["untrusted_pending"], 6)
        assert_equal(self.unspent(), [6])
        self.mine_to(WALLET_HEIGHT + 1)
        self.check([6])

        self.log.info("A spend unknown to the wallet no longer hides its input after disconnection and abandonment")
        # Keep the payment confirmed. Make the spend nonfinal when the last two blocks disconnect,
        # so it cannot re-enter the mempool and the wallet can abandon it.
        coin = self.wallet.listunspent()[0]
        locktime = node.getblockcount() + 1
        raw = node.createrawtransaction([{"txid": txid, "vout": coin["vout"]}], {self.elsewhere: 6 - FEE}, locktime)
        spend = self.wallet.signrawtransactionwithwallet(raw)
        assert_equal(spend["complete"], True)
        spent_id = node.decoderawtransaction(spend["hex"])["txid"]
        self.restart(self.without_p2mr)
        parent = node.generatetoaddress(1, self.elsewhere)[0]
        node.generateblock(self.elsewhere, [spend["hex"]])
        self.restart(self.with_p2mr)
        self.check([])
        assert_equal(node.gettxout(txid, coin["vout"]), None)
        node.invalidateblock(parent)
        node.syncwithvalidationinterfacequeue()
        assert_equal(node.getblockcount(), WALLET_HEIGHT + 1)
        assert spent_id not in node.getrawmempool()
        assert node.gettxout(txid, coin["vout"]) is not None
        self.wallet.abandontransaction(spent_id)
        self.check([6])
        node.reconsiderblock(parent)
        self.check([])


if __name__ == "__main__":
    WalletP2MRRefreshTest().main()
