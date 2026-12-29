#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Check that a legacy watch-only key pool issues only scripts the wallet tracks."""

from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error


class WatchOnlyKeypoolTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1
        self.extra_args = [["-keypool=5", "-paytxfee=0.001"]]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def run_test(self):
        node = self.nodes[0]
        signer = node.get_wallet_rpc(self.default_wallet_name)
        node.generatetoaddress(110, signer.getnewaddress())
        node.createwallet(wallet_name="watch", disable_private_keys=True, descriptors=False)
        watch = node.get_wallet_rpc("watch")

        def add_key(internal, template="sh(wpkh({}))"):
            pubkey = signer.getaddressinfo(signer.getnewaddress("", "bech32"))["pubkey"]
            desc = node.getdescriptorinfo(template.format(pubkey))["descriptor"]
            result = watch.importmulti([{"desc": desc, "timestamp": "now", "internal": internal, "watchonly": True, "keypool": True}])
            assert result[0]["success"]
            return node.deriveaddresses(desc)[0]

        self.log.info("A refusal does not label or consume the next imported key")
        receive = add_key(False)
        change = add_key(True)
        for kind in ("bech32", "legacy"):
            assert_raises_rpc_error(-12, "does not track this address", watch.getnewaddress, "unused", kind)
            assert_raises_rpc_error(-12, "does not track this change address", watch.getrawchangeaddress, kind)
        assert "unused" not in watch.listlabels()
        assert_equal(watch.getwalletinfo()["keypoolsize"], 1)
        assert_equal(watch.getnewaddress("first", "p2sh-segwit"), receive)
        assert_equal(watch.getrawchangeaddress("p2sh-segwit"), change)
        assert watch.getaddressinfo(receive)["iswatchonly"]
        assert watch.getaddressinfo(change)["iswatchonly"]
        native = add_key(False, "wpkh({})")
        assert_raises_rpc_error(-12, "does not track this address", watch.getnewaddress, "", "legacy")
        assert_equal(watch.getnewaddress("", "bech32"), native)
        signer.sendtoaddress(receive, 4)
        node.generatetoaddress(1, signer.getnewaddress())
        node.syncwithvalidationinterfacequeue()
        assert_equal(watch.getbalance(), 4)

        self.log.info("Funding cannot silently select untracked change")
        expected = add_key(True)
        payee = signer.getnewaddress("", "bech32")
        outputs = {payee: 1}
        raw = node.createrawtransaction([], outputs)
        for options in ({}, {"change_type": "bech32"}):
            reason = "does not track this change address"
            assert_raises_rpc_error(-4, reason, watch.fundrawtransaction, raw, options)
            assert_raises_rpc_error(-4, reason, watch.walletcreatefundedpsbt, [], outputs, 0, options)
            assert_raises_rpc_error(-4, reason, watch.send, outputs=outputs, options=dict(options, psbt=True, add_to_wallet=False))

        self.log.info("Exact payments and explicit change destinations need no generated change key")
        exact = node.createrawtransaction([], {payee: 4})
        assert_equal(watch.fundrawtransaction(exact, {"subtractFeeFromOutputs": [0]})["changepos"], -1)
        external = signer.getnewaddress("", "bech32")
        funded = watch.fundrawtransaction(raw, {"change_address": external})
        tx = node.decoderawtransaction(funded["hex"])
        assert_equal(tx["vout"][funded["changepos"]]["scriptPubKey"]["addresses"], [external])

        self.log.info("Use the original change key after reloading and track the confirmed payment")
        node.unloadwallet("watch")
        node.loadwallet("watch")
        funded = watch.walletcreatefundedpsbt([], outputs, 0, {"change_type": "p2sh-segwit"})
        tx = node.decodepsbt(funded["psbt"])["tx"]
        returned = tx["vout"][funded["changepos"]]
        assert_equal(returned["scriptPubKey"]["addresses"], [expected])
        signed = signer.walletprocesspsbt(funded["psbt"])
        assert signed["complete"]
        node.sendrawtransaction(node.finalizepsbt(signed["psbt"])["hex"])
        node.generatetoaddress(1, signer.getnewaddress())
        node.syncwithvalidationinterfacequeue()
        assert_equal(watch.getbalance(), returned["value"])
        assert_equal([coin["address"] for coin in watch.listunspent()], [expected])


if __name__ == "__main__":
    WatchOnlyKeypoolTest().main()
