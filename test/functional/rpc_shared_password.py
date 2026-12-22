#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test a node that has the RPC user name and password that earlier versions wrote into every ferrite.conf.

Everyone knows them, and an upgrade does not change the file. Such a node
- goes on serving the programs that use them,
- warns, in the log and in the "warnings" of the RPCs, and
- does not run the requests of a web browser, because any web page can make a browser send them.
Nodes with another password or with the cookie file are not affected."""
import http.client
import json
import os
import urllib.parse

from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import (
    assert_equal,
    get_datadir_path,
    str_to_b64str,
)

WARNING = "Warning: this node uses the RPC password that earlier versions wrote into every ferrite.conf"
REFUSED = "refused a request from a web browser"
# What tells a browser from other programs.
BROWSERS = [
    {"Origin": "https://example.com"},  # the page of a web site
    {"Origin": "null"},  # a page without a site of its own, such as a sandboxed frame
    {"Origin": "http://node.example.com"},  # a page whose name leads to this computer
    # Requests of a browser without the Origin header
    {"User-Agent": "Mozilla/5.0 (X11; Linux x86_64; rv:102.0) Gecko/20100101 Firefox/102.0"},
    {"User-Agent": "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/17.0 Safari/605.1.15"},
]
PROGRAMS = [
    {},
    {"User-Agent": "curl/8.5.0"},
    {"User-Agent": "Mozilla/5.0 (Windows NT; Windows NT 10.0; en-US) WindowsPowerShell/5.1.19041.1682"},
]
RPCAUTH = "rpcauth=rt:93648e835a54c573682c2eb19f882535$7681e9c5b74bdd85e78166031d2058e1069b3ed7ed967c93fc63abba06f31144"
RPCAUTH_PASSWORD = "cA773lm788buwYe4g4WT+05pKyNruVKjQ25x3n0DQcM="


class SharedPasswordTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 3
        self.setup_clean_chain = True
        self.supports_cli = False

    def setup_chain(self):
        super().setup_chain()
        for i, lines in enumerate([
            ["rpcuser=user", "rpcpassword=password", RPCAUTH],  # as an earlier version wrote it, and one more user
            ["rpcuser=user", "rpcpassword=another"],
            [],  # the cookie file
        ]):
            with open(os.path.join(get_datadir_path(self.options.tmpdir, i), "ferrite.conf"), 'a', encoding='utf8') as f:
                f.writelines(line + "\n" for line in lines)

    def setup_network(self):
        self.setup_nodes()

    def post(self, node, user, password, request, headers, path="/"):
        """Send a request; return the status and the body of the answer."""
        url = urllib.parse.urlparse(node.url)
        headers = {**headers, "Authorization": "Basic " + str_to_b64str(f"{user}:{password}")}
        conn = http.client.HTTPConnection(url.hostname, url.port)
        conn.request("POST", path, json.dumps(request), headers)
        response = conn.getresponse()
        body = response.read()
        conn.close()
        return response.status, body

    def run_test(self):
        shared, another, cookie = self.nodes
        ban = {"method": "setban", "params": ["192.0.2.1", "add"], "id": 1}
        unban = {"method": "setban", "params": ["192.0.2.1", "remove"], "id": 1}

        self.log.info("With the shared password, a request of a web browser is refused and not run")
        for browser in BROWSERS:
            for path in ["/", "/wallet/"] if self.is_wallet_compiled() else ["/"]:
                for request in [ban, [ban]]:
                    with shared.assert_debug_log([REFUSED]):
                        status, body = self.post(shared, "user", "password", request, browser, path)
                    assert_equal(status, 403)
                    assert b"ferrite.conf" in body
        assert_equal(shared.listbanned(), [])
        self.log.info("A wrong password is still answered as before")
        assert_equal(self.post(shared, "user", "wrong", ban, BROWSERS[0])[0], 401)

        self.log.info("Other programs can go on using the shared password")
        for program in PROGRAMS:
            assert_equal(self.post(shared, "user", "password", ban, program)[0], 200)
            assert_equal(len(shared.listbanned()), 1)
            assert_equal(self.post(shared, "user", "password", [unban], program)[0], 200)
            assert_equal(shared.listbanned(), [])

        self.log.info("Nothing changes for a password of the user's own and for the cookie file")
        cookie_url = urllib.parse.urlparse(cookie.url)
        for node, user, password in [
            (shared, "rt", RPCAUTH_PASSWORD),
            (another, "user", "another"),
            (cookie, cookie_url.username, cookie_url.password),
        ]:
            for headers in PROGRAMS + BROWSERS:
                assert_equal(self.post(node, user, password, {"method": "getblockcount", "id": 1}, headers)[0], 200)

        self.log.info("Only the node with the shared password warns")
        for node in self.nodes:
            for info in [node.getnetworkinfo(), node.getblockchaininfo(), node.getmininginfo()]:
                assert_equal(WARNING in info["warnings"], node == shared)
        self.stop_nodes()
        with shared.assert_debug_log([WARNING]):
            self.start_node(0)
        for i in [1, 2]:
            with self.nodes[i].assert_debug_log([], unexpected_msgs=[WARNING]):
                self.start_node(i)

        self.log.info("Without -debug=rpc only the first refused request is logged")
        self.restart_node(0, extra_args=["-debugexclude=rpc"])
        with shared.assert_debug_log([REFUSED]):
            self.post(shared, "user", "password", ban, BROWSERS[0])
        with shared.assert_debug_log([], unexpected_msgs=[REFUSED]):
            for browser in BROWSERS:
                assert_equal(self.post(shared, "user", "password", ban, browser)[0], 403)

        self.log.info("Without the two lines the node uses the cookie file and does not warn")
        self.stop_node(0)
        conf = os.path.join(get_datadir_path(self.options.tmpdir, 0), "ferrite.conf")
        with open(conf, encoding='utf8') as f:
            lines = [line for line in f if not line.startswith(("rpcuser=", "rpcpassword="))]
        with open(conf, 'w', encoding='utf8') as f:
            f.writelines(lines)
        self.start_node(0)
        assert WARNING not in shared.getnetworkinfo()["warnings"]
        assert_equal(self.post(shared, "user", "password", ban, {})[0], 401)


if __name__ == '__main__':
    SharedPasswordTest().main()
