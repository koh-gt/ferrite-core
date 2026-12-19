#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test contrib/devtools/fext-node-logs.py, the check of the OP_RETURN index in the debug logs of test nodes.

CI keeps the data directories of the nodes that the functional tests started and runs that check over their logs:
it is what tells CI that an index failed, or never ran, in some test. Its rules are pinned here on small logs that
this test writes:

- a start with the index on must show the index running, and a start with it off must not;
- a failed index is a fault, unless the test that made it fail announced the failure in the log before the start;
- an announced failure must come, in a start with the index on, and the announcement holds for one start;
- with --option-at-every-start, every start must set the index's option on.

The logs are written to a temporary directory outside this test's own: CI checks every log below the tests'
directories afterwards, and these logs hold failures on purpose. The test starts no node.
"""

import os
import subprocess
import sys
import tempfile

from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal

TIME = '2026-01-01T00:00:00Z '
START = TIME + 'Ferrite Core version v4.0.0 (release build)'
ON = TIME + 'Command-line arg: opreturnindex="1"'
OFF = TIME + 'Command-line arg: opreturnindex="0"'
NO_WALLET = TIME + 'Config file arg: [regtest] disablewallet="1"'
OTHER_OPTION = TIME + 'Command-line arg: server="1"'
RUNNING = TIME + '[opreturn] OP_RETURN index: state RUNNING'
BACKFILLING = TIME + 'OP_RETURN index: state BACKFILLING'
FAILED = TIME + 'OP_RETURN index: state FAILED (OPEN_FAILED)'
HOOK_ERROR = TIME + 'FEXT: an unexpected error in the page'
# A node started with -mocktime logs the mock time after the time of each line once it has read its options.
MOCKTIME = TIME + '(mocktime: 2023-11-15T00:15:51Z) '
ON_MOCKTIME = MOCKTIME + '[init] Command-line arg: opreturnindex="1"'
RUNNING_MOCKTIME = MOCKTIME + '[opreturn] OP_RETURN index: state RUNNING'
# The line a test appends to a stopped node's log, as rpc_opreturn.py does: without a time, as the test writes it.
ANNOUNCED = 'fext-node-logs: the OP_RETURN index is expected to fail in the next start'

# Each case: its name, the logs of its nodes (each a list of lines), the check's arguments, the exit status it must
# give and a text its output must hold.
CASES = [
    ("the index runs", [[START, ON, RUNNING]], [], 0, "1 logs, 1 starts of a node, 1 of them with the OP_RETURN index on, 0 of those with a failure that a test announced: as expected"),
    ("the index reads older blocks", [[START, ON, BACKFILLING]], [], 0, "as expected"),
    ("on by default with a wallet", [[START, OTHER_OPTION, RUNNING]], [], 0, "1 of them with the OP_RETURN index on"),
    ("the index never ran", [[START, ON]], [], 1, "start 1: the OP_RETURN index is on, but it never ran"),
    ("the index is off", [[START, OFF], [START, NO_WALLET]], [], 0, "2 logs, 2 starts of a node, 0 of them with the OP_RETURN index on"),
    ("the index is off, but ran", [[START, OFF, RUNNING]], [], 1, "start 1: the OP_RETURN index is off, but it ran"),
    ("the index failed", [[START, ON, RUNNING, FAILED]], [], 1, "the OP_RETURN index failed: OP_RETURN index: state FAILED (OPEN_FAILED)"),
    ("the GUI caught an error", [[START, ON, RUNNING, HOOK_ERROR]], [], 1, "the GUI caught an error (in a hook or in the FEXT tab)"),
    ("a start without options", [[START, RUNNING]], [], 1, "start 1: logged no options"),
    ("a log without a start", [[ON, RUNNING]], [], 1, "no start of a node"),
    ("an announced failure", [[START, ON, RUNNING, ANNOUNCED, START, ON, FAILED, START, ON, RUNNING]], [], 0,
     "3 starts of a node, 3 of them with the OP_RETURN index on, 1 of those with a failure that a test announced: as expected"),
    ("an announced failure of an index that ran first", [[ANNOUNCED, START, ON, RUNNING, FAILED]], [], 0, "as expected"),
    ("the announcement holds for one start", [[ANNOUNCED, START, ON, FAILED, START, ON, FAILED]], [], 1, "the OP_RETURN index failed"),
    ("the start after an announced failure must run", [[ANNOUNCED, START, ON, FAILED, START, ON]], [], 1, "start 2: the OP_RETURN index is on, but it never ran"),
    ("an announced failure that did not come", [[ANNOUNCED, START, ON, RUNNING]], [], 1,
     "start 1: a failure of the OP_RETURN index was announced for this start, but the index did not fail"),
    ("an announced failure with the index off", [[ANNOUNCED, START, OFF]], [], 1,
     "start 1: a failure of the OP_RETURN index was announced for this start, but the index is off in it"),
    ("an announcement without a start", [[START, ON, RUNNING, ANNOUNCED]], [], 1,
     "a failure of the OP_RETURN index was announced, but no start followed"),
    ("another error in an announced start still counts", [[ANNOUNCED, START, ON, FAILED, HOOK_ERROR]], [], 1,
     "the GUI caught an error (in a hook or in the FEXT tab)"),
    ("an announced failure in another node's log does not excuse this one", [[ANNOUNCED, START, ON, FAILED], [START, ON, FAILED]], [], 1, "the OP_RETURN index failed"),
    ("the option at every start", [[START, ON, RUNNING, START, ON, RUNNING]], ['--option-at-every-start'], 0, "as expected"),
    ("a start without the option", [[START, ON, RUNNING, START, OTHER_OPTION, RUNNING]], ['--option-at-every-start'], 1,
     "start 2: the option of the OP_RETURN index is not on in this start"),
    ("an announced failure with the option at every start", [[ANNOUNCED, START, ON, FAILED]], ['--option-at-every-start'], 0, "as expected"),
    ("a node with a mock time", [[START, ON_MOCKTIME, RUNNING_MOCKTIME, START, ON_MOCKTIME, RUNNING_MOCKTIME]], ['--option-at-every-start'], 0,
     "2 starts of a node, 2 of them with the OP_RETURN index on"),
    ("no log", [], [], 1, "no regtest/debug.log below it"),
]


class OpReturnLogsTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 0
        self.setup_clean_chain = True

    def setup_network(self):
        pass  # the test starts no node

    def run_test(self):
        check = os.path.join(self.config["environment"]["SRCDIR"], "contrib", "devtools", "fext-node-logs.py")
        for name, logs, arguments, status, text in CASES:
            self.log.info("Case: %s" % name)
            with tempfile.TemporaryDirectory() as top:
                for i, lines in enumerate(logs):
                    directory = os.path.join(top, "node%d" % i, "regtest")
                    os.makedirs(directory)
                    with open(os.path.join(directory, "debug.log"), "w", encoding="utf-8") as f:
                        f.write("".join(line + "\n" for line in lines))
                result = subprocess.run([sys.executable, check] + arguments + [top], stdout=subprocess.PIPE,
                                        stderr=subprocess.PIPE, universal_newlines=True)
            if result.returncode != status or text not in result.stdout:
                raise AssertionError("%s: exit status %d (expected %d), output:\n%s%s" % (
                    name, result.returncode, status, result.stdout, result.stderr))

        self.log.info("Wrong usage: no directory, or one that does not exist")
        for arguments in [[], ["--option-at-every-start"], [os.path.join(self.options.tmpdir, "missing")]]:
            result = subprocess.run([sys.executable, check] + arguments, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    universal_newlines=True)
            assert_equal(result.returncode, 2)


if __name__ == '__main__':
    OpReturnLogsTest().main()
