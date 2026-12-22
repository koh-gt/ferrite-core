#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test the two example programs that follow the OP_RETURN outputs of a node, against a real node.

The programs are follow.py, which doc/opreturn-index.md prints, and contrib/opreturn/fec20_reader.py. The test
takes follow.py out of the document and runs it exactly as printed, so that the text people copy is the text that
is tested. Both programs talk to the node through a small relay of the test, which passes their calls on and lets
the test act between two calls of a program. follow.py runs as the service account of the document's example, and
the reader as that of its README, each with the -rpcwhitelist line printed there.

- follow: follow.py stores exactly the OP_RETURN outputs of the active chain through new blocks, a block without
  outputs, a restart of the program (stopped with Ctrl-C) and a reorganisation that moves a message into another
  block; it prints an unconfirmed message, and prints it again as confirmed;
- part of a block: an answer of the node can end inside a block, here one with more outputs than an answer
  holds, so that a follower holds the block in part. The block leaves the active chain, the program's next call
  fails with error -5, and the block is on the chain again before the program calls again. The program must end
  with every output of the block, both when it holds older blocks to go back to and when it holds none;
- the reader: the same for fec20_reader.py, with three mints in one block read one at a time: it must count all
  three;
- node restart: follow.py waits while the node is down and goes on afterwards;
- a reply cut short: the node stops while it sends a reply, so that the program gets only a part of it. The program
  asks again, as it does while the node is down, and stores what came meanwhile.
"""
from decimal import Decimal
import hashlib
import hmac
import http.client
import http.server
import json
import os
import re
import signal
import sqlite3
import subprocess
import sys
import threading
import time

from test_framework.messages import CTransaction, CTxOut, FromHex
from test_framework.script import CScript, OP_RETURN
from test_framework.test_framework import BitcoinTestFramework, SkipTest
from test_framework.util import assert_equal, get_rpc_proxy, rpc_port

INDEX_ON = '-opreturnindex=1'
# The start of a coinbase's witness commitment, which is not an OP_RETURN row: OP_RETURN, a push of 36 bytes, aa21a9ed.
COMMITMENT_START = '6a24aa21a9ed'
# The most outputs one answer of listopreturns holds, which is what follow.py asks for.
PAGE = 1000
# The block that an answer ends inside: more OP_RETURN outputs than one answer holds, in a few transactions.
BIG_TRANSACTIONS = 4
BIG_OUTPUTS_EACH = 300
# What each transaction that the test builds itself pays: enough for a few hundred outputs.
FEE = Decimal('0.01')
# The password of both service accounts, and the salt of their rpcauth lines.
PASSWORD = 'a password of the test'
SALT = '8650ba41296f62092377a38547f361de'
# How the program begins that doc/opreturn-index.md prints.
FOLLOW_START = '#!/usr/bin/env python3\n"""Follows the OP_RETURN outputs'
# The most seconds one run of the reader may take.
READER_TIMEOUT = 120


class RpcRelay:
    """Passes JSON-RPC requests on to a node's RPC port and the replies back. A test sets `before`, which is called
    with a request's method before the request is passed on, and `after`, which is called with the method and the
    node's reply before the reply is passed back: what they do happens between two calls of the program that uses
    the relay. Both run on the relay's thread, so they call the node through a connection of their own. After
    cut_next_reply() the relay sends the next reply as a node does that stops in the middle of it: its head, which
    says how long the reply is, and only a part of its body."""

    def __init__(self, node_port):
        relay = self
        self.before = None
        self.after = None
        self.cut_next = False
        self.was_cut = threading.Event()

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_POST(self):
                body = self.rfile.read(int(self.headers['Content-Length']))
                method = json.loads(body)['method']
                if relay.before:
                    relay.before(method)
                try:
                    connection = http.client.HTTPConnection('127.0.0.1', node_port, timeout=120)
                    connection.request('POST', '/', body, {'Authorization': self.headers['Authorization'],
                                                           'Content-Type': 'application/json'})
                    response = connection.getresponse()
                    status, reply = response.status, response.read()
                    connection.close()
                except OSError:
                    return  # the node is down: the connection ends without a reply, as the node's own would
                if relay.after:
                    relay.after(method, reply)
                sent = reply
                if relay.cut_next:
                    relay.cut_next = False
                    relay.was_cut.set()
                    sent = reply[:len(reply) // 2]
                try:
                    self.send_response(status)
                    self.send_header('Content-Type', 'application/json')
                    self.send_header('Content-Length', str(len(reply)))
                    self.end_headers()
                    self.wfile.write(sent)
                except ConnectionError:
                    pass  # the test stopped the program while it waited for this reply

        self.server = http.server.HTTPServer(('127.0.0.1', 0), Handler)
        self.port = self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def cut_next_reply(self):
        self.was_cut.clear()
        self.cut_next = True

    def stop(self):
        self.server.shutdown()
        self.server.server_close()


class BlockLeavesAndReturns:
    """The hooks of a relay for one event: once the program holds a part of the block, the block leaves the active
    chain before the program's next call of `method` reaches the node, so that the node answers with error -5, and
    is on the chain again before the program gets that answer. The index has recorded the block again by then, so
    that the program's next call is answered at once."""

    def __init__(self, node, relay, method, block, outputs):
        self.node = get_rpc_proxy(node.url, node.index, timeout=60, coveragedir=node.coverage_dir)
        self.method, self.block, self.outputs = method, block, outputs
        self.seen = 0        # the outputs of the block that the node's answers have held so far
        self.left = False
        self.errors = 0      # the answers with error -5 that the program got after the block had left
        self.returned = threading.Event()
        relay.before, relay.after = self.before, self.after

    def before(self, method):
        if method == self.method and not self.left and 0 < self.seen < self.outputs:
            self.left = True
            self.node.invalidateblock(self.block)

    def after(self, method, reply):
        if method != self.method:
            return
        answer = json.loads(reply)
        if answer['error'] is None:
            self.seen += sum(1 for row in answer['result']['rows'] if row['blockhash'] == self.block)
        elif answer['error']['code'] == -5 and self.left:
            self.errors += 1
            if not self.returned.is_set():
                self.node.reconsiderblock(self.block)
                while self.node.getopreturninfo().get('tip', {}).get('hash') != self.block:
                    time.sleep(0.05)
                self.returned.set()


def rpcauth_line(user):
    """The rpcauth line of a user with the test's password, as share/rpcauth/rpcauth.py makes one."""
    digest = hmac.new(SALT.encode('utf-8'), PASSWORD.encode('utf-8'), hashlib.sha256).hexdigest()
    return 'rpcauth={}:{}${}'.format(user, SALT, digest)


class OpReturnFollowTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.extra_args = [[INDEX_ON]]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()
        if sys.version_info < (3, 8):
            raise SkipTest("the example programs need Python 3.8 or later")
        if os.name != 'posix':
            raise SkipTest("the test stops follow.py with the interrupt signal, as Ctrl-C does")

    def source(self, *path):
        return os.path.join(self.config['environment']['SRCDIR'], *path)

    def printed(self, path, start):
        """The one fenced block of a document that begins with `start`, as printed."""
        with open(self.source(*path), encoding='utf-8') as f:
            blocks = [block for block in re.findall(r'^```[a-z]*\n(.*?)^```$', f.read(), re.S | re.M)
                      if block.startswith(start)]
        assert_equal(len(blocks), 1)
        return blocks[0]

    def setup_chain(self):
        super().setup_chain()
        # The service accounts as the documents print them, with a salt and a hash for the test's password.
        self.accounts = {}
        with open(os.path.join(self.options.tmpdir, 'node0', 'ferrite.conf'), 'a', encoding='utf8') as conf:
            for user, path in (('explorer', ('doc', 'opreturn-index.md')),
                               ('fec20', ('contrib', 'opreturn', 'README.md'))):
                lines = self.printed(path, 'rpcauth={}:'.format(user)).splitlines()
                assert_equal(lines[0], 'rpcauth={}:<salt>$<hash>'.format(user))
                assert lines[1].startswith('rpcwhitelist={}:'.format(user)), lines
                assert_equal(lines[2:], ['rpcwhitelistdefault=0'])
                conf.write('\n'.join([rpcauth_line(user)] + lines[1:]) + '\n')
                self.accounts[user] = lines[1]

    # --- the chain ---

    def send_message(self, text):
        """A transaction with one OP_RETURN output that holds the text, sent to the node's mempool. Returns the
        output as "txid:vout", as follow.py prints it: the wallet puts the change before or after it."""
        node = self.nodes[0]
        funded = node.fundrawtransaction(node.createrawtransaction([], [{'data': text.encode('utf-8').hex()}]))
        signed = node.signrawtransactionwithwallet(funded['hex'])['hex']
        vout = [out['n'] for out in node.decoderawtransaction(signed)['vout']
                if out['scriptPubKey']['type'] == 'nulldata']
        assert_equal(len(vout), 1)
        return '{}:{}'.format(node.sendrawtransaction(signed), vout[0])

    def mine(self, transactions=None):
        """Mines a block that pays a new address, so that it is never a block mined before at its height: with the
        mempool's transactions, or with exactly the given ones. Returns its hash."""
        node = self.nodes[0]
        if transactions is None:
            block = node.generatetoaddress(1, node.getnewaddress())[0]
        else:
            block = node.generateblock(node.getnewaddress(), transactions)['hash']
        self.wait_until(lambda: node.getopreturninfo().get('tip', {}).get('hash') == block)
        # The coins of transactions that went straight into a block are looked up after the block is written, and an
        # answer of order "asc" ends before an output whose coins are not looked up yet: wait, so that the answers
        # the programs get do not depend on that moment.
        self.wait_until(lambda: all(row['paid_by']['type'] != 'pending'
                                    for row in node.getblockopreturns(block)['rows']))
        return block

    def mine_big_block(self):
        """Mines a block with more OP_RETURN outputs than one answer of the node holds; returns its hash and the
        number of those outputs. Its transactions have many OP_RETURN outputs each, which a node does not relay, so
        they go straight into the block."""
        node = self.nodes[0]
        coins = [coin for coin in node.listunspent() if coin['amount'] > 1][:BIG_TRANSACTIONS]
        assert_equal(len(coins), BIG_TRANSACTIONS)
        transactions = []
        for i, coin in enumerate(coins):
            raw = node.createrawtransaction([{'txid': coin['txid'], 'vout': coin['vout']}],
                                            [{node.getnewaddress(): coin['amount'] - FEE}])
            tx = FromHex(CTransaction(), raw)
            tx.vout[0:0] = [CTxOut(0, CScript([OP_RETURN, b'output %d of transaction %d' % (n, i)]))
                            for n in range(BIG_OUTPUTS_EACH)]
            transactions.append(node.signrawtransactionwithwallet(tx.serialize().hex())['hex'])
        assert BIG_TRANSACTIONS * BIG_OUTPUTS_EACH > PAGE
        return self.mine(transactions), BIG_TRANSACTIONS * BIG_OUTPUTS_EACH

    def chain_outputs(self, first):
        """The OP_RETURN outputs of the active chain from height `first` on, as getblock shows them, each as (block
        hash, txid, vout): every output whose script begins with OP_RETURN, but a coinbase's witness commitment."""
        node = self.nodes[0]
        outputs = set()
        for height in range(first, node.getblockcount() + 1):
            block = node.getblock(node.getblockhash(height), 2)
            for position, tx in enumerate(block['tx']):
                commitments = [o['n'] for o in tx['vout']
                               if position == 0 and o['scriptPubKey']['hex'].startswith(COMMITMENT_START)]
                for output in tx['vout']:
                    if output['scriptPubKey']['hex'].startswith('6a') and output['n'] not in commitments[-1:]:
                        outputs.add((block['hash'], tx['txid'], output['n']))
        return outputs

    # --- follow.py ---

    def start_follow(self, database, from_height):
        """Starts follow.py as the document says to: with the relay's port, a file that holds the user and the
        password of the document's service account, the database and the first height."""
        output = open(database + '.out', 'a', encoding='utf-8')
        process = subprocess.Popen([sys.executable, '-I', '-u', self.follow, str(self.relay.port), self.password_file,
                                    database, str(from_height)], stdout=output, stderr=subprocess.STDOUT)
        self.programs.append(process)
        return process

    def stop_follow(self, process):
        """Stops follow.py with Ctrl-C, which the document says loses nothing."""
        process.send_signal(signal.SIGINT)
        assert_equal(process.wait(timeout=60), 0)

    def stored(self, database):
        connection = sqlite3.connect(database)
        try:
            return set(connection.execute("SELECT blockhash, txid, vout FROM output").fetchall())
        except sqlite3.OperationalError:  # the program has not made its tables yet
            return None
        finally:
            connection.close()

    def said(self, database):
        with open(database + '.out', encoding='utf-8') as f:
            return f.read()

    def wait_for_store(self, process, database, from_height):
        """Waits until the program's table holds exactly the OP_RETURN outputs of the active chain."""
        expected = self.chain_outputs(from_height)
        try:
            self.wait_until(lambda: self.stored(database) == expected)
        except AssertionError:
            stored = self.stored(database) or set()
            raise AssertionError("follow.py stored {} outputs, {} of them outputs of the active chain, which has {}; "
                                 "its last lines: {}".format(len(stored), len(stored & expected), len(expected),
                                                             self.said(database).splitlines()[-3:]))
        assert_equal(process.poll(), None)

    def run_test(self):
        self.prepare()
        try:
            self.test_follow()
            self.test_part_of_a_block()
            self.test_reader()
            self.test_node_restart()
            self.test_cut_reply()
        finally:
            # follow.py runs until it is stopped: one that a failed check left running must not outlive the test.
            for process in self.programs:
                if process.poll() is None:
                    process.kill()
            self.relay.stop()

    def prepare(self):
        """Starts the relay and writes follow.py, as the document prints it, and the file with its user and password."""
        node = self.nodes[0]
        # Ctrl-C stops a program only if the interrupt signal is not ignored when the program starts. A test that runs
        # in the background has inherited it ignored and would hand it on so: with a handler here, the programs that
        # the test starts get the signal's default, as a program started from a terminal does.
        signal.signal(signal.SIGINT, signal.default_int_handler)
        self.programs = []
        self.relay = RpcRelay(rpc_port(node.index))
        self.follow = os.path.join(self.options.tmpdir, 'follow.py')
        with open(self.follow, 'w', encoding='utf-8') as f:
            f.write(self.printed(('doc', 'opreturn-index.md'), FOLLOW_START))
        self.password_file = os.path.join(self.options.tmpdir, 'explorer.txt')
        with open(self.password_file, 'w', encoding='ascii') as f:
            f.write('explorer:{}\n'.format(PASSWORD))
        # follow.py makes only calls that the whitelist of the document's example names.
        allowed = self.accounts['explorer'].split(':')[1].split(',')
        assert 'listopreturns' in allowed and 'getmempoolopreturns' in allowed and 'searchopreturns' not in allowed

    def test_follow(self):
        self.log.info("follow.py, as the document prints it, holds exactly the outputs of the active chain")
        node = self.nodes[0]
        self.database = os.path.join(self.options.tmpdir, 'outputs.sqlite')
        self.from_height = node.getblockcount() + 1
        self.send_message('first')
        self.mine()
        process = self.start_follow(self.database, self.from_height)
        self.wait_for_store(process, self.database, self.from_height)
        # A block without outputs, an unconfirmed message, and the block that confirms it.
        self.mine()
        output = self.send_message('seen before its block')
        self.wait_until(lambda: 'unconfirmed %s seen before its block' % output in self.said(self.database))
        block = self.mine()
        self.wait_for_store(process, self.database, self.from_height)
        left = 'left list   %s: confirmed %s' % (output.split(':')[0], block)
        self.wait_until(lambda: left in self.said(self.database))
        assert 'confirmed   %d %s seen before its block' % (node.getblockcount(), output) in self.said(self.database)

        self.log.info("... after a restart of the program, which goes on from its stored cursor")
        self.stop_follow(process)
        held = self.stored(self.database)
        self.send_message('while the program was stopped')
        self.mine()
        process = self.start_follow(self.database, self.from_height)
        self.wait_for_store(process, self.database, self.from_height)
        assert held < self.stored(self.database)

        self.log.info("... and after a reorganisation that moves a message into another block")
        txid, vout = self.send_message('moved').split(':')
        old = self.mine()
        self.wait_for_store(process, self.database, self.from_height)
        node.invalidateblock(old)
        assert txid in node.getrawmempool()
        self.send_message('new branch')
        new = self.mine()
        self.mine()
        self.wait_for_store(process, self.database, self.from_height)
        stored = self.stored(self.database)
        assert (new, txid, int(vout)) in stored and (old, txid, int(vout)) not in stored
        assert 'reorganisation: dropped what was stored above height' in self.said(self.database)
        self.stop_follow(process)

    def test_part_of_a_block(self):
        node = self.nodes[0]
        for older_blocks in (True, False):
            self.log.info("follow.py holds a part of a block that leaves the chain and is back before its next call; "
                          "it holds {}".format("older blocks too" if older_blocks else "no other block"))
            # A message in the block before, so that the cursor that stands inside the big block is not at the tip
            # of what the program stored.
            self.send_message('before the big block')
            self.mine()
            database = self.database if older_blocks else os.path.join(self.options.tmpdir, 'alone.sqlite')
            from_height = self.from_height if older_blocks else node.getblockcount() + 1
            if older_blocks:
                process = self.start_follow(database, from_height)
                self.wait_for_store(process, database, from_height)
                self.stop_follow(process)
            block, outputs = self.mine_big_block()
            event = BlockLeavesAndReturns(node, self.relay, 'listopreturns', block, outputs)
            process = self.start_follow(database, from_height)
            assert event.returned.wait(timeout=120)
            assert_equal(node.getbestblockhash(), block)
            self.wait_for_store(process, database, from_height)
            assert_equal(len([row for row in self.stored(database) if row[0] == block]), outputs)
            assert event.errors >= 1
            self.relay.before = self.relay.after = None
            self.stop_follow(process)

    def test_reader(self):
        self.log.info("fec20_reader.py holds a part of a block that leaves the chain and is back before its next call")
        node = self.nodes[0]
        state = os.path.join(self.options.tmpdir, 'fec20-state.json')
        reader = self.source('contrib', 'opreturn', 'fec20_reader.py')
        # The reader as the service account of its README: it makes only calls that the whitelist names.
        allowed = self.accounts['fec20'].split(':')[1].split(',')
        assert 'searchopreturns' in allowed and 'listopreturns' not in allowed

        def run(*extra):
            command = [sys.executable, '-I', reader, '--regtest', '--rpcurl', 'http://127.0.0.1:%d/' % self.relay.port,
                       '--rpcuser', 'fec20', '--rpcpassword', PASSWORD, '--state', state] + list(extra)
            done = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True,
                                  timeout=READER_TIMEOUT, check=True)
            return done.stdout

        def operation(op, **fields):
            body = dict({'p': 'fec-20', 'op': op, 'tick': 'PART'}, **fields)
            return json.dumps(body, separators=(',', ':'))

        self.send_message(operation('deploy', max='1000', lim='100'))
        self.mine()
        # The sender of a mint is the coin its transaction's first input spends: each mint spends a coin of the minter.
        minter = node.getnewaddress()
        for _ in range(3):
            node.sendtoaddress(minter, 1)
        self.mine()
        mints = []
        for coin in node.listunspent(1, 9999999, [minter]):
            raw = node.createrawtransaction([{'txid': coin['txid'], 'vout': coin['vout']}],
                                            [{'data': operation('mint', amt='100').encode('utf-8').hex()},
                                             {minter: coin['amount'] - FEE}])
            mints.append(node.signrawtransactionwithwallet(raw)['hex'])
        assert_equal(len(mints), 3)
        block = self.mine(mints)
        # Two calls with one output each: the deploy and the first mint. The reader stops inside the block.
        assert_equal(run('--page-size', '1', '--max-calls', '2'), '')
        with open(state, encoding='utf-8') as f:
            kept = json.load(f)['operations']
        assert_equal([op['blockhash'] == block for op in kept], [False, True])
        event = BlockLeavesAndReturns(node, self.relay, 'searchopreturns', block, 3)
        event.seen = 1
        printed = json.loads(run('--once'))
        assert event.returned.is_set() and event.errors >= 1
        self.relay.before = self.relay.after = None
        assert_equal(node.getbestblockhash(), block)
        assert_equal(printed['tokens']['PART']['minted'], '300')
        assert_equal(printed['tokens']['PART']['balances'], {minter: '300'})

    def test_node_restart(self):
        self.log.info("follow.py waits while the node is down, and goes on")
        process = self.start_follow(self.database, self.from_height)
        self.wait_for_store(process, self.database, self.from_height)
        self.stop_node(0)
        self.wait_until(lambda: 'no answer from the node' in self.said(self.database))
        self.start_node(0)
        self.send_message('after the restart of the node')
        self.mine()
        self.wait_for_store(process, self.database, self.from_height)
        self.stop_follow(process)

    def test_cut_reply(self):
        self.log.info("follow.py asks again after a reply of which it got only a part")
        process = self.start_follow(self.database, self.from_height)
        self.wait_for_store(process, self.database, self.from_height)
        lines = len(self.said(self.database).splitlines())
        self.relay.cut_next_reply()
        assert self.relay.was_cut.wait(timeout=60)
        # The program says that it got no answer and goes on. A program that ends here has written why.
        self.wait_until(lambda: process.poll() is not None or
                        'no answer from the node' in '\n'.join(self.said(self.database).splitlines()[lines:]))
        assert_equal(process.poll(), None)
        self.send_message('after the cut reply')
        self.mine()
        self.wait_for_store(process, self.database, self.from_height)
        self.stop_follow(process)


if __name__ == '__main__':
    OpReturnFollowTest().main()
