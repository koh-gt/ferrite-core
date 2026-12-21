#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that the mempool refuses an MWEB transaction that no block can hold.

The block assembler takes the transactions of a block template from the mempool and then checks the template as a
block. A transaction in the mempool that makes every block invalid which holds it would therefore make every template
fail. A block's HogEx pays the pegouts of the block's MWEB transactions, and a block is invalid when its HogEx has an
output with a pegin script. So the mempool refuses a transaction that pegs out to a pegin script.

The wallet makes no such transaction (mweb_wallet_pegin_address.py tests that), so the test builds one. It takes a
pegin that a wallet has made and not sent and adds a kernel that it signs itself. With a kernel that pegs out to an
ordinary script the transaction is accepted and mined. With one that pegs out to a pegin script it is refused, from RPC
and from a peer, the peer stays connected, and the node goes on making blocks.
"""

import hashlib

from test_framework.fec_util import FIRST_MWEB_HEIGHT
from test_framework.key import SECP256K1, SECP256K1_FIELD_SIZE, SECP256K1_G, SECP256K1_ORDER, jacobi_symbol
from test_framework.messages import (
    COIN,
    COutPoint,
    CTransaction,
    CTxIn,
    CTxOut,
    CTxWitness,
    FromHex,
    Hash,
    MWEBKernel,
    MWEBPegOut,
    blake3,
    msg_tx,
    ser_varint,
    ser_vector,
)
from test_framework.p2p import P2PInterface
from test_framework.script_util import program_to_witness_script
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error, hex_str_to_bytes

FEE_FEATURE_BIT = 0x01
PEGIN_FEATURE_BIT = 0x02
PEGOUT_FEATURE_BIT = 0x04
# What the kernel of the test pegs in, and what it pays of that as its fee: it pegs out the rest.
PEGIN_AMOUNT = COIN // 100
KERNEL_FEE = COIN // 1000
# The fee for what the test adds to the transparent part of a transaction.
TRANSPARENT_FEE = COIN // 1000


def point(secret):
    return SECP256K1.affine(SECP256K1.mul([(SECP256K1_G, secret)]))


def sign(secret, msg):
    """Schnorr signature in the form libmw creates and verifies (secp256k1-zkp schnorrsig): R = k*G
    with a square y coordinate, e = SHA256(R.x || compressed public key || msg), s = k + e*secret."""
    k = int.from_bytes(hashlib.sha256(secret.to_bytes(32, 'big') + msg).digest(), 'big') % SECP256K1_ORDER
    R = point(k)
    if jacobi_symbol(R[1], SECP256K1_FIELD_SIZE) != 1:
        k = SECP256K1_ORDER - k
    P = point(secret)
    pubkey = bytes([0x02 + (P[1] & 1)]) + P[0].to_bytes(32, 'big')
    e = int.from_bytes(hashlib.sha256(R[0].to_bytes(32, 'big') + pubkey + msg).digest(), 'big') % SECP256K1_ORDER
    return R[0].to_bytes(32, 'big') + ((k + e * secret) % SECP256K1_ORDER).to_bytes(32, 'big')


def supply_change(kernel):
    return (kernel.pegin or 0) - (kernel.fee or 0) - sum(pegout.amount for pegout in kernel.pegouts or [])


def make_kernel(secret, pegout_script):
    """A signed kernel that pegs in PEGIN_AMOUNT, pays KERNEL_FEE and pegs out the rest to the script, so that it
    leaves no coins in the MWEB. Its excess commits to the value 0 with the blinding factor secret, which is also its
    signing key."""
    P = point(secret)
    excess = bytes([0x08 if jacobi_symbol(P[1], SECP256K1_FIELD_SIZE) == 1 else 0x09]) + P[0].to_bytes(32, 'big')
    kernel = MWEBKernel()
    kernel.features = FEE_FEATURE_BIT | PEGIN_FEATURE_BIT | PEGOUT_FEATURE_BIT
    kernel.fee = KERNEL_FEE
    kernel.pegin = PEGIN_AMOUNT
    pegout = MWEBPegOut()
    pegout.amount = PEGIN_AMOUNT - KERNEL_FEE
    pegout.script_pubkey = pegout_script
    kernel.pegouts = [pegout]
    assert_equal(supply_change(kernel), 0)
    kernel.excess = int.from_bytes(excess, 'little')
    # Kernel::GetSignatureMessage: the features, the excess and the fields that are present.
    message = bytes([kernel.features]) + excess + ser_varint(kernel.fee) + ser_varint(kernel.pegin)
    message += ser_vector(kernel.pegouts)
    kernel.signature = int.from_bytes(sign(secret, blake3(message).serialize()), 'little')
    kernel.rehash()
    return kernel


class MWEBMempoolBlockRulesTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.setup_clean_chain = True
        # The wallets make the transactions that the test changes before it sends them.
        self.extra_args = [['-walletbroadcast=0']]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def broadcast(self, wallet, txid):
        """Send a transaction that the wallet has made (the node runs with -walletbroadcast=0)."""
        self.nodes[0].sendrawtransaction(wallet.gettransaction(txid)['hex'])

    def pegin_with_kernel(self, name, kernel, secret):
        """The hex of a pegin of the wallet of that name with the kernel added to it."""
        wallet = self.nodes[0].get_wallet_rpc(name)
        # The wallet holds no MWEB coins, so what it sends to an MWEB address is a pegin. The wallet's own version
        # is never sent: its coin is freed again for the changed version.
        wallet_txid = wallet.sendtoaddress(wallet.getnewaddress(address_type='mweb'), 1)
        tx = FromHex(CTransaction(), wallet.gettransaction(wallet_txid)['hex'])
        wallet.abandontransaction(wallet_txid)
        assert_equal(len(tx.vin), 1)

        # The kernels are sorted by their supply change, highest first: the wallet's kernel pegs in more than it
        # pays, the added kernel changes nothing. The kernel offset goes down by the new kernel's blinding factor,
        # so that the sums still balance.
        mweb = tx.mweb_tx
        assert all(supply_change(k) > 0 for k in mweb.body.kernels)
        mweb.body.kernels.append(kernel)
        offset = int.from_bytes(mweb.kernel_offset.serialize(), 'big')
        mweb.kernel_offset = Hash.from_byte_arr(((offset - secret) % SECP256K1_ORDER).to_bytes(32, 'big'))
        mweb.rehash()

        # The transparent part pays for the added kernel with the wallet's other coin: the kernel's pegin output,
        # the fee, and the change back to the wallet. (The wallet's pegin has no transparent change: its change is
        # an MWEB output.)
        coin = next(c for c in wallet.listunspent() if int(c['txid'], 16) != tx.vin[0].prevout.hash)
        tx.vin.append(CTxIn(COutPoint(int(coin['txid'], 16), coin['vout'])))
        tx.vout.append(CTxOut(PEGIN_AMOUNT, program_to_witness_script(9, kernel.hash.to_byte_arr())))
        change = int(coin['amount'] * COIN) - PEGIN_AMOUNT - TRANSPARENT_FEE
        change_script = wallet.getaddressinfo(wallet.getrawchangeaddress())['scriptPubKey']
        tx.vout.append(CTxOut(change, hex_str_to_bytes(change_script)))
        for txin in tx.vin:
            txin.scriptSig = b""
        tx.wit = CTxWitness()
        signed = wallet.signrawtransactionwithwallet(tx.serialize().hex())
        assert signed['complete']
        return signed['hex']

    def check_mined(self, tx_hex):
        """The node accepts the transaction and mines it. Returns the block."""
        node = self.nodes[0]
        txid = node.sendrawtransaction(tx_hex)
        assert_equal(node.getrawmempool(), [txid])
        block = node.getblock(node.generate(1)[0], 2)
        assert_equal(node.getrawmempool(), [])
        assert txid in [tx['txid'] for tx in block['tx']]
        return block

    def check_refused(self, tx_hex, reason):
        """The node refuses the transaction from RPC and from a peer, the peer stays connected, and the node goes on
        making blocks."""
        node = self.nodes[0]
        result = node.testmempoolaccept([tx_hex])[0]
        assert_equal((result['allowed'], result.get('reject-reason')), (False, reason))
        assert_raises_rpc_error(-26, reason, node.sendrawtransaction, tx_hex)

        peer = node.add_p2p_connection(P2PInterface())
        with node.assert_debug_log(expected_msgs=["was not accepted: " + reason], unexpected_msgs=["Misbehaving"]):
            peer.send_and_ping(msg_tx(FromHex(CTransaction(), tx_hex)))
        assert peer.is_connected
        node.disconnect_p2ps()
        assert_equal(node.getrawmempool(), [])

        node.getblocktemplate({'rules': ['segwit', 'mweb']})
        node.generate(1)

    def run_test(self):
        node = self.nodes[0]
        funder = node.get_wallet_rpc(self.default_wallet_name)
        node.generate(FIRST_MWEB_HEIGHT - 2)

        self.log.info("Fund a wallet for each transaction with two transparent coins, and mine the first MWEB block")
        for name in ("ordinary_script", "pegin_script"):
            node.createwallet(wallet_name=name)
            wallet = node.get_wallet_rpc(name)
            for _ in range(2):
                self.broadcast(funder, funder.sendtoaddress(wallet.getnewaddress(address_type='bech32'), 10))
        node.generate(1)
        # The first MWEB block needs a pegin.
        self.broadcast(funder, funder.sendtoaddress(funder.getnewaddress(address_type='mweb'), 1))
        node.generate(1)
        assert_equal(node.getrawmempool(), [])

        self.log.info("A transaction with a kernel that pegs out to an ordinary script is accepted and mined")
        script = hex_str_to_bytes(funder.getaddressinfo(funder.getnewaddress(address_type='bech32'))['scriptPubKey'])
        kernel = make_kernel(11, script)
        hogex = self.check_mined(self.pegin_with_kernel("ordinary_script", kernel, 11))['tx'][-1]
        assert_equal([out['scriptPubKey']['hex'] for out in hogex['vout'][1:]], [script.hex()])
        assert_equal(hogex['vout'][1]['value'] * COIN, PEGIN_AMOUNT - KERNEL_FEE)

        self.log.info("One with a kernel that pegs out to a pegin script is refused")
        kernel = make_kernel(12, program_to_witness_script(9, bytes([7] * 32)))
        self.check_refused(self.pegin_with_kernel("pegin_script", kernel, 12), 'mweb-pegout-pegin-script')


if __name__ == '__main__':
    MWEBMempoolBlockRulesTest().main()
