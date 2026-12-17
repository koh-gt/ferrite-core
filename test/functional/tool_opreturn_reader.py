#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test contrib/opreturn/fec20_reader.py, the reference reader of FEC-20 tokens, against a real node.

The test sends fec-20 operations from three addresses of its wallet, each transaction spending a coin of its sender
as the first input, and keeps a model of the balances: for each operation it states whether the reader's
assumptions accept it and what it changes. After each part it runs the reader and compares the balances the reader
prints with the model:
- deploys, mints and transfers, and an invalid operation of each kind: a deploy of a ticker that exists, a deploy
  with lim above max, a deploy after OP_0 (not one push), mints above lim, of a ticker that is not deployed, with a
  number as the amount and with a repeated key, transfers above the balance, with a leading zero, to a bare multisig
  output and to a pay-to-public-key output whose key is not valid, and a transaction with two OP_RETURN outputs; a
  transfer to a pay-to-public-key output, credited to the address of the key's hash; a deploy in a coinbase, which
  counts, and a mint in one, which has no sender;
- a restart of the reader in the middle of the history: a first run with pages of one output stops after a few
  calls and has kept only part of the operations; a second run goes on from its state file;
- a reorganisation that undoes a transfer: the block that holds it is replaced by one in which its coin is spent
  by another transaction, and the reader gives the balances from before the transfer, in the run that meets the
  reorganisation and in the next;
- operations after the reorganisation are applied on the new branch;
- the bounds of the assumptions: mints that exhaust a supply, a deploy with a zero amount, one without lim and one
  with a max of 2^64, an escape, a ticker with an invisible character, a value that is not a string, data of 79
  bytes (read) and of 80 bytes (not read), a deploy after OP_PUSHDATA2 where a shorter push form fits and one of 79
  bytes after OP_PUSHDATA1 with OP_RESERVED after it, and a transfer without a destination.
The node relays non-standard transactions (-acceptnonstdtxn), so that a transaction with two OP_RETURN outputs can
be mined.
"""
import json
import os
import subprocess
import sys
from decimal import Decimal

from test_framework.blocktools import create_block, create_coinbase
from test_framework.messages import COIN, CTransaction, CTxOut, FromHex
from test_framework.script import (CScript, OP_0, OP_1, OP_CHECKMULTISIG, OP_CHECKSIG, OP_PUSHDATA1, OP_PUSHDATA2,
                                   OP_RESERVED, OP_RETURN)
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error, rpc_port

INDEX_ON = '-opreturnindex=1'
PROTOCOL = 'fec-20'
FEE = Decimal('0.0001')
DESTINATION_VALUE = Decimal('0.001')
READER_TIMEOUT = 120
# The coins each sender gets at the start: enough for the most operations it sends in one block (bob's ten in
# test_bounds), since each spends a confirmed coin.
COINS_EACH = 12
# The reader's assumption: data of more bytes is not an operation (the README asks for JSON "smaller than 80 bytes").
MAX_DATA_SIZE = 79


def op_return(script):
    """An OP_RETURN script: the JSON text of an operation in one push, in the shortest form, or a CScript as it is."""
    return script if isinstance(script, CScript) else CScript([OP_RETURN, script.encode('utf-8')])


class Model:
    """The balances that the reader's assumptions give, kept by the test for each operation it sends."""

    def __init__(self):
        self.tokens = {}

    def deploy(self, tick, most, limit):
        self.tokens[tick] = {'max': most, 'lim': limit, 'minted': 0, 'balances': {}}

    def mint(self, tick, address, amount):
        token = self.tokens[tick]
        token['minted'] += amount
        token['balances'][address] = token['balances'].get(address, 0) + amount

    def transfer(self, tick, sender, receiver, amount):
        balances = self.tokens[tick]['balances']
        balances[sender] -= amount
        balances[receiver] = balances.get(receiver, 0) + amount

    def report(self):
        """The tokens as the reader prints them: every amount a string, no address without tokens."""
        return {tick: {'max': str(t['max']), 'lim': str(t['lim']), 'minted': str(t['minted']),
                       'balances': {a: str(v) for a, v in sorted(t['balances'].items()) if v > 0}}
                for tick, t in sorted(self.tokens.items())}


class OpReturnReaderTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.extra_args = [[INDEX_ON, '-acceptnonstdtxn=1']]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def run_reader(self, *extra):
        """Runs the reader against node 0 with the test's state file; returns its standard output and error."""
        node = self.nodes[0]
        reader = os.path.join(self.config['environment']['SRCDIR'], 'contrib', 'opreturn', 'fec20_reader.py')
        command = [sys.executable, '-I', reader, '--regtest', '--datadir', node.datadir,
                   '--rpcurl', 'http://127.0.0.1:%d/' % rpc_port(node.index), '--state', self.state_file] + list(extra)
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

    def build(self, sender, scripts, receiver=None, change=True):
        """A signed transaction that spends a coin of the sender as its only input. Its outputs: a payment to the
        receiver first, when there is one (an address, or an output script as a CScript), then an OP_RETURN output
        for each of the scripts, then the change to the sender unless change is False (the whole coin then pays the
        fee). Each of the scripts is the JSON text of an operation, written as one push, or a whole CScript."""
        node = self.nodes[0]
        coin = self.coin_of(sender)
        outputs = []
        if receiver is not None:
            if not isinstance(receiver, CScript):
                receiver = CScript(bytes.fromhex(node.getaddressinfo(receiver)['scriptPubKey']))
            outputs.append(CTxOut(int(DESTINATION_VALUE * COIN), receiver))
        outputs += [CTxOut(0, op_return(script)) for script in scripts]
        rest = coin['amount'] - FEE - (DESTINATION_VALUE if receiver is not None else 0)
        inputs = [{'txid': coin['txid'], 'vout': coin['vout']}]
        raw = node.createrawtransaction(inputs, [{sender: rest}] if change else [])
        # createrawtransaction writes the change only: the outputs before it go in here, so that any script can be one.
        tx = FromHex(CTransaction(), raw)
        tx.vout[0:0] = outputs
        return node.signrawtransactionwithwallet(tx.serialize().hex())['hex'], coin

    def send(self, sender, scripts, receiver=None, change=True):
        signed, _ = self.build(sender, scripts, receiver, change)
        # No limit on the fee rate: a transaction without change pays its whole coin as the fee.
        return self.nodes[0].sendrawtransaction(signed, 0)

    def operation(self, op, tick, **fields):
        """The JSON text of an fec-20 operation, written as the README writes it, without escapes."""
        body = {'p': PROTOCOL, 'op': op, 'tick': tick}
        body.update({key: str(value) for key, value in fields.items()})
        return json.dumps(body, separators=(',', ':'), ensure_ascii=False)

    def deploy_of_size(self, tick, size):
        """A deploy of the ticker as JSON text, padded to size bytes with an extra key, and valid but for its size."""
        text = self.operation('deploy', tick, max=5, lim=5, z='')
        text = self.operation('deploy', tick, max=5, lim=5, z='z' * (size - len(text)))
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

    def test_operations(self):
        self.log.info("Deploys, mints and transfers, and an invalid operation of each kind")
        node, alice, bob, carol, model = self.nodes[0], self.alice, self.bob, self.carol, self.model
        # A block orders its transactions by fee rate, not in the order they were sent: an operation whose effect
        # depends on one sent before it is mined in a later block.
        self.send(alice, [self.operation('deploy', 'FEXT', max=1000000, lim=1000)])
        model.deploy('FEXT', 1000000, 1000)
        self.mine()
        # Invalid deploys: the ticker exists (the README says such a deploy is void), and lim above max.
        self.send(bob, [self.operation('deploy', 'FEXT', max=5, lim=5)])
        self.send(bob, [self.operation('deploy', 'BAD', max=10, lim=20)])
        # Not one push with nothing beside it: OP_0 adds nothing to the data and sets no flag, so that only the
        # script's size tells it apart from one push.
        self.send(bob, [CScript([OP_RETURN, OP_0, self.operation('deploy', 'OPZERO', max=5, lim=5).encode('utf-8')])])
        self.mine()
        self.send(alice, [self.operation('mint', 'FEXT', amt=1000)])
        model.mint('FEXT', alice, 1000)
        # Invalid mints: above lim, of a ticker that is not deployed, a number as the amount, a repeated key.
        self.send(bob, [self.operation('mint', 'FEXT', amt=1001)])
        self.send(bob, [self.operation('mint', 'NOPE', amt=5)])
        self.send(bob, ['{"p":"fec-20","op":"mint","tick":"FEXT","amt":5}'])
        self.send(bob, ['{"p":"fec-20","op":"mint","tick":"FEXT","amt":"5","amt":"7"}'])
        self.send(bob, [self.operation('mint', 'FEXT', amt=500)])
        model.mint('FEXT', bob, 500)
        self.mine()

        self.send(alice, [self.operation('transfer', 'FEXT', amt=300)], receiver=carol)
        model.transfer('FEXT', alice, carol, 300)
        # Invalid transfers: above the balance (bob holds 500), and an amount with a leading zero.
        self.send(bob, [self.operation('transfer', 'FEXT', amt=600)], receiver=carol)
        self.send(bob, [self.operation('transfer', 'FEXT', amt='0100')], receiver=carol)
        # Invalid: to a bare multisig output of one key. decoderawtransaction gives it the key's address, but a coin of
        # it has no sender's address in paid_by, so it cannot receive.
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
        # Two OP_RETURN outputs in one transaction: not standard, so neither counts. Mined here thanks to
        # -acceptnonstdtxn.
        self.send(alice, [self.operation('mint', 'FEXT', amt=10), self.operation('mint', 'FEXT', amt=20)])
        self.mine()

        # A coinbase has no sender's address: a deploy in it counts, as a deploy needs none, and a mint is invalid.
        self.mine_coinbase_operation(self.operation('deploy', 'CBASE', max=100, lim=10))
        model.deploy('CBASE', 100, 10)
        self.mine_coinbase_operation(self.operation('mint', 'CBASE', amt=10))
        # Every operation above is a candidate the reader keeps, the one after OP_0 and the two of the transaction
        # with two OP_RETURN outputs included.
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
        assert_equal(printed['tokens']['FEXT']['minted'], '1550')

    def test_bounds(self):
        self.log.info("The bounds of the reader's assumptions")
        bob, carol, model = self.bob, self.carol, self.model
        self.send(carol, [self.operation('deploy', 'CAP', max=150, lim=100)])
        model.deploy('CAP', 150, 100)
        # Invalid deploys: a zero amount, no lim, an escape (here one that spells the ticker ESC), and data of 80 bytes,
        # where the README asks for JSON "smaller than 80 bytes"; data of 79 bytes is read.
        self.send(bob, [self.operation('deploy', 'ZERO', max=10, lim=0)])
        self.send(bob, ['{"p":"fec-20","op":"deploy","tick":"NOLIM","max":"10"}'])
        self.send(bob, ['{"p":"fec-20","op":"deploy","tick":"E\\u0053C","max":"5","lim":"5"}'])
        # Invalid deploys: a ticker that ends in a zero-width space, so that it looks like FEXT, and a value that is not
        # a string, of a key the reader does not know.
        self.send(bob, [self.operation('deploy', 'FEXT\u200b', max=5, lim=5)])
        self.send(bob, ['{"p":"fec-20","op":"deploy","tick":"NSTR","max":"5","lim":"5","n":1}'])
        for size, valid in ((MAX_DATA_SIZE + 1, False), (MAX_DATA_SIZE, True)):
            tick = 'L%d' % size
            self.send(bob, [self.deploy_of_size(tick, size)])
            if valid:
                model.deploy(tick, 5, 5)
        # Invalid deploys whose data is not one push in the shortest form with nothing beside it: after OP_PUSHDATA2,
        # where a direct push fits, and data of 79 bytes after OP_PUSHDATA1, its shortest form, with OP_RESERVED after
        # it. The flags of both are those of one push; only the script's size tells.
        text = self.operation('deploy', 'PD2', max=5, lim=5).encode('utf-8')
        self.send(bob, [CScript(bytes([OP_RETURN, OP_PUSHDATA2]) + len(text).to_bytes(2, 'little') + text)])
        text = self.deploy_of_size('RSV', MAX_DATA_SIZE).encode('utf-8')
        self.send(bob, [CScript(bytes([OP_RETURN, OP_PUSHDATA1, len(text)]) + text + bytes([OP_RESERVED]))])
        # Invalid deploy: a max of 2^64, one above the largest amount the reader takes. With the one-letter ticker B
        # the data has 78 bytes, so that its size does not refuse it first.
        text = self.operation('deploy', 'B', max=2 ** 64, lim=5)
        assert len(text) <= MAX_DATA_SIZE, len(text)
        self.send(bob, [text])
        self.mine()
        # Mints that exhaust the supply: 100 of 150, then 100 more is refused while 50 is not, and then 1 is refused.
        for amount, valid in ((100, True), (100, False), (50, True), (1, False)):
            self.send(carol, [self.operation('mint', 'CAP', amt=amount)])
            if valid:
                model.mint('CAP', carol, amount)
            self.mine()
        # A transfer whose transaction has no output but the OP_RETURN output, so no destination.
        self.send(carol, [self.operation('transfer', 'CAP', amt=10)], change=False)
        self.mine()
        self.check_balances()


if __name__ == '__main__':
    OpReturnReaderTest().main()
