#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test how the wallet treats addresses whose script has a form that MWEB reserves.

A witness version 9 program of 32 bytes is the script of a pegin output, which names a kernel of the same transaction.
No valid block pays one from MWEB coins, and the memory pool refuses one paid from other coins. The wallet therefore
refuses it as a recipient and as a change address, whichever coins it would spend, and creates no transaction.

The calls that only return a transaction fund such an output as before, since the caller may have the MWEB part with the
kernel (fundrawtransaction) or add it to the signed transaction (walletcreatefundedpsbt, send with psbt=true or
add_to_wallet=false). With the MWEB part the transaction is a pegin, and it is mined.

A witness version 8 program of 32 bytes is the form of the first output of a block's HogEx, which holds the balance of
the MWEB. Only that first output is read as such, so an address of this form is paid like an address of any witness
version that has no rules yet: from MWEB coins too, in a block after which the chain goes on as before.
"""

from decimal import Decimal

from test_framework.fec_util import setup_mweb_chain
from test_framework.messages import COIN, CTransaction, FromHex
from test_framework.segwit_addr import encode_segwit_address
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

MESSAGE = "Witness version 9 addresses are reserved for pegins and cannot be paid"
PROGRAM = bytes([7] * 32)


class MWEBWalletPeginAddressTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.setup_clean_chain = True

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def wallet_state(self, wallet):
        return {
            'unspent': wallet.listunspent(minconf=0),
            'balances': wallet.getbalances()['mine'],
            'transactions': wallet.listwallettransactions(),
        }

    def run_test(self):
        node = self.nodes[0]
        setup_mweb_chain(node)
        wallet = node.get_wallet_rpc(self.default_wallet_name)
        node.createwallet("mweb")
        mweb_wallet = node.get_wallet_rpc("mweb")
        for _ in range(3):
            wallet.sendtoaddress(mweb_wallet.getnewaddress(address_type='mweb'), 10)
        node.generate(1)

        pegin_address = encode_segwit_address("rfec", 9, PROGRAM)
        other = wallet.getnewaddress()

        self.log.info("The address cannot be paid, from MWEB coins or from others")
        for w in (mweb_wallet, wallet):
            before = self.wallet_state(w)
            assert_raises_rpc_error(-6, MESSAGE, w.sendtoaddress, pegin_address, 1)
            assert_raises_rpc_error(-6, MESSAGE, w.sendmany, "", {other: 1, pegin_address: 1})
            assert_raises_rpc_error(-4, MESSAGE, w.send, {pegin_address: 1})
            assert_equal(self.wallet_state(w), before)
        assert_equal(node.getrawmempool(), [])

        self.log.info("It cannot be the change address")
        raw = node.createrawtransaction([], [{other: 1}])
        assert_raises_rpc_error(-4, MESSAGE, wallet.fundrawtransaction, raw, {"changeAddress": pegin_address})
        assert_raises_rpc_error(-4, MESSAGE, wallet.walletcreatefundedpsbt, [], [{other: 1}], 0, {"changeAddress": pegin_address})

        self.log.info("A program of another length can be paid, from MWEB coins too, and is mined")
        near = encode_segwit_address("rfec", 9, PROGRAM[:31])
        txid = mweb_wallet.sendtoaddress(near, 1)
        assert_equal(node.getrawmempool(), [txid])
        node.generate(1)
        assert_equal(node.getrawmempool(), [])

        self.log.info("The form of the HogEx's first output can be paid from MWEB coins, and the chain goes on")
        hogaddr_form = encode_segwit_address("rfec", 8, PROGRAM)
        txid = mweb_wallet.sendtoaddress(hogaddr_form, 1)
        assert_equal(node.getrawmempool(), [txid])
        hogex = node.getblock(node.generate(1)[0], 2)['tx'][-1]
        assert_equal(node.getrawmempool(), [])
        # The HogEx's first output holds the MWEB's balance, the second one is the payment.
        scripts = [out['scriptPubKey']['hex'] for out in hogex['vout']]
        assert_equal(len(scripts), 2)
        assert scripts[0].startswith('5820') and scripts[0] != scripts[1]
        assert_equal(scripts[1], '5820' + PROGRAM.hex())
        assert_equal(hogex['vout'][1]['value'], 1)
        # The next HogEx spends the first output, as always, and the payment stays a coin.
        next_hogex = node.getblock(node.generate(1)[0], 2)['tx'][-1]
        assert_equal([(txin['txid'], txin['vout']) for txin in next_hogex['vin']], [(hogex['txid'], 0)])
        assert_equal(node.gettxout(hogex['txid'], 1)['value'], 1)
        # The blocks connect again after they have been disconnected.
        tip = node.getbestblockhash()
        hogex_block = node.getblockhash(node.getblockcount() - 1)
        node.invalidateblock(hogex_block)
        assert_equal(node.getblockcount(), node.getblockheader(hogex_block)['height'] - 1)
        node.reconsiderblock(hogex_block)
        assert_equal(node.getbestblockhash(), tip)
        assert_equal(node.getrawmempool(), [])

        self.log.info("A rescan and a reload change nothing in the wallets")
        for name in ("mweb", self.default_wallet_name):
            w = node.get_wallet_rpc(name)
            before = self.wallet_state(w)
            w.rescanblockchain()
            assert_equal(self.wallet_state(w), before)
            node.unloadwallet(name)
            node.loadwallet(name)
            assert_equal(self.wallet_state(node.get_wallet_rpc(name)), before)

        self.test_pegin_of_the_caller()

    def test_pegin_of_the_caller(self):
        self.log.info("Another program makes the MWEB part of a pegin: here a wallet that does not send its transaction")
        node = self.nodes[0]
        self.restart_node(0, extra_args=['-walletbroadcast=0'])
        for name in set((self.default_wallet_name, "mweb")) - set(node.listwallets()):
            node.loadwallet(name)
        # Both have a transparent coin only, so that the one makes a pegin and the other can pay for it.
        for name in ("maker", "payer"):
            node.createwallet(name)
        wallet, mweb_wallet, maker, payer = [
            node.get_wallet_rpc(name) for name in (self.default_wallet_name, "mweb", "maker", "payer")]
        for w in (maker, payer):
            node.sendrawtransaction(wallet.gettransaction(wallet.sendtoaddress(w.getnewaddress(), 10))['hex'])
        node.generate(1)
        made = maker.gettransaction(maker.sendtoaddress(mweb_wallet.getnewaddress(address_type='mweb'), 2))['hex']
        source = FromHex(CTransaction(), made)
        pegin = next(out for out in source.vout if out.scriptPubKey[:2] == b'\x59\x20')
        address = encode_segwit_address("rfec", 9, pegin.scriptPubKey[2:])
        outputs = {address: Decimal(pegin.nValue) / COIN}
        before = self.wallet_state(payer)

        self.log.info("The calls that return a PSBT or a signed transaction fund the pegin output")
        psbts = [
            payer.walletcreatefundedpsbt([], [outputs])['psbt'],
            payer.send(outputs=outputs, options={'psbt': True})['psbt'],
            payer.send(outputs=outputs, options={'add_to_wallet': False})['psbt'],
        ]
        for psbt in psbts:
            signed = node.finalizepsbt(payer.walletprocesspsbt(psbt)['psbt'])
            assert_equal(signed['complete'], True)
            # Without the MWEB part the output pays a kernel that is not there.
            assert_equal(node.testmempoolaccept([signed['hex']])[0]['allowed'], False)
            tx = FromHex(CTransaction(), signed['hex'])
            tx.mweb_tx = source.mweb_tx
            assert_equal(node.testmempoolaccept([tx.serialize().hex()])[0]['allowed'], True)
        # The call that sends the transaction itself refuses the output.
        assert_raises_rpc_error(-4, MESSAGE, payer.send, outputs)
        assert_raises_rpc_error(-4, MESSAGE, payer.send, outputs=outputs, options={'add_to_wallet': True})
        assert_equal(self.wallet_state(payer), before)

        self.log.info("fundrawtransaction funds a transaction that has the MWEB part already, and it is mined")
        raw = CTransaction()
        raw.vout = [pegin]
        raw.mweb_tx = source.mweb_tx
        raw_hex = raw.serialize().hex()
        assert_raises_rpc_error(-4, MESSAGE, payer.fundrawtransaction, raw_hex, {"changeAddress": address})
        funded = payer.fundrawtransaction(raw_hex)
        signed = payer.signrawtransactionwithwallet(funded['hex'])
        assert_equal(signed['complete'], True)
        balance = mweb_wallet.getbalance()
        txid = node.sendrawtransaction(signed['hex'])
        assert txid in node.getblock(node.generate(1)[0])['tx']
        assert_equal(mweb_wallet.getbalance(), balance + 2)


if __name__ == '__main__':
    MWEBWalletPeginAddressTest().main()
