#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test the steps of doc/fext.md that free the coin of a message which never confirms."""

import os

from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error


class AbandonMessageTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def coin_is_free(self, coin):
        return any((unspent['txid'], unspent['vout']) == coin for unspent in self.nodes[0].listunspent(0))

    def run_test(self):
        node = self.nodes[0]
        node.generatetoaddress(101, node.getnewaddress())
        funded = node.fundrawtransaction(node.createrawtransaction([], {'data': 'message'.encode().hex()}))['hex']
        txid = node.sendrawtransaction(node.signrawtransactionwithwallet(funded)['hex'])
        spent = node.decoderawtransaction(funded)['vin'][0]
        coin = (spent['txid'], spent['vout'])
        assert not self.coin_is_free(coin)

        self.log.info("While the memory pool has the message, its transaction cannot be abandoned")
        assert_raises_rpc_error(-5, "not eligible for abandonment", node.abandontransaction, txid)
        self.restart_node(0)
        self.wait_until(lambda: node.getmempoolinfo()['loaded'])
        assert_equal(node.getrawmempool(), [txid])

        self.log.info("Without mempool.dat and the wallet's own broadcast it can be, and the coin is free")
        self.stop_node(0)
        os.remove(os.path.join(node.datadir, self.chain, 'mempool.dat'))
        self.start_node(0, ['-walletbroadcast=0'])
        self.wait_until(lambda: node.getmempoolinfo()['loaded'])
        assert_equal(node.getrawmempool(), [])
        node.abandontransaction(txid)
        assert self.coin_is_free(coin)

        self.log.info("The message does not come back at the next start")
        self.restart_node(0, [])
        self.wait_until(lambda: node.getmempoolinfo()['loaded'])
        node.syncwithvalidationinterfacequeue()
        assert_equal(node.getrawmempool(), [])
        assert self.coin_is_free(coin)


if __name__ == '__main__':
    AbandonMessageTest().main()
