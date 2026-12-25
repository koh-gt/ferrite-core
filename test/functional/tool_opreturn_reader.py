#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test contrib/opreturn/fec20_reader.py, the reference reader of FEC-20 tokens, against a real node.

The test sends FEC-20 operations from three addresses of its wallet, each transaction spending a coin of its sender
as the first input, and keeps a model of the balances: for each operation it states whether the FEC-20 rules (a
draft), and the reader's choices on the points they leave open, make it count and what it changes. After each part
it runs the reader and compares the balances the reader prints with the model:
- the README's three examples, byte for byte (the deploy, the mint, and the transfer, which pays the first output
  that is not an OP_RETURN output); more deploys, mints and transfers, and an invalid operation of each kind: a
  deploy of a ticker that exists, a deploy with lim above max, a deploy after OP_0 (not one push), mints above lim,
  of a ticker that is not deployed, with a number as the amount and with a repeated key, transfers above the
  balance, with a leading zero, to a bare multisig output and to a pay-to-public-key output whose key is not valid,
  and a transaction with two FEC-20 operations; a transfer to a pay-to-public-key output, credited to the address of
  the key's hash; a deploy in a coinbase, which counts, and a mint in one, which has no sender;
- a restart of the reader in the middle of the history: a first run with pages of one output stops after a few
  calls and has kept only part of the operations; a second run goes on from its state file;
- a reorganisation that undoes a transfer: the block that holds it is replaced by one in which its coin is spent
  by another transaction, and the reader gives the balances from before the transfer, in the run that meets the
  reorganisation and in the next;
- operations after the reorganisation are applied on the new branch;
- the bounds: mints that exhaust a supply, a deploy with a zero amount, one without lim, an escape, a ticker with an
  invisible character, a value that is not a string, data of 80 bytes (read) and of 81 bytes (void), a deploy after
  OP_PUSHDATA2 where a shorter push form fits and one of 80 bytes after OP_PUSHDATA1 with OP_RESERVED after it,
  numbers of 20 digits (a max of 2^64 counts) and of 21 (void), and a transfer without an output that can receive;
- the rules and choices that the draft brought: a key the reader does not know, also one that names the receiving
  output; "v" of 2 and of 1; tickers of 8 and 9 bytes; a second deploy that differs only in case, and a mint and a
  transfer that name the ticker in another case; a deploy of the reserved ticker fec; dec above 18; a token with
  decimals, with whole and decimal amounts, too many decimals, "0.5" and ".5", and amounts of 20 and 21 digits with a
  point; an FEC-20 operation beside an OP_RETURN output that is not one (a text, or the JSON after OP_0), which
  counts, and beside a void FEC-20 operation (of 81 bytes, or with an escape), which makes both void; and the
  receiver after an OP_RETURN output that decoderawtransaction does not call "nulldata";
- operations on which a right and a wrong reading of the rules differ: keys in reverse order and JSON white space of
  every kind, which count; data with a second object, an "op" of MINT, an unknown key in a mint and the key amt in a
  deploy, deploys of FEC and Fec, of an empty ticker and of tickers with a space or DEL, a dec of "05", a max and a
  lim with a point (the reader's reading), and a deploy with lim above max, which are void; a later valid deploy of
  that ticker, which counts (the reader's reading: a void deploy does not make its ticker exist); a dec of "0", which
  counts; amounts with a sign, white space, an exponent, a point without dec, more digits after the point than dec as
  written and no digit after the point, which are void; mints beside an object whose p is FEC-20, beside data that
  is not UTF-8 and beside an operation after a byte order mark, and one in an output that burns coins, which count; a
  mint beside an object with the escape of half a surrogate pair, which is void; a transfer of the sender's whole
  balance, which moves it; and three transactions mined in a chosen order in one block, where a mint before the
  deploy of its ticker is void and one after it counts;
- the receiver, for an output of every type that the node names: a transfer to it, and then a mint whose first input
  spends the coin it made, so that the node's paid_by says which address that coin sends from. The reader credits
  the transfer to exactly that address, a P2MR address and one of a witness version that is not defined yet among
  them, and to nobody when the coin has no sender's address;
- last, once MWEB is active: a transfer whose first output that is not an OP_RETURN output moves coins into MWEB (a
  peg-in), with an output to carol after it. The peg-in output has no address and cannot receive, so the transfer
  moves nothing.
The node relays non-standard transactions (-acceptnonstdtxn), so that a transaction with two OP_RETURN outputs, or
with an output of no value, can be mined.
"""
import json
import os
import subprocess
import sys
from decimal import Decimal

from test_framework.blocktools import create_block, create_coinbase
from test_framework.key import ECKey, compute_xonly_pubkey, sign_schnorr, tweak_add_privkey
from test_framework.messages import COIN, COutPoint, CTransaction, CTxIn, CTxInWitness, CTxOut, FromHex, sha256
from test_framework.script import (CScript, LegacySignatureHash, OP_0, OP_1, OP_2, OP_8, OP_9, OP_16,
                                   OP_CHECKMULTISIG, OP_CHECKSIG, OP_DUP, OP_EQUAL, OP_EQUALVERIFY, OP_HASH160, OP_NOP,
                                   OP_PUSHDATA1, OP_PUSHDATA2, OP_RESERVED, OP_RETURN, OP_TRUE, SIGHASH_ALL,
                                   SIGHASH_DEFAULT, SegwitV0SignatureHash, TaprootSignatureHash, hash160,
                                   p2mr_construct, taproot_construct)
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error, rpc_port

INDEX_ON = '-opreturnindex=1'
PROTOCOL = 'fec-20'
FEE = Decimal('0.0001')
DESTINATION_VALUE = Decimal('0.001')
# What the OP_RETURN output burns in the case that shows that its coin value plays no part.
BURNED_VALUE = Decimal('0.001')
READER_TIMEOUT = 120
# The coins each sender gets at the start: enough for the most operations it sends in one block (bob's eleven in
# test_bounds), since each spends a confirmed coin.
COINS_EACH = 12
# The FEC-20 rules: the data of a version 1 operation is at most this many bytes; one with more is void.
MAX_DATA_SIZE = 80
# The README's three examples, byte for byte. The FEC-20 rules (draft) say that they are valid version 1 operations of
# 72, 53 and 56 bytes that keep their meaning, and that the transfer pays the first output that is not an OP_RETURN
# output.
README_DEPLOY = '{"p":"fec-20","op":"deploy","tick":"FEXT","max":"60221400","lim":"3461"}'
README_MINT = '{"p":"fec-20","op":"mint","tick":"FEXT","amt":"3461"}'
README_TRANSFER = '{"p":"fec-20","op":"transfer","tick":"FEXT","amt":"500"}'
# On regtest the deployment of MWEB changes its state only at the end of a period of this many blocks.
VERSION_BITS_PERIOD = 144


def op_return(script):
    """An OP_RETURN script: the JSON text of an operation in one push, in the shortest form, or a CScript as it is."""
    return script if isinstance(script, CScript) else CScript([OP_RETURN, script.encode('utf-8')])


def units(text, dec):
    """An amount written as in an operation, in units of 10^-dec of its token: the model keeps amounts so."""
    return int(Decimal(text).scaleb(dec))


def written(value, dec):
    """An amount in units of 10^-dec as the reader prints it: with exactly dec digits after the point, if any."""
    return format(Decimal(value).scaleb(-dec), 'f')


class Model:
    """The balances that the rules and the reader's choices give, kept by the test for each operation it sends. A
    token is kept under its ticker in lower case, as the rules compare tickers without regard to case, and shown with
    the ticker of its deploy. Amounts are in units of 10^-dec."""

    def __init__(self):
        self.tokens = {}

    def deploy(self, tick, most, limit, dec=0):
        self.tokens[tick.lower()] = {'tick': tick, 'dec': dec, 'max': most, 'lim': limit, 'minted': 0, 'balances': {}}

    def mint(self, tick, address, amount):
        token = self.tokens[tick.lower()]
        token['minted'] += amount
        token['balances'][address] = token['balances'].get(address, 0) + amount

    def transfer(self, tick, sender, receiver, amount):
        balances = self.tokens[tick.lower()]['balances']
        balances[sender] -= amount
        balances[receiver] = balances.get(receiver, 0) + amount

    def balance(self, tick, address):
        return self.tokens[tick.lower()]['balances'].get(address, 0)

    def report(self):
        """The tokens as the reader prints them: every amount a string, no address without tokens."""
        return {t['tick']: {'dec': str(t['dec']), 'max': written(t['max'], t['dec']),
                            'lim': written(t['lim'], t['dec']), 'minted': written(t['minted'], t['dec']),
                            'balances': {a: written(v, t['dec']) for a, v in sorted(t['balances'].items()) if v > 0}}
                for t in self.tokens.values()}


class OpReturnReaderTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.extra_args = [[INDEX_ON, '-acceptnonstdtxn=1']]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def run_reader(self, *extra, state_file=None):
        """Runs the reader against node 0 with the test's state file; returns its standard output and error."""
        node = self.nodes[0]
        reader = os.path.join(self.config['environment']['SRCDIR'], 'contrib', 'opreturn', 'fec20_reader.py')
        command = [sys.executable, '-I', reader, '--regtest', '--datadir', node.datadir,
                   '--rpcurl', 'http://127.0.0.1:%d/' % rpc_port(node.index),
                   '--state', state_file or self.state_file] + list(extra)
        done = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True,
                              timeout=READER_TIMEOUT, check=True)
        return done.stdout, done.stderr

    def check_balances(self, output=None):
        """Compares what the reader printed once it had caught up with the model and the node's tip. Runs the reader
        with --once for it, unless the output of such a run is given."""
        node = self.nodes[0]
        if output is None:
            output, _ = self.run_reader('--once')
        printed = json.loads(output)
        assert_equal(printed['tokens'], self.model.report())
        assert_equal(printed['through'], {'height': node.getblockcount(), 'hash': node.getbestblockhash()})
        return printed

    def kept_operations(self):
        with open(self.state_file, encoding='utf-8') as f:
            return len(json.load(f)['operations'])

    def coin_of(self, address):
        """A confirmed coin of the address with room for a fee and a payment."""
        coins = [c for c in self.nodes[0].listunspent(1, 9999999, [address]) if c['amount'] > Decimal('0.1')]
        assert coins, address
        return coins[0]

    def build(self, sender, scripts, receiver=None, change=True, receiver_first=True, burn=0):
        """A signed transaction that spends a coin of the sender as its only input. Its outputs: a payment to the
        receiver, when there is one (an address, or an output script as a CScript), and an OP_RETURN output for each
        of the scripts, which burns the coins of burn, the payment first unless receiver_first is False; then the
        change to the sender unless change is False (the whole coin then pays the fee). Each of the scripts is the JSON
        text of an operation, written as one push, or a whole CScript."""
        node = self.nodes[0]
        coin = self.coin_of(sender)
        payment = []
        if receiver is not None:
            if not isinstance(receiver, CScript):
                receiver = CScript(bytes.fromhex(node.getaddressinfo(receiver)['scriptPubKey']))
            payment = [CTxOut(int(DESTINATION_VALUE * COIN), receiver)]
        data = [CTxOut(int(burn * COIN), op_return(script)) for script in scripts]
        outputs = payment + data if receiver_first else data + payment
        rest = coin['amount'] - FEE - (DESTINATION_VALUE if receiver is not None else 0) - burn * len(scripts)
        inputs = [{'txid': coin['txid'], 'vout': coin['vout']}]
        raw = node.createrawtransaction(inputs, [{sender: rest}] if change else [])
        # createrawtransaction writes the change only: the outputs before it go in here, so that any script can be one.
        tx = FromHex(CTransaction(), raw)
        tx.vout[0:0] = outputs
        return node.signrawtransactionwithwallet(tx.serialize().hex())['hex'], coin

    def send(self, sender, scripts, receiver=None, change=True, receiver_first=True, burn=0):
        signed, _ = self.build(sender, scripts, receiver, change, receiver_first, burn)
        # No limit on the fee rate: a transaction without change pays its whole coin as the fee.
        return self.nodes[0].sendrawtransaction(signed, 0)

    def operation(self, op, tick, **fields):
        """The JSON text of an FEC-20 operation, written as the README writes it, without escapes."""
        body = {'p': PROTOCOL, 'op': op, 'tick': tick}
        body.update({key: str(value) for key, value in fields.items()})
        return json.dumps(body, separators=(',', ':'), ensure_ascii=False)

    def padded(self, text, size):
        """The JSON text of an operation with spaces before its closing brace, which JSON allows, to size bytes."""
        text = text[:-1] + ' ' * (size - len(text)) + '}'
        assert_equal(len(text), size)
        return text

    def mine(self):
        node = self.nodes[0]
        node.generatetoaddress(1, node.getnewaddress())
        assert_equal(node.getrawmempool(), [])

    def mine_coinbase_operation(self, text):
        """Mines a block that holds only its coinbase, whose second output carries the operation."""
        node = self.nodes[0]
        tip = node.getblockheader(node.getbestblockhash())
        coinbase = create_coinbase(tip['height'] + 1, extra_output_script=op_return(text))
        block = create_block(int(tip['hash'], 16), coinbase, tip['time'] + 1, version=tip['version'])
        block.solve()
        node.submitblock(block.serialize().hex())
        assert_equal(node.getbestblockhash(), block.hash)

    def run_test(self):
        node = self.nodes[0]
        self.state_file = os.path.join(self.options.tmpdir, 'fec20-state.json')
        self.model = Model()
        self.alice, self.bob, self.carol = (node.getnewaddress(name) for name in ('alice', 'bob', 'carol'))
        # Each sender spends a confirmed coin per operation, and its change confirms only with the next block.
        for address in (self.alice, self.bob, self.carol):
            for _ in range(COINS_EACH):
                node.sendtoaddress(address, 1)
        self.mine()

        self.test_operations()
        self.test_restart()
        self.test_reorg()
        self.test_bounds()
        self.test_rules()
        self.test_readings()
        self.test_receivers()
        # Last, as it activates MWEB: from then on a block needs MWEB data, which mine_coinbase_operation() leaves out.
        self.test_pegin()

    def test_operations(self):
        self.log.info("Deploys, mints and transfers, and an invalid operation of each kind")
        node, alice, bob, carol, model = self.nodes[0], self.alice, self.bob, self.carol, self.model
        # A block orders its transactions by fee rate, not in the order they were sent: an operation whose effect
        # depends on one sent before it is mined in a later block. FEXT is deployed, minted and transferred with the
        # README's three examples.
        assert_equal([len(README_DEPLOY), len(README_MINT), len(README_TRANSFER)], [72, 53, 56])
        self.send(alice, [README_DEPLOY])
        model.deploy('FEXT', 60221400, 3461)
        self.mine()
        # Invalid deploys: the ticker exists (the rules make such a deploy void), and lim above max.
        self.send(bob, [self.operation('deploy', 'FEXT', max=5, lim=5)])
        self.send(bob, [self.operation('deploy', 'BAD', max=10, lim=20)])
        # Not one push with nothing beside it: OP_0 adds nothing to the data and sets no flag, so that only the
        # script's size tells it apart from one push.
        self.send(bob, [CScript([OP_RETURN, OP_0, self.operation('deploy', 'OPZERO', max=5, lim=5).encode('utf-8')])])
        self.mine()
        self.send(alice, [README_MINT])
        model.mint('FEXT', alice, 3461)
        # Invalid mints: above lim, of a ticker that is not deployed, a number as the amount, a repeated key.
        self.send(bob, [self.operation('mint', 'FEXT', amt=3462)])
        self.send(bob, [self.operation('mint', 'NOPE', amt=5)])
        self.send(bob, ['{"p":"fec-20","op":"mint","tick":"FEXT","amt":5}'])
        self.send(bob, ['{"p":"fec-20","op":"mint","tick":"FEXT","amt":"5","amt":"7"}'])
        self.send(bob, [self.operation('mint', 'FEXT', amt=500)])
        model.mint('FEXT', bob, 500)
        self.mine()

        # The README's transfer, with the OP_RETURN output first: carol's output, the first that is not an OP_RETURN
        # output, receives.
        self.send(alice, [README_TRANSFER], receiver=carol, receiver_first=False)
        model.transfer('FEXT', alice, carol, 500)
        # Invalid transfers: above the balance (bob holds 500), and an amount with a leading zero.
        self.send(bob, [self.operation('transfer', 'FEXT', amt=600)], receiver=carol)
        self.send(bob, [self.operation('transfer', 'FEXT', amt='0100')], receiver=carol)
        # The rules leave open what an output that pays no ordinary single address receives; the reader takes a
        # receiver's address as paid_by takes a sender's. Invalid: to a bare multisig output of one key.
        # decoderawtransaction gives it the key's address, but a coin of it has no sender's address in paid_by.
        key = node.getaddressinfo(node.getnewaddress('', 'legacy'))['pubkey']
        multisig = CScript([OP_1, bytes.fromhex(key), OP_1, OP_CHECKMULTISIG])
        self.send(bob, [self.operation('transfer', 'FEXT', amt=100)], receiver=multisig)
        # To a pay-to-public-key output, which decoderawtransaction gives no address: the reader credits the address
        # of the key's hash, the one paid_by gives the coin, here the wallet's legacy address of that key.
        receiver = node.getnewaddress('', 'legacy')
        pubkey = CScript([bytes.fromhex(node.getaddressinfo(receiver)['pubkey']), OP_CHECKSIG])
        self.send(alice, [self.operation('transfer', 'FEXT', amt=40)], receiver=pubkey)
        model.transfer('FEXT', alice, receiver, 40)
        # Invalid: to a pay-to-public-key output whose key is not a point of the curve (its x is above the field's
        # size). decoderawtransaction calls it "pubkey", but the node refuses the key, and no coin of it can be spent.
        bad_key = bytes([2]) + bytes([0xff]) * 32
        assert_raises_rpc_error(-5, 'is invalid', node.getdescriptorinfo, 'pkh(%s)' % bad_key.hex())
        self.send(bob, [self.operation('transfer', 'FEXT', amt=10)], receiver=CScript([bad_key, OP_CHECKSIG]))
        # Two FEC-20 operations in one transaction: the rules leave open whether none or each counts, and the reader
        # counts none. Not standard; mined here thanks to -acceptnonstdtxn.
        self.send(alice, [self.operation('mint', 'FEXT', amt=10), self.operation('mint', 'FEXT', amt=20)])
        self.mine()

        # A coinbase has no sender's address: a mint in it is void, and a deploy, for which the rules leave this
        # open, counts for the reader.
        self.mine_coinbase_operation(self.operation('deploy', 'CBASE', max=100, lim=10))
        model.deploy('CBASE', 100, 10)
        self.mine_coinbase_operation(self.operation('mint', 'CBASE', amt=10))
        # Every operation above is a candidate the reader keeps, the one after OP_0 and the two of the transaction
        # with two FEC-20 operations included.
        self.operations = 20

    def test_restart(self):
        self.log.info("A restart of the reader in the middle of the history")
        output, _ = self.run_reader('--page-size', '1', '--max-calls', '4')
        # It stopped before it caught up, so it printed nothing, and it kept only some of the operations.
        assert_equal(output, '')
        kept = self.kept_operations()
        assert 0 < kept < self.operations, kept
        printed = self.check_balances()
        assert_equal(self.kept_operations(), self.operations)
        self.log.info("Balances after the first part: %s", json.dumps(printed['tokens']['FEXT']['balances']))

    def test_reorg(self):
        self.log.info("A reorganisation that undoes a transfer")
        node, model = self.nodes[0], self.model
        signed, coin = self.build(self.carol, [self.operation('transfer', 'FEXT', amt=200)], receiver=self.bob)
        transfer = node.sendrawtransaction(signed)
        self.mine()
        model.transfer('FEXT', self.carol, self.bob, 200)
        self.check_balances()

        # The block that holds the transfer is replaced by one at the same height that spends the transfer's coin in
        # another transaction, so the transfer cannot be mined again.
        held = node.getbestblockhash()
        node.invalidateblock(held)
        assert transfer in node.getrawmempool()
        other = node.createrawtransaction([{'txid': coin['txid'], 'vout': coin['vout']}],
                                          [{self.carol: coin['amount'] - FEE}])
        other = node.signrawtransactionwithwallet(other)['hex']
        node.generateblock(node.getnewaddress(), [other])
        assert transfer not in node.getrawmempool()
        model.transfer('FEXT', self.bob, self.carol, 200)
        # The run that meets the reorganisation prints the balances of the new branch, and so does a later run, which
        # applies the kept operations from its state file.
        output, errors = self.run_reader('--once')
        assert 'reorganisation' in errors, errors
        self.check_balances(output)
        self.check_balances()

        self.log.info("Operations on the new branch are applied")
        self.send(self.carol, [self.operation('mint', 'FEXT', amt=50)])
        model.mint('FEXT', self.carol, 50)
        self.mine()
        printed = self.check_balances()
        assert_equal(printed['tokens']['FEXT']['minted'], '4011')

    def test_bounds(self):
        self.log.info("The bounds of the rules and of the reader's choices")
        bob, carol, model = self.bob, self.carol, self.model
        self.send(carol, [self.operation('deploy', 'CAP', max=150, lim=100)])
        model.deploy('CAP', 150, 100)
        # Invalid deploys: a zero amount, no lim (the rules leave open whether lim may be left out; the reader requires
        # it), and an escape (here one that spells the ticker ESC; the rules leave escapes open, and the reader makes
        # data with one void).
        self.send(bob, [self.operation('deploy', 'ZERO', max=10, lim=0)])
        self.send(bob, ['{"p":"fec-20","op":"deploy","tick":"NOLIM","max":"10"}'])
        self.send(bob, ['{"p":"fec-20","op":"deploy","tick":"E\\u0053C","max":"5","lim":"5"}'])
        # Invalid deploys: a ticker that ends in a zero-width space, so that it looks like FEXT, and an object with a
        # value that is not a string, which is not an FEC-20 operation.
        self.send(bob, [self.operation('deploy', 'FEXT\u200b', max=5, lim=5)])
        self.send(bob, ['{"p":"fec-20","op":"deploy","tick":"NSTR","max":"5","lim":"5","n":1}'])
        # The rules allow a version 1 operation at most 80 bytes of data: 81 bytes are void, 80 are read.
        for size, valid in ((MAX_DATA_SIZE + 1, False), (MAX_DATA_SIZE, True)):
            tick = 'L%d' % size
            self.send(bob, [self.padded(self.operation('deploy', tick, max=5, lim=5), size)])
            if valid:
                model.deploy(tick, 5, 5)
        # Invalid deploys whose data is not one push in the shortest form with nothing beside it: after OP_PUSHDATA2,
        # where a direct push fits, and data of 80 bytes after OP_PUSHDATA1, its shortest form, with OP_RESERVED after
        # it. The flags of both are those of one push; only the script's size tells.
        text = self.operation('deploy', 'PD2', max=5, lim=5).encode('utf-8')
        self.send(bob, [CScript(bytes([OP_RETURN, OP_PUSHDATA2]) + len(text).to_bytes(2, 'little') + text)])
        text = self.padded(self.operation('deploy', 'RSV', max=5, lim=5), MAX_DATA_SIZE).encode('utf-8')
        self.send(bob, [CScript(bytes([OP_RETURN, OP_PUSHDATA1, len(text)]) + text + bytes([OP_RESERVED]))])
        # The rules leave the largest number open, 2^64 - 1 or 20 digits, and the reader allows 20 digits: a max of
        # 2^64, which has 20, counts, and one of 10^20, which has 21, is void. With one-letter tickers the data has at
        # most 80 bytes, so that its size does not decide first.
        for tick, most, valid in (('B', 2 ** 64, True), ('C', 10 ** 20, False)):
            text = self.operation('deploy', tick, max=most, lim=5)
            assert len(text) <= MAX_DATA_SIZE, len(text)
            self.send(bob, [text])
            if valid:
                model.deploy(tick, most, 5)
        self.mine()
        # Mints that exhaust the supply: 100 of 150, then 100 more is refused while 50 is not, and then 1 is refused.
        for amount, valid in ((100, True), (100, False), (50, True), (1, False)):
            self.send(carol, [self.operation('mint', 'CAP', amt=amount)])
            if valid:
                model.mint('CAP', carol, amount)
            self.mine()
        # A transfer whose transaction has no output but the OP_RETURN output, so no receiver: it moves nothing.
        self.send(carol, [self.operation('transfer', 'CAP', amt=10)], change=False)
        self.mine()
        self.check_balances()

    def test_rules(self):
        self.log.info("The rules that the FEC-20 rules (draft) decide, and the reader's choices on their open points")
        alice, bob, carol, model = self.alice, self.bob, self.carol, self.model
        # Deploys in one block, and operations that depend on none of them.
        # Tickers are compared without regard to case: a deploy of fext, which exists as FEXT, is void, and so is a
        # deploy of fec, a ticker reserved in any case. A ticker of 8 bytes counts; one of 9 bytes is void.
        self.send(bob, [self.operation('deploy', 'fext', max=5, lim=5)])
        self.send(bob, [self.operation('deploy', 'fec', max=5, lim=5)])
        self.send(bob, [self.operation('deploy', 'EIGHTBYT', max=5, lim=5)])
        model.deploy('EIGHTBYT', 5, 5)
        self.send(bob, [self.operation('deploy', 'NINEBYTES', max=5, lim=5)])
        # A key the reader does not know makes the operation void.
        self.send(bob, [self.operation('deploy', 'UNK', max=5, lim=5, z=1)])
        # "v":"2" marks a version 2 operation, which the draft does not specify yet, and the draft gives "v":"1" no
        # meaning: the reader applies neither.
        self.send(bob, [self.operation('deploy', 'VTWO', max=5, lim=5, v=2)])
        self.send(bob, [self.operation('deploy', 'VONE', max=5, lim=5, v=1)])
        # dec is from 0 to 18.
        self.send(bob, [self.operation('deploy', 'DEC19', max=5, lim=5, dec=19)])
        # A mint that names the ticker in another case mints the token, which keeps the ticker of its deploy.
        self.send(bob, [self.operation('mint', 'fext', amt=5)])
        model.mint('FEXT', bob, 5)
        # Tokens with decimals; the model keeps their amounts in units of 10^-dec. The lim of DC is far above its mints,
        # so that only its decimals make a mint below void.
        self.send(carol, [self.operation('deploy', 'DC', max=1000, lim=100, dec=2)])
        model.deploy('DC', units('1000', 2), units('100', 2), 2)
        self.send(carol, [self.operation('deploy', 'DEC18', max=1000, lim=999, dec=18)])
        model.deploy('DEC18', units('1000', 18), units('999', 18), 18)
        # A mint beside an OP_RETURN output that is not an FEC-20 operation counts: a text, and the JSON of a mint
        # after OP_0, which the reader does not read as an operation (not one push).
        self.send(alice, [self.operation('mint', 'FEXT', amt=7), 'Hello'])
        model.mint('FEXT', alice, 7)
        not_one_push = CScript([OP_RETURN, OP_0, self.operation('mint', 'FEXT', amt=1).encode('utf-8')])
        self.send(alice, [self.operation('mint', 'FEXT', amt=8), not_one_push])
        model.mint('FEXT', alice, 8)
        # A mint beside an FEC-20 operation that is void counts no more than one beside a valid one: beside a mint of
        # 81 bytes, which the filter of the reader does not return, and beside a mint with an escape.
        self.send(alice, [self.operation('mint', 'FEXT', amt=9),
                          self.padded(self.operation('mint', 'FEXT', amt=1), MAX_DATA_SIZE + 1)])
        self.send(alice, [self.operation('mint', 'FEXT', amt=11),
                          '{"p":"fec-20","op":"mint","tick":"FE\\u0058T","amt":"1"}'])
        self.mine()

        # Amounts of a token with decimals: a whole amount, one with fewer decimals than dec and one below 1 written
        # with a zero before the point count; more decimals than dec and ".5" are void, and so is a point in an amount
        # of a token without decimals.
        self.send(carol, [self.operation('mint', 'DC', amt='2.5')])
        model.mint('DC', carol, units('2.5', 2))
        self.send(carol, [self.operation('mint', 'DC', amt=3)])
        model.mint('DC', carol, units('3', 2))
        self.send(bob, [self.operation('mint', 'DC', amt='0.5')])
        model.mint('DC', bob, units('0.5', 2))
        self.send(bob, [self.operation('mint', 'DC', amt='1.255')])
        self.send(bob, [self.operation('mint', 'DC', amt='.5')])
        self.send(bob, [self.operation('mint', 'FEXT', amt='1.5')])
        # A number has at most 20 digits, the point not counted.
        self.send(carol, [self.operation('mint', 'DEC18', amt='12.123456789012345678')])
        model.mint('DEC18', carol, units('12.123456789012345678', 18))
        self.send(carol, [self.operation('mint', 'DEC18', amt='123.123456789012345678')])
        # A transfer that names the ticker in another case moves the token.
        self.send(bob, [self.operation('transfer', 'Fext', amt=3)], receiver=carol)
        model.transfer('FEXT', bob, carol, 3)
        # The draft lets a transfer name its receiving output with a key whose name is open: until it is named, the
        # reader knows no such key, and the transfer is void.
        self.send(alice, [self.operation('transfer', 'FEXT', amt=10, vout=0)], receiver=carol)
        # The receiver is the first output that is not an OP_RETURN output, here after one whose script is not pushes
        # only after OP_RETURN, which decoderawtransaction calls "nonstandard", not "nulldata".
        self.send(alice, [self.operation('transfer', 'FEXT', amt=15), CScript([OP_RETURN, OP_NOP])], receiver=carol,
                  receiver_first=False)
        model.transfer('FEXT', alice, carol, 15)
        self.mine()
        # A transfer of a token with decimals.
        self.send(carol, [self.operation('transfer', 'DC', amt='0.75')], receiver=alice)
        model.transfer('DC', carol, alice, units('0.75', 2))
        self.mine()
        self.check_balances()

    def test_readings(self):
        self.log.info("Operations on which a right and a wrong reading of the rules differ")
        node, alice, bob, carol, model = self.nodes[0], self.alice, self.bob, self.carol, self.model
        # Keys may come in any order, and JSON white space, tabs and line ends among it, may stand around the object
        # and between its parts: both deploys count. Data with a second object after the first is not JSON holding
        # one object, so it is not an FEC-20 operation.
        self.send(carol, ['{"tick":"KEYORDER","lim":"5","max":"5","op":"deploy","p":"fec-20"}'])
        model.deploy('KEYORDER', 5, 5)
        self.send(carol, ['\t{ "p" : "fec-20" ,\n"op":"deploy", "tick":"SPACED","max":"5","lim":"5" }\r\n'])
        model.deploy('SPACED', 5, 5)
        self.send(bob, [self.operation('deploy', 'TWOOBJ', max=5, lim=5) + '{}'])
        # "p" is exactly "fec-20", and an FEC-20 operation is well-formed UTF-8: beside an object whose "p" is "FEC-20",
        # and beside one that has a byte that is not UTF-8, a mint is the transaction's only FEC-20 operation and
        # counts.
        self.send(alice, [self.operation('mint', 'FEXT', amt=6), '{"p":"FEC-20","op":"mint","tick":"FEXT","amt":"1"}'])
        model.mint('FEXT', alice, 6)
        self.send(alice, [self.operation('mint', 'FEXT', amt=4), CScript([OP_RETURN, b'{"p":"fec-20","x":"\xff"}'])])
        model.mint('FEXT', alice, 4)
        # Two texts on which the JSON readers of programming languages differ, which the draft does not name. Data
        # that begins with a byte order mark is not JSON for the reader, so it is no FEC-20 operation: the mint beside
        # it counts. A string with the escape of half a surrogate pair is JSON for the reader, so the data is an FEC-20
        # operation, void for its backslash: the mint beside it is void too.
        with_mark = CScript([OP_RETURN, b'\xef\xbb\xbf' + self.operation('mint', 'FEXT', amt=1).encode('utf-8')])
        self.send(alice, [self.operation('mint', 'FEXT', amt=3), with_mark])
        model.mint('FEXT', alice, 3)
        self.send(alice, [self.operation('mint', 'FEXT', amt=2), '{"p":"fec-20","x":"\\ud800"}'])
        # An "op" other than deploy, mint and transfer has no effect, also one that differs from mint only in case. A
        # key the reader does not know makes a mint void, as it does a deploy, and so does amt in a deploy: the reader
        # reads the keys of each operation as that operation's own.
        self.send(alice, ['{"p":"fec-20","op":"MINT","tick":"FEXT","amt":"5"}'])
        self.send(alice, [self.operation('mint', 'FEXT', amt=5, x=1)])
        self.send(bob, [self.operation('deploy', 'AMTKEY', max=5, lim=5, amt=3)])
        # FEC is reserved in any case, and a ticker is 1 to 8 bytes of printable ASCII with no space: DEL (0x7f) is
        # ASCII, but not printable. All these deploys are void.
        for tick in ('FEC', 'Fec', '', 'A B', 'DEL\x7f'):
            self.send(bob, [self.operation('deploy', tick, max=5, lim=5)])
        # "dec" may be 0, and has no leading zero.
        self.send(bob, [self.operation('deploy', 'ZERODEC', max=5, lim=5, dec=0)])
        model.deploy('ZERODEC', 5, 5, 0)
        self.send(bob, [self.operation('deploy', 'LEADZERO', max=5, lim=5, dec='05')])
        # A void deploy does not make its ticker exist (the reader's reading): REDO with lim above max is void, and
        # the valid deploy of REDO in the next block counts.
        self.send(bob, [self.operation('deploy', 'REDO', max=5, lim=9)])
        # The draft does not say whether max and lim are amounts, which may have a point when dec is above 0, and the
        # convention's README says of each "Must be an integer". The reader reads only amt as an amount: a point in
        # max or in lim makes a deploy void.
        self.send(carol, [self.operation('deploy', 'MAXPOINT', max='10.5', lim=1, dec=1)])
        self.send(carol, [self.operation('deploy', 'LIMPOINT', max=10, lim='1.5', dec=1)])
        # Void amounts: a sign, white space, an exponent, and a point in an amount of a token without decimals. The
        # reader counts the digits after a point as written and requires at least one, so that "2.500" of DC, whose
        # dec is 2, and "1." are void too.
        for amt in ('+5', '5 '):
            self.send(alice, [self.operation('mint', 'FEXT', amt=amt)])
        for amt in ('5e0', '1.0'):
            self.send(carol, [self.operation('mint', 'FEXT', amt=amt)])
        for amt in ('2.500', '1.'):
            self.send(carol, [self.operation('mint', 'DC', amt=amt)])
        # The coin value of the OP_RETURN output plays no part: a mint in an output that burns coins counts.
        self.send(carol, [self.operation('mint', 'FEXT', amt=7)], burn=BURNED_VALUE)
        model.mint('FEXT', carol, 7)
        self.mine()
        self.send(bob, [self.operation('deploy', 'REDO', max=5, lim=5)])
        model.deploy('REDO', 5, 5)
        # A transfer of exactly the sender's whole balance moves it: only an amt above the balance moves nothing.
        whole = model.balance('FEXT', carol)
        self.send(carol, [self.operation('transfer', 'FEXT', amt=whole)], receiver=bob)
        model.transfer('FEXT', carol, bob, whole)
        self.mine()
        # Chain order in a block is the position of the transactions: built without being sent, these three are mined
        # in this order. The mint before the deploy of its ticker is void, and the one after it counts.
        block = [self.build(alice, [self.operation('mint', 'INBLOCK', amt=1)])[0],
                 self.build(bob, [self.operation('deploy', 'INBLOCK', max=5, lim=5)])[0],
                 self.build(carol, [self.operation('mint', 'INBLOCK', amt=2)])[0]]
        node.generateblock(node.getnewaddress(), block)
        model.deploy('INBLOCK', 5, 5)
        model.mint('INBLOCK', carol, 2)
        self.check_balances()

    def test_receivers(self):
        self.log.info("An output of every type receives at the address its coin sends from, or not at all")
        node, alice, model = self.nodes[0], self.alice, self.model
        # Keys of the test's own, so that the test signs for the coins itself, whatever wallet the node has. The coin
        # that pays to a public key has a key of its own: its address is that of the key's hash, which would
        # otherwise be the address of the coin that pays to that hash.
        key, lone_key = ECKey(), ECKey()
        key.generate()
        lone_key.generate()
        pubkey, lone_pubkey = key.get_pubkey().get_bytes(), lone_key.get_pubkey().get_bytes()
        key_hash = CScript([OP_DUP, OP_HASH160, hash160(pubkey), OP_EQUALVERIFY, OP_CHECKSIG])
        taproot = taproot_construct(compute_xonly_pubkey(key.get_bytes())[0])
        p2mr = p2mr_construct([('leaf', CScript([OP_TRUE]))])
        anyone = bytes([OP_TRUE])  # a script that anyone can spend, behind a script hash
        program = bytes(range(1, 33))
        value = int(DESTINATION_VALUE * COIN)

        def signature_of(signer):
            def signature(tx, script):
                sighash, error = LegacySignatureHash(script, tx, 0, SIGHASH_ALL)
                assert error is None, error
                return signer.sign_ecdsa(sighash) + bytes([SIGHASH_ALL])
            return signature

        def in_script_sig(*items):
            """Spends a coin with what its script needs in the scriptSig, given as a function of the transaction."""
            def spend(tx, script):
                tx.vin[0].scriptSig = CScript([item(tx, script) if callable(item) else item for item in items])
            return spend

        def in_witness(*items):
            """Spends a coin with what its script needs in the witness, given as a function of the transaction."""
            def spend(tx, script):
                tx.wit.vtxinwit = [CTxInWitness()]
                stack = [item(tx, script) if callable(item) else item for item in items]
                tx.wit.vtxinwit[0].scriptWitness.stack = stack
            return spend

        def key_hash_signature(tx, script):
            return key.sign_ecdsa(SegwitV0SignatureHash(key_hash, tx, 0, SIGHASH_ALL, value)) + bytes([SIGHASH_ALL])

        def taproot_signature(tx, script):
            sighash = TaprootSignatureHash(tx, [CTxOut(value, script)], SIGHASH_DEFAULT, 0)
            return sign_schnorr(tweak_add_privkey(key.get_bytes(), taproot.tweak), sighash)

        # The type as decoderawtransaction names it, an output script of that type, how a coin of it is spent, and
        # whether the node gives the coin an address in paid_by. P2MR is not active on regtest, where anyone can spend
        # its coin; the witness of a script path is given all the same. The two forms of MWEB have their meaning
        # only once MWEB is active (test_pegin has a real peg-in): here they are scripts of witness versions that
        # nobody has to sign for.
        kinds = [
            ('pubkey', CScript([lone_pubkey, OP_CHECKSIG]), in_script_sig(signature_of(lone_key)), True),
            ('pubkeyhash', key_hash, in_script_sig(signature_of(key), pubkey), True),
            ('scripthash', CScript([OP_HASH160, hash160(anyone), OP_EQUAL]), in_script_sig(anyone), True),
            ('multisig', CScript([OP_1, pubkey, OP_1, OP_CHECKMULTISIG]), in_script_sig(OP_0, signature_of(key)),
             False),
            ('witness_v0_keyhash', CScript([OP_0, hash160(pubkey)]), in_witness(key_hash_signature, pubkey), True),
            ('witness_v0_scripthash', CScript([OP_0, sha256(anyone)]), in_witness(anyone), True),
            ('witness_v1_taproot', taproot.scriptPubKey, in_witness(taproot_signature), True),
            ('witness_v2_p2mr', p2mr.scriptPubKey,
             in_witness(bytes(p2mr.leaves['leaf'].script), p2mr.leaves['leaf'].control_block), True),
            ('witness_unknown', CScript([OP_2, program[:20]]), in_witness(), True),
            ('witness_unknown', CScript([OP_16, program[:2]]), in_witness(), True),
            ('witness_mweb_pegin', CScript([OP_9, program]), in_witness(), False),
            ('witness_mweb_hogaddr', CScript([OP_8, program]), in_witness(), False),
            ('nonstandard', CScript([OP_TRUE]), in_script_sig(), False),
        ]
        assert model.balance('FEXT', alice) >= len(kinds)
        transfers = {}
        for name, script, _, has_address in kinds:
            decoded = node.decodescript(script.hex())
            assert_equal(decoded['type'], name)
            # What decoderawtransaction lists for such an output: the one address of a type that has one; none for
            # a pay-to-public-key output, whose coin has the address of the key's hash all the same; and the key's
            # address for a bare multisig output of one key, whose coin has none.
            listed = 0 if name == 'pubkey' else 1 if has_address or name == 'multisig' else 0
            assert_equal(len(decoded.get('addresses', [])), listed)
            # The node's mempool takes an output in the form of a peg-in only with the MWEB part of a peg-in: this
            # transfer goes into a block directly, below.
            if name == 'witness_mweb_pegin':
                continue
            # alice spends one confirmed coin for each transfer, and has COINS_EACH of them.
            if len(transfers) == COINS_EACH - 1:
                self.mine()
            transfers[script] = self.send(alice, [self.operation('transfer', 'FEXT', amt=1)], receiver=script)
        self.mine()
        for name, script, _, _ in kinds:
            if name == 'witness_mweb_pegin':
                signed, _ = self.build(alice, [self.operation('transfer', 'FEXT', amt=1)], receiver=script)
                assert_raises_rpc_error(-26, 'pegin-count-mismatch', node.sendrawtransaction, signed, 0)
                node.generateblock(node.getnewaddress(), [signed])
                transfers[script] = node.decoderawtransaction(signed)['txid']
        spends = []
        for name, script, spend, _ in kinds:
            # A mint whose only input spends the coin that the transfer made: the coin is its sender.
            tx = CTransaction()
            tx.vin = [CTxIn(COutPoint(int(transfers[script], 16), 0))]
            tx.vout = [CTxOut(0, op_return(self.operation('mint', 'FEXT', amt=1)))]
            spend(tx, script)
            spends.append(tx.serialize().hex())
        block = node.generateblock(node.getnewaddress(), spends)['hash']
        # The coins of a block's transactions are looked up after the block is written.
        self.wait_until(lambda: all(row['paid_by']['type'] != 'pending'
                                    for row in node.getblockopreturns(block)['rows']))
        rows = node.getblockopreturns(block)['rows']
        assert_equal(len(rows), len(kinds))
        senders = set()
        for (name, script, _, has_address), row in zip(kinds, rows):
            assert_equal(row['paid_by']['script'], script.hex())
            assert_equal('address' in row['paid_by'], has_address)
            if has_address:
                # The transfer credits the address that the coin sends from, and the mint credits it too.
                sender = row['paid_by']['address']
                model.transfer('FEXT', alice, sender, 1)
                model.mint('FEXT', sender, 1)
                senders.add(sender)
        assert_equal(len(senders), len([kind for kind in kinds if kind[3]]))
        printed = self.check_balances()
        for sender in senders:
            assert_equal(printed['tokens']['FEXT']['balances'][sender], '2')

        # A format 2 reader saved no destination for the P2MR transfer. Replaying that file would still
        # omit the credit even after the reader learns to recognise the output.
        receiver = next(row['paid_by']['address'] for kind, row in zip(kinds, rows) if kind[0] == 'witness_v2_p2mr')
        self.check_upgrade(receiver)

    def check_upgrade(self, receiver):
        with open(self.state_file, encoding='utf-8') as f:
            old = json.load(f)
        old['format'] = 2
        transfer = next(op for op in old['operations'] if op['destination'] == receiver)
        transfer['destination'] = None
        path = self.state_file + '.v2'
        saved = json.dumps(old).encode()
        with open(path, 'wb') as f:
            f.write(saved)
        try:
            self.run_reader('--once', state_file=path)
        except subprocess.CalledProcessError as e:
            assert_equal(e.returncode, 1)
            assert 'new --state file' in e.stderr, e.stderr
        else:
            raise AssertionError('Resumed a format 2 file with a missing P2MR destination')
        with open(path, 'rb') as f:
            assert_equal(f.read(), saved)

        # Rebuild on a new path, then restart from that file. Both must match the model and tip.
        self.state_file += '.v3'
        self.check_balances()
        self.check_balances()

    def test_pegin(self):
        self.log.info("A transfer whose receiving output moves coins into MWEB")
        node, model = self.nodes[0], self.model
        # The holder is the one address of a wallet of its own, which gets FEXT from alice and a coin to peg in: when
        # that wallet pegs coins into MWEB, the first input of its transaction spends a coin of the holder. The wallet
        # is loaded only while it is used, as the test's other calls go to the node's first wallet.
        node.createwallet(wallet_name='pegin')
        holder = node.get_wallet_rpc('pegin').getnewaddress()
        node.unloadwallet('pegin')
        self.send(self.alice, [self.operation('transfer', 'FEXT', amt=100)], receiver=holder)
        model.transfer('FEXT', self.alice, holder, 100)
        node.sendtoaddress(holder, 1)
        carol = CScript(bytes.fromhex(node.getaddressinfo(self.carol)['scriptPubKey']))
        self.mine()
        # The chain grows a period at a time until MWEB is active for the next block. Its deployment starts only once
        # the chain's time has passed the deployment's start time, and the blocks that the test framework prepares
        # are older, so it becomes active some periods after them. The first block of MWEB holds this peg-in. The
        # wallet builds the peg-in without sending it (-walletbroadcast=0); the transfer and an output to carol are
        # added, and the wallet signs again.
        while not node.getblockchaininfo()['softforks']['mweb']['active']:
            node.generate((VERSION_BITS_PERIOD - 1 - node.getblockcount() % VERSION_BITS_PERIOD) or VERSION_BITS_PERIOD)
        self.restart_node(0, extra_args=[INDEX_ON, '-acceptnonstdtxn=1', '-walletbroadcast=0'])
        node.loadwallet('pegin')
        wallet = node.get_wallet_rpc('pegin')
        built = FromHex(CTransaction(), wallet.gettransaction(wallet.sendtoaddress(
            wallet.getnewaddress(address_type='mweb'), Decimal('0.5')))['hex'])
        assert built.mweb_tx is not None and built.vin
        pegin = [out for out in built.vout if node.decodescript(out.scriptPubKey.hex())['type'] == 'witness_mweb_pegin']
        assert_equal(len(pegin), 1)
        # The receiver is the first output that is not an OP_RETURN output: the peg-in output, which has no address
        # and so cannot receive (the reader's choice on an open point). The transfer moves nothing, although carol's
        # output after it could receive.
        built.vout = ([CTxOut(0, op_return(self.operation('transfer', 'FEXT', amt=10))), pegin[0], CTxOut(0, carol)]
                      + [out for out in built.vout if out is not pegin[0]])
        signed = wallet.signrawtransactionwithwallet(built.serialize_with_mweb().hex())
        assert signed['complete'], signed
        node.sendrawtransaction(signed['hex'], 0)
        node.unloadwallet('pegin')
        self.mine()
        self.check_balances()


if __name__ == '__main__':
    OpReturnReaderTest().main()
