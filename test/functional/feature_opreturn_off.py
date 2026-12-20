#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that a node program with the OP_RETURN index off behaves as one without the index.

ferrited and ferrite-qt keep the OP_RETURN index only when -opreturnindex is
set. Off, the index must leave no trace an operator, a peer or an RPC client
could see. The test checks each one:

- the help lists the index's four options exactly as the committed lines
  of contrib/devtools/fext-help-lines.txt, and nothing else of the help names
  the index, and no option line of it the second names of its options;
- the options are accepted, under both names, on the command line and in
  ferrite.conf; an option set to no effect while the index is off is logged
  once as ignored, and a size limit that may not be set stops start-up;
- with no option set, the node writes no line that names the index to its log,
  starts no thread of the index, has no RPC call of it, and keeps exactly the
  files of a node without the index, while it mines and restarts with OP_RETURN
  outputs;
- an index left by an earlier run with the index on is not opened, read or
  changed, also across -reindex and -reindex-chainstate.

The test runs when the node program keeps the index off by default, which
ferrite-qt-fext does not.
"""

import hashlib
import os
import re
import subprocess

from test_framework.test_framework import BitcoinTestFramework, SkipTest
from test_framework.util import assert_equal, assert_raises_rpc_error

# The index's names, as src/opreturn/names.h spells them.
OPTION_NAMES = ['opreturnindex', 'opreturnmaxsize', 'opreturnreindex', 'opreturnmempool']
OPTION_ALIASES = ['fextindex', 'fextmaxsize', 'fextreindex', 'fextmempool']
INDEX_DIR = os.path.join('indexes', 'opreturn')
LOG_PREFIX = 'OP_RETURN index:'
# Any spelling of the index or of its options, in a line of the log or in a path.
INDEX_TEXT = re.compile(r'op_?ret|fext', re.IGNORECASE)
# The lines in which the node lists the options it was given.
OPTION_ARG_LINE = re.compile(r'(Command-line|Config file|Setting file) arg: ')
# What a stopped node of this tree that never kept the index holds in its network's directory (with the default
# wallet of the test framework, and the MWEB files O000000.dat and leaf000000.dat) and in the directory of its indexes
# (the block filter index is on by default). A file that the node gains for another reason is added here.
CHAIN_DIR_ENTRIES = {'.lock', '.walletlock', 'O000000.dat', 'anchors.dat', 'banlist.dat', 'blocks', 'chainstate',
                     'db.log', 'debug.log', 'fee_estimates.dat', 'indexes', 'leaf000000.dat', 'mempool.dat',
                     'peers.dat', 'settings.json', 'wallet.dat'}
INDEXES_ENTRIES = {'blockfilter'}
# The names of the index's threads on Linux (its worker, and the thread of its list of unconfirmed outputs): the tree's
# "b-" and the name, cut at 15 characters.
WORKER_THREAD = 'b-opret-worker'
MEMPOOL_THREAD = 'b-opret-mempool'
# The RPC calls of the index, which exist only while it is kept.
CALLS = ['getopreturninfo', 'listopreturns', 'searchopreturns', 'getblockopreturns', 'gettxopreturns',
         'getmempoolopreturns']
def is_fext_program(binary):
    """Whether the node program is ferrite-qt-fext, which keeps the OP_RETURN index by default."""
    return os.path.basename(binary).startswith('ferrite-qt-fext')


def ignored_line(name):
    """The log line of an option set to no effect while the index is off."""
    return '{} off, so -{} is ignored'.format(LOG_PREFIX, name)


class OpReturnOffTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()
        if is_fext_program(self.options.bitcoind):
            raise SkipTest("the node program is ferrite-qt-fext, which keeps the OP_RETURN index by default")

    def help_text(self, *arguments):
        result = subprocess.run([self.options.bitcoind, '-help'] + list(arguments), stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, timeout=120)
        assert_equal(result.returncode, 0)
        return result.stdout.decode()

    def chain_dir(self):
        return os.path.join(self.nodes[0].datadir, self.chain)

    def debug_log(self):
        with open(os.path.join(self.chain_dir(), 'debug.log'), encoding='utf-8') as f:
            return f.read()

    def help_lines(self):
        """The lines the index's options add to the help of ferrited and ferrite-qt: what the help of a build without
        the index lacks, and all it lacks (contrib/devtools/fext-help-diff.sh compares with such a build)."""
        path = os.path.join(self.config['environment']['SRCDIR'], 'contrib', 'devtools', 'fext-help-lines.txt')
        with open(path, encoding='utf-8') as f:
            return f.read()

    def index_lines(self, position):
        """The lines of the log since a place in it that name the index or its options in any spelling, but for the
        lines that list the options the node was given. The test's own directory, whose name holds the test's, is
        taken out of each line first."""
        lines = []
        for line in self.debug_log()[position:].splitlines():
            line = line.replace(self.options.tmpdir, '')
            if INDEX_TEXT.search(line) and not OPTION_ARG_LINE.search(line):
                lines.append(line)
        return lines

    def threads(self):
        """The names of the node's threads, or None where the system does not tell them."""
        task_dir = '/proc/{}/task'.format(self.nodes[0].process.pid)
        if not os.path.isdir(task_dir):
            return None
        names = set()
        for task in os.listdir(task_dir):
            try:
                with open(os.path.join(task_dir, task, 'comm'), encoding='utf-8') as f:
                    names.add(f.read().strip())
            except OSError:
                pass  # a thread that ended meanwhile
        return names

    def send_message(self, text):
        """A transaction with one OP_RETURN output, whose data is the text, sent to the mempool."""
        node = self.nodes[0]
        raw = node.createrawtransaction([], [{'data': text.encode().hex()}])
        funded = node.fundrawtransaction(raw)
        signed = node.signrawtransactionwithwallet(funded['hex'])
        return node.sendrawtransaction(signed['hex'])

    def mine_messages(self, texts):
        for text in texts:
            self.send_message(text)
        self.nodes[0].generate(1)

    def restart(self, extra_args=None):
        """Restarts the node; the place in the log where its new run begins."""
        self.stop_node(0)
        position = len(self.debug_log())
        self.start_node(0, extra_args=extra_args)
        return position

    def snapshot(self, path):
        """Every file below a directory with its size, time of change and SHA-256: what any write would change."""
        files = {}
        for directory, _, names in os.walk(path):
            for name in names:
                full = os.path.join(directory, name)
                with open(full, 'rb') as f:
                    digest = hashlib.sha256(f.read()).hexdigest()
                status = os.stat(full)
                files[os.path.relpath(full, path)] = (status.st_size, status.st_mtime_ns, digest)
        return files

    def check_files(self, left_index=False):
        """The stopped node's data directory holds what a node without the index holds: no path that names the index
        or its options in any spelling (but the index an earlier run left, which the test compares itself), and
        exactly the expected entries in the network's directory and in its directory of indexes."""
        datadir = self.nodes[0].datadir
        left = os.path.join(self.chain, INDEX_DIR)
        for directory, dirs, files in os.walk(datadir):
            for name in dirs + files:
                path = os.path.relpath(os.path.join(directory, name), datadir)
                if left_index and (path == left or path.startswith(left + os.sep)):
                    continue
                assert INDEX_TEXT.search(path) is None, path
        assert_equal(set(os.listdir(self.chain_dir())), CHAIN_DIR_ENTRIES)
        indexes = set(os.listdir(os.path.join(self.chain_dir(), 'indexes')))
        assert_equal(indexes, INDEXES_ENTRIES | ({'opreturn'} if left_index else set()))

    def check_off(self, position, logged=()):
        """The index left no trace in this run so far: in the log only the lines given (an option logged as ignored),
        no thread and no RPC call."""
        node = self.nodes[0]
        lines = self.index_lines(position)
        assert_equal(len(lines), len(logged))
        for line, expected in zip(lines, logged):
            assert line.endswith(expected), (line, expected)
        threads = self.threads()
        if threads is not None:
            assert WORKER_THREAD not in threads, threads
            assert MEMPOOL_THREAD not in threads, threads
        assert 'opreturn' not in node.help().lower()
        for call in CALLS:
            assert_raises_rpc_error(-32601, 'Method not found', getattr(node, call))

    def run_test(self):
        node = self.nodes[0]

        self.log.info("The help lists the index's options exactly as committed, and nothing else of the index")
        help_text = self.help_text()
        help_lines = self.help_lines()
        assert_equal(help_text.count(help_lines), 1)
        rest = help_text.replace(help_lines, '')
        assert INDEX_TEXT.search(rest) is None, INDEX_TEXT.search(rest)
        debug_help = self.help_text('-help-debug')
        for name in OPTION_ALIASES:
            assert '\n  -' + name not in debug_help, name

        self.log.info("With no option set the node keeps no index while it mines and restarts with OP_RETURN outputs")
        self.mine_messages(['first message', 'second message'])
        self.check_off(0)
        position = self.restart()
        self.mine_messages(['third message'])
        self.check_off(position)
        self.stop_node(0)
        self.check_files()
        self.start_node(0)

        self.log.info("The options are accepted under both names with the index off; each one set is logged once as ignored")
        off_args = ['-opreturnindex=0', '-fextindex=0', '-opreturnmaxsize=2048', '-fextmaxsize=2048',
                    '-opreturnreindex=1', '-fextreindex=1', '-opreturnmempool=1', '-fextmempool=1']
        ignored = (ignored_line('opreturnmaxsize'), ignored_line('opreturnreindex'), ignored_line('opreturnmempool'))
        position = self.restart(off_args)
        self.mine_messages(['fourth message'])
        self.check_off(position, ignored)
        with open(os.path.join(node.datadir, 'ferrite.conf'), 'a', encoding='utf-8') as f:
            f.write(''.join(option.lstrip('-') + '\n' for option in off_args))
        position = self.restart()
        self.mine_messages(['fifth message'])
        self.check_off(position, ignored)
        self.stop_node(0)
        self.check_files()
        with open(os.path.join(node.datadir, 'ferrite.conf'), encoding='utf-8') as f:
            kept = [line for line in f.read().splitlines() if not line.startswith(tuple(OPTION_NAMES + OPTION_ALIASES))]
        with open(os.path.join(node.datadir, 'ferrite.conf'), 'w', encoding='utf-8') as f:
            f.write('\n'.join(kept) + '\n')

        self.log.info("A size limit that may not be set stops start-up, also with the index off")
        node.assert_start_raises_init_error(
            ['-opreturnmaxsize=50'], 'Error: -opreturnmaxsize must be 0 (no limit) or from 100 to 4194304 MiB')
        node.assert_start_raises_init_error(
            ['-fextmaxsize=4194305'], 'Error: -fextmaxsize must be 0 (no limit) or from 100 to 4194304 MiB')

        self.log.info("An index left by a run with the index on is not opened while the index is off")
        # First the test's probes see an index that is on: its lines, its thread and its directory.
        position = len(self.debug_log())
        self.start_node(0, extra_args=['-opreturnindex=1'])
        self.wait_until(lambda: any(line.endswith(('state RUNNING', 'state BACKFILLING')) for line in self.index_lines(position)))
        threads = self.threads()
        if threads is not None:
            assert WORKER_THREAD in threads and MEMPOOL_THREAD in threads, threads
        self.mine_messages(['sixth message'])
        height = node.getblockcount()
        self.stop_node(0)
        index_dir = os.path.join(self.chain_dir(), INDEX_DIR)
        before = self.snapshot(index_dir)
        assert before
        for extra_args in [[], ['-reindex'], ['-reindex-chainstate']]:
            self.log.info("... started with {}".format(' '.join(extra_args) or 'no option'))
            position = len(self.debug_log())
            self.start_node(0, extra_args=extra_args)
            self.wait_until(lambda: node.getblockcount() == height)
            self.mine_messages(['while off'])
            height += 1
            self.check_off(position)
            self.stop_node(0)
            assert_equal(self.snapshot(index_dir), before)
            self.check_files(left_index=True)
        self.start_node(0)


if __name__ == '__main__':
    OpReturnOffTest().main()
