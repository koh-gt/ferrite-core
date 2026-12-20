#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test the OP_RETURN index of a node program.

ferrite-qt-fext keeps the index by default while it has a wallet; ferrited and
ferrite-qt keep it when -opreturnindex is set, which the test then sets in
ferrite.conf, as an operator would. The test checks the index through its rpc
calls: getopreturninfo for its state and tip, and listopreturns for the
OP_RETURN outputs of each block it wrote; and through the debug log for what
the calls do not show (a failure, the deletion of its database).

It mines blocks with OP_RETURN outputs, replaces one of them in a
reorganisation, kills the node and starts it again, deletes the index at start
and builds it again, checks the index's options in ferrite.conf and on the
command line, under both of their names, without a wallet, and the default the
program's help states, and restarts the node with -reindex-chainstate, with
-reindex and with pruning. The index never fails, and help lists exactly its rpc
calls.
"""

import os
import re
import subprocess

from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import append_config, assert_equal, assert_raises_rpc_error, get_datadir_path

# The index's names, as src/opreturn/names.h spells them.
INDEX_OPTION = 'opreturnindex'
INDEX_ALIAS = 'fextindex'
REINDEX_OPTION = 'opreturnreindex'
INDEX_DIR = os.path.join('indexes', 'opreturn')
FAILED_LINE = 'OP_RETURN index: state FAILED'
# The index's rpc calls, which exist while it is kept.
CALLS = ['getblockopreturns', 'getmempoolopreturns', 'getopreturninfo', 'gettxopreturns', 'listopreturns',
         'searchopreturns']
# The node's line when it deletes the database in the index's directory.
WIPE_LINE = re.compile(r'Wiping LevelDB in .*[/\\]indexes[/\\]opreturn$', re.MULTILINE)


def is_fext_program(binary):
    """Whether the node program is ferrite-qt-fext, which keeps the OP_RETURN index by default."""
    return os.path.basename(binary).startswith('ferrite-qt-fext')


def index_option_help(binary):
    """The help of the index's option in a node program's help, on one line."""
    result = subprocess.run([binary, '-help'], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
    if result.returncode != 0:
        raise AssertionError('{} -help failed: {}'.format(binary, result.stderr.decode(errors='replace')))
    text = result.stdout.decode()
    begin = text.index('\n  -{}\n'.format(INDEX_OPTION))
    return ' '.join(text[begin:text.index('\n\n', begin + 1)].split())


class OpReturnIndexTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def setup_chain(self):
        super().setup_chain()
        # The lines of ferrite.conf that keep the index on: none where it is on by default.
        self.on_conf = [] if is_fext_program(self.options.bitcoind) else ['{}=1'.format(INDEX_OPTION)]
        append_config(get_datadir_path(self.options.tmpdir, 0), self.on_conf)

    def debug_log(self):
        with open(os.path.join(self.nodes[0].datadir, self.chain, 'debug.log'), encoding='utf-8') as f:
            return f.read()

    def log_since(self, position):
        return self.debug_log()[position:]

    def rows_at(self, height):
        """The OP_RETURN outputs the index holds for the active chain's block at `height`, as (block hash, txid). An
        answer of order "asc" holds a block's rows only once the index has looked up the coins that they spend, a
        moment after it has written the block: until then the answer says that it is waiting, and holds no row."""
        node = self.nodes[0]
        self.wait_until(lambda: 'waiting' not in node.listopreturns('asc', '', 1000, height, height, 0))
        page = node.listopreturns('asc', '', 1000, height, height, 0)
        assert_equal(page['gaps'], [])
        return [(row['blockhash'], row['txid']) for row in page['rows']]

    def wait_for_block(self, height, rows):
        """Waits until the index has written the active chain's block at `height`, and checks its number of outputs."""
        node = self.nodes[0]
        best = node.getblockhash(height)
        self.wait_until(lambda: node.getopreturninfo().get('tip', {}).get('height', -1) >= height and
                        node.getopreturninfo()['state'] == 'running')
        written = self.rows_at(height)
        assert_equal(len(written), rows)
        assert all(block == best for block, _ in written)

    def send_message(self, text):
        """A transaction with one OP_RETURN output, whose data is the text, sent to the mempool."""
        node = self.nodes[0]
        raw = node.createrawtransaction([], [{'data': text.encode().hex()}])
        funded = node.fundrawtransaction(raw)
        signed = node.signrawtransactionwithwallet(funded['hex'])
        return node.sendrawtransaction(signed['hex'])

    def restart(self, extra_args=None):
        """Restarts the node; the place in the log where its new run begins."""
        self.stop_node(0)
        position = len(self.debug_log())
        self.start_node(0, extra_args=extra_args)
        return position

    def set_conf(self, lines):
        """Replaces the lines of the index's options in the node's ferrite.conf."""
        path = os.path.join(self.nodes[0].datadir, 'ferrite.conf')
        with open(path, encoding='utf-8') as f:
            kept = [line for line in f.read().splitlines() if not line.startswith(('opreturn', 'fext'))]
        with open(path, 'w', encoding='utf-8') as f:
            f.write('\n'.join(kept + lines) + '\n')

    def check_off(self):
        """The index is off in this run. In ferrited and ferrite-qt its rpc calls do not exist then; in
        ferrite-qt-fext they do (its tab can switch the index on), and the index's state says it is off."""
        node = self.nodes[0]
        node.generate(1)
        if is_fext_program(self.options.bitcoind):
            assert_equal(node.getopreturninfo()['state'], 'off')
            assert_raises_rpc_error(-1, 'The OP_RETURN index is off', node.listopreturns, 'asc')
        else:
            for call in CALLS:
                assert_raises_rpc_error(-32601, 'Method not found', getattr(node, call))

    def check_on(self, message=True):
        """The index runs in this run: it reaches the running state and writes the next block, with a message in it
        when the node has a wallet to pay for one. (The wallet may send its unconfirmed transactions again at start,
        so the block may hold more.)"""
        node = self.nodes[0]
        self.wait_until(lambda: node.getopreturninfo()['state'] == 'running')
        height = node.getblockcount() + 1
        txid = self.send_message('on at {}'.format(height)) if message else None
        node.generate(1)
        self.wait_until(lambda: node.getopreturninfo().get('tip', {}).get('height', -1) >= height)
        written = self.rows_at(height)
        if message:
            assert txid in [t for _, t in written], written
        else:
            assert_equal(written, [])

    def run_test(self):
        node = self.nodes[0]
        gui_host = is_fext_program(self.options.bitcoind)

        self.log.info("The program's help states its default and the option's second name")
        default = '(default: 1; 0 with -disablewallet)' if gui_host else '(default: 0)'
        assert index_option_help(self.options.bitcoind).endswith('{}. -{} is another name for it'.format(default, INDEX_ALIAS))

        self.log.info("The index is on, by default in ferrite-qt-fext and by its option elsewhere, and writes every block it is told of")
        self.wait_until(lambda: node.getopreturninfo()['state'] == 'running')
        height = node.getblockcount()
        for text in ['first message', 'second message', 'third message']:
            self.send_message(text)
        node.generate(1)
        self.wait_for_block(height + 1, 3)
        node.generate(1)
        self.wait_for_block(height + 2, 0)

        self.log.info("A block replaced in a reorganisation is written again with the new block's outputs")
        node.invalidateblock(node.getbestblockhash())
        node.invalidateblock(node.getbestblockhash())
        assert_equal(node.getblockcount(), height)
        self.send_message('fourth message')
        node.generate(1)
        # The four outputs of the new block, all under its hash: the three of the block it replaced are gone.
        self.wait_for_block(height + 1, 4)

        self.log.info("The index runs on after the node was killed, also where the node lost blocks it had written")
        node.process.kill()
        node.process.wait(timeout=60)
        node.running = False
        node.process = None
        node.rpc_connected = False
        node.rpc = None
        self.start_node(0)
        self.check_on()

        self.log.info("-opreturnreindex deletes the index at start and builds it again from the blocks that connect")
        index_dir = os.path.join(node.datadir, self.chain, INDEX_DIR)
        # When LevelDB opens a database it keeps a file named LOG in the database's directory, and it deletes that file
        # with the database: one that the test leaves there stays after a restart and is gone once the index is deleted.
        marker = os.path.join(index_dir, 'LOG')
        self.stop_node(0)
        with open(marker, 'w', encoding='utf-8') as f:
            f.write('left by the test\n')
        position = len(self.debug_log())
        self.start_node(0)
        self.check_on()
        assert WIPE_LINE.search(self.log_since(position)) is None
        assert os.path.exists(marker)
        position = self.restart(['-{}'.format(REINDEX_OPTION)])
        self.check_on()
        assert WIPE_LINE.search(self.log_since(position)) is not None
        assert not os.path.exists(marker)
        assert os.path.isdir(index_dir)
        assert not os.path.exists(os.path.join(node.datadir, self.chain, 'indexes', 'fext'))

        self.log.info("ferrite.conf can switch the index off, under either name of its option")
        for name in [INDEX_OPTION, INDEX_ALIAS]:
            self.set_conf(['{}=0'.format(name)])
            self.restart()
            self.check_off()
        self.log.info("... and an option on the command line wins over ferrite.conf")
        self.set_conf(['{}=0'.format(INDEX_OPTION)])
        self.restart(['-{}=1'.format(INDEX_OPTION)])
        self.check_on()
        self.set_conf([])
        if gui_host:
            self.log.info("Without a wallet the index is off by default")
            self.restart(['-disablewallet'])
            self.check_off()
        else:
            self.log.info("Without its option the index is off")
            self.restart()
            self.check_off()
        self.log.info("With its option the index is on also without a wallet")
        self.restart(['-disablewallet', '-{}=1'.format(INDEX_OPTION)])
        self.check_on(message=False)
        self.set_conf(self.on_conf)
        self.restart()
        self.check_on()

        self.log.info("The index runs on when the node rebuilds its chain state or its block index, and when it prunes")
        # The block filter index, on by default, does not allow pruning.
        for args in [['-reindex-chainstate'], ['-reindex'], ['-prune=550', '-blockfilterindex=0', '-peerblockfilters=0']]:
            height = node.getblockcount()
            self.restart(args)
            self.wait_until(lambda: node.getblockcount() == height)
            self.check_on()

        self.log.info("Help lists exactly the index's rpc calls, the index never failed, and only -opreturnreindex deleted it")
        assert_equal(sorted(line.split()[0] for line in node.help().splitlines() if 'opreturn' in line.lower()), CALLS)
        assert FAILED_LINE not in self.debug_log()
        assert_equal(len(WIPE_LINE.findall(self.debug_log())), 1)


if __name__ == '__main__':
    OpReturnIndexTest().main()
