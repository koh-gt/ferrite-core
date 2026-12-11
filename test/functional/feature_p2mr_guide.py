#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Follow doc/p2mr.md as a reader would, and check that it quotes what the node prints.

The guide shows the wallet refusing to pay a P2MR address (BIP 360) while the rules are not active, and a worked
example that builds P2MR outputs on regtest and spends them. This test reads the guide and runs its code blocks in
the order of the guide:

- a `$ ferrited ...` line selects the next node of NODE_OPTIONS, whose options must be exactly those of the line
  (without -regtest and -daemon). The framework starts all these nodes at the beginning, each with its own empty
  data directory and its own chain, so a change of a `ferrited` line in the guide needs the same change here;
- a `$ NAME=value` line sets a shell variable;
- a `$ ferrite-cli ...` line runs through the ferrite-cli of this build, on the node selected last, after the shell's
  quoting and with the variables set before; what it prints, on standard output or standard error, is compared with
  the lines that follow it in the guide;
- a python block runs in one namespace shared by all python blocks, and what it prints is compared with the block
  that follows it.

Not compared: a line `...`, which stands for any number of lines; block hashes (the `bestblock` lines, and the `hash`
that generateblock returns), which depend on the time; and the output of a command after which the guide quotes
nothing, which only has to succeed. Every other line must be identical, so a change of the node's behaviour, or of a
command, a line of code or a quoted result in the guide, fails here. The keys of the example come from fixed strings
and the signatures use 32 zero bytes of auxiliary data, so every other value is the same in every run.
"""

import contextlib
import difflib
import io
import os
import re
import shlex
import subprocess

from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal

GUIDE = os.path.join("doc", "p2mr.md")
# The options of the guide's `ferrited` lines, without -regtest and -daemon, in the order of the guide: the node that
# shows the wallet's refusal before activation, and the node of the worked example.
NODE_OPTIONS = [[], ["-vbparams=p2mr:-1:0", "-par=1"]]
# A fenced block: its indentation, its language and its lines. The closing fence has the same indentation.
FENCE = re.compile(r"^( *)```(\w*)\n(.*?)^\1```[ ]*$", re.S | re.M)
# A line that holds a block hash, which depends on the time the block was made.
BLOCK_HASH = re.compile(r'^( *"(bestblock|hash)": ")[0-9a-f]{64}(",?)$')
ASSIGNMENT = re.compile(r"^([A-Z_]+)=(\S+)$")


def read_blocks(text):
    """The fenced blocks of the guide, in order, as (language, lines), with the indentation of the fence removed."""
    blocks = []
    for indent, language, body in FENCE.findall(text):
        lines = [line[len(indent):] if line.startswith(indent) else line for line in body.rstrip("\n").split("\n")]
        blocks.append((language, lines))
    return blocks


def commands(lines):
    """The commands of a block and, for each, the lines the guide quotes after it."""
    result = []
    for line in lines:
        if line.startswith("$ "):
            result.append((line[2:], []))
        else:
            assert result, "a block with commands starts with a line that is not a command: {}".format(line)
            result[-1][1].append(line)
    return result


def expected_pattern(expected, command):
    """A regular expression for what a command prints, from the lines the guide quotes after it."""
    parts = []
    for line in expected:
        if line.strip() == "...":
            parts.append(r"(?:.*\n)*?")
            continue
        match = BLOCK_HASH.match(line)
        if match and (match.group(2) == "bestblock" or command.split()[2:3] == ["generateblock"]):
            parts.append(re.escape(match.group(1)) + "[0-9a-f]{64}" + re.escape(match.group(3)) + r"\n")
        else:
            parts.append(re.escape(line) + r"\n")
    return "".join(parts)


class P2MRGuideTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = len(NODE_OPTIONS)
        self.setup_clean_chain = True  # the worked example needs blocks 1 and 2 of a new chain
        self.extra_args = NODE_OPTIONS
        self.wallet_names = [False] * self.num_nodes  # the guide creates the one wallet it uses

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()
        self.skip_if_no_cli()

    def setup_network(self):
        self.setup_nodes()  # not connected: each node keeps its own chain, as on a reader's computer

    def run_test(self):
        with open(os.path.join(self.config["environment"]["SRCDIR"], GUIDE), encoding="utf8") as f:
            text = f.read()
        blocks = read_blocks(text)
        self.started = 0
        self.variables = {}
        namespace = {}
        python_blocks = cli_lines = 0
        for n, (language, lines) in enumerate(blocks):
            if language == "python":
                self.log.info("Python block {}".format(python_blocks + 1))
                self.run_python(python_blocks + 1, "\n".join(lines), namespace, blocks[n + 1][1])
                python_blocks += 1
            elif any(line.startswith("$ ") for line in lines):
                for command, expected in commands(lines):
                    cli_lines += self.run_command(command, expected)

        # Every block was read: a broken fence would hide the blocks after it.
        assert_equal(python_blocks, text.count("```python\n"))
        assert_equal(cli_lines, len(re.findall(r"^ *\$ ferrite-cli ", text, re.M)))
        assert_equal(self.started, len(NODE_OPTIONS))

    def run_python(self, number, code, namespace, expected):
        output = io.StringIO()
        try:
            with contextlib.redirect_stdout(output):
                exec(code, namespace)
        except Exception as e:
            # Name the block: the traceback alone shows only a line number inside the block.
            raise AssertionError("python block {} of doc/p2mr.md fails: {!r}".format(number, e)) from e
        self.check_output("python block {}".format(number), expected, output.getvalue().rstrip("\n").split("\n"))

    def run_command(self, command, expected):
        """Run one `$` line of the guide; return 1 for a ferrite-cli command, else 0."""
        assignment = ASSIGNMENT.match(command)
        if assignment:
            assert_equal(expected, [])
            self.variables[assignment.group(1)] = assignment.group(2)
            return 0
        for name in re.findall(r"\$([A-Z_]+)", command):
            assert name in self.variables, "the guide uses ${} before it sets it".format(name)
            command = command.replace("$" + name, self.variables[name])
        words = shlex.split(command)
        if words[0] == "ferrited":
            self.log.info("Node {}: {}".format(self.started, command))
            assert_equal([w for w in words[1:] if w not in ("-regtest", "-daemon")], NODE_OPTIONS[self.started])
            self.node = self.nodes[self.started]
            self.started += 1
            return 0
        assert_equal(words[0], "ferrite-cli")
        assert self.started > 0 and self.node.running, "the guide runs {} without a running node".format(command)
        self.log.info(" ".join(words[:3])[:100])
        if words[2:] == ["stop"]:
            # The framework keeps an idle HTTP connection to the node, and a node that stops waits for its idle
            # connections to time out (30 seconds). Replace it by a new connection, which is not opened before it is
            # used; the old one is closed when it is released.
            self.node.rpc._set_conn()
        cli = self.node.cli
        result = subprocess.run([cli.binary, "-datadir=" + cli.datadir] + words[1:], capture_output=True, text=True)
        if words[2:] == ["stop"]:
            self.node.wait_until_stopped()
        if expected:
            self.check_output(command, expected, (result.stdout + result.stderr).rstrip("\n").split("\n"))
        else:
            assert_equal(result.returncode, 0)
        return 1

    def check_output(self, what, expected, output):
        if re.fullmatch(expected_pattern(expected, what), "\n".join(output) + "\n"):
            return
        diff = "\n".join(difflib.unified_diff(expected, output, "doc/p2mr.md", "printed", lineterm=""))
        raise AssertionError("{} does not print what doc/p2mr.md quotes:\n{}".format(what[:100], diff))


if __name__ == '__main__':
    P2MRGuideTest().main()
