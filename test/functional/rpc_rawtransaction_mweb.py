#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that the calls that build transaction outputs from addresses refuse MWEB addresses.

createrawtransaction, createpsbt, walletcreatefundedpsbt and send build their outputs from addresses, and so does
ferrite-tx with outaddr. An MWEB address has no output script, so an output to one got an empty script, which anyone
can spend: the result looked funded and signed, and send kept a transaction in the wallet that nodes do not relay.
Now these calls fail with an error and the wallet stays as it was. Transparent addresses work as before, and
sendtoaddress still pays an MWEB address.

The mining calls build the coinbase output from an address or descriptor, and refuse an MWEB one too: generateblock
used to mine a block that paid the reward to an empty script, and once MWEB was active it, and generatetodescriptor,
ended in an internal error.
"""

import json
import os
import subprocess
from decimal import Decimal

from test_framework.test_framework import BitcoinTestFramework
from test_framework.fec_util import setup_mweb_chain
from test_framework.util import assert_equal, assert_raises_rpc_error

RPC_ERROR = "This call cannot pay an MWEB address. Use sendtoaddress or sendmany to pay one."
MINING_ERROR = "The block reward cannot be paid to an MWEB address. Use a transparent (non-MWEB) address."
TX_TOOL_ERROR = "error: cannot pay an MWEB address in a raw transaction; a wallet pays one with sendtoaddress or sendmany"


class RPCRawTransactionMWEBTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1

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

    def check_refused(self, wallet, call, *args):
        """The call fails with the error, and neither the wallet nor the mempool changes."""
        before = self.wallet_state(wallet)
        assert_raises_rpc_error(-5, RPC_ERROR, call, *args)
        assert_equal(self.wallet_state(wallet), before)

    def check_mining_refused(self, call, *args):
        """The mining call fails with the error, and no block is added."""
        tip = self.nodes[0].getbestblockhash()
        assert_raises_rpc_error(-5, MINING_ERROR, call, *args)
        assert_equal(self.nodes[0].getbestblockhash(), tip)

    def check_mining_calls(self, mweb_address, pubkey):
        """Each mining call refuses an MWEB address, an addr() descriptor of one, and an mweb() descriptor."""
        node = self.nodes[0]
        self.check_mining_refused(node.generatetoaddress, 1, mweb_address)
        for descriptor in ['addr(%s)' % mweb_address, 'mweb(%s)' % pubkey]:
            self.check_mining_refused(node.generatetodescriptor, 1, descriptor)
            self.check_mining_refused(node.generateblock, descriptor, [])
        self.check_mining_refused(node.generateblock, mweb_address, [])

    def tx_tool(self):
        """The path of ferrite-tx. A build configured with --disable-util-tx has none, and test/config.ini does not say."""
        return os.path.join(self.config["environment"]["BUILDDIR"], "src", "ferrite-tx" + self.config["environment"]["EXEEXT"])

    def run_tx_tool(self, *args):
        return subprocess.run([self.tx_tool(), '-regtest'] + list(args), stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True)

    def run_test(self):
        node = self.nodes[0]
        wallet = node.get_wallet_rpc(self.default_wallet_name)
        mweb_address = wallet.getnewaddress(address_type='mweb')
        address = wallet.getnewaddress(address_type='bech32')
        script = wallet.getaddressinfo(address)['scriptPubKey']
        pubkey = wallet.getaddressinfo(address)['pubkey']

        self.log.info("Before MWEB is active, each mining call refuses an MWEB address or descriptor")
        self.check_mining_calls(mweb_address, pubkey)
        setup_mweb_chain(node)

        self.log.info("Once MWEB is active, too; a transparent address and descriptor work as before")
        self.check_mining_calls(mweb_address, pubkey)
        for block_hash in node.generatetoaddress(1, address) + node.generatetodescriptor(1, 'addr(%s)' % address):
            coinbase = node.getblock(block_hash, 2)['tx'][0]
            assert_equal(coinbase['vout'][0]['scriptPubKey']['hex'], script)

        self.log.info("A transparent address gets its script, as before")
        decoded = node.decoderawtransaction(node.createrawtransaction([], {address: Decimal('1')}))
        assert_equal([(txout['value'], txout['scriptPubKey']['hex']) for txout in decoded['vout']], [(Decimal('1'), script)])

        self.log.info("Each call that builds outputs from addresses refuses an MWEB address")
        self.check_refused(wallet, node.createrawtransaction, [], {mweb_address: Decimal('1')})
        self.check_refused(wallet, node.createrawtransaction, [], [{address: Decimal('1')}, {mweb_address: Decimal('1')}])
        self.check_refused(wallet, node.createpsbt, [], {mweb_address: Decimal('1')})
        self.check_refused(wallet, wallet.walletcreatefundedpsbt, [], {mweb_address: Decimal('1')})
        # send used to keep a transaction with an empty output script in the wallet, unbroadcast, and to return it
        # as complete when told not to add it to the wallet.
        self.check_refused(wallet, wallet.send, {mweb_address: Decimal('1')})
        self.check_refused(wallet, wallet.send, {mweb_address: Decimal('1')}, None, "unset", None,
                           {"add_to_wallet": False})

        if os.path.isfile(self.tx_tool()):
            self.log.info("ferrite-tx refuses an MWEB address in outaddr, and takes a transparent one")
            result = self.run_tx_tool('-create', 'outaddr=1:' + mweb_address)
            assert_equal(result.returncode, 1)
            assert_equal(result.stdout, '')
            assert_equal(result.stderr, TX_TOOL_ERROR + '\n')
            result = self.run_tx_tool('-json', '-create', 'outaddr=1:' + address)
            assert_equal(result.returncode, 0)
            assert_equal([txout['scriptPubKey']['hex'] for txout in json.loads(result.stdout)['vout']], [script])
        else:
            self.log.info("ferrite-tx is not built, so its checks are skipped")

        self.log.info("sendtoaddress still pays an MWEB address")
        txid = wallet.sendtoaddress(mweb_address, Decimal('1'))
        node.generate(1)
        assert_equal(wallet.gettransaction(txid)['confirmations'], 1)


if __name__ == '__main__':
    RPCRawTransactionMWEBTest().main()
