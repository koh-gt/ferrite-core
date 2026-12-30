#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that -whitelist gives no permissions to peers that connect through Tor.

Each of them reaches the node from the address of the local Tor daemon, so a
range that holds this address says nothing about them. This holds for each
address given with -bind=<address>:<port>=onion, one that stands for all
addresses of the computer included.
"""
from test_framework.netutil import test_ipv6_local
from test_framework.p2p import P2PInterface
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import (
    assert_equal,
    p2p_port,
)


class OnionPermissionsTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1

    def permissions_of(self, port, address="127.0.0.1"):
        """What a new peer that connects to this address and port gets"""
        node = self.nodes[0]
        node.add_p2p_connection(P2PInterface(), dstaddr=address, dstport=port)
        info = node.getpeerinfo()
        assert_equal(len(info), 1)
        node.disconnect_p2ps()
        return sorted(info[0]["permissions"]), info[0]["network"]

    def run_test(self):
        port = p2p_port(0)
        onion_port = p2p_port(1)
        onion_bind = "-bind=127.0.0.1:{}=onion".format(onion_port)

        for whitelist, expected in [
            ("-whitelist=127.0.0.1", ["download", "mempool", "noban", "relay"]),
            ("-whitelist=noban,bloomfilter@127.0.0.0/8", ["bloomfilter", "download", "noban"]),
            ("-whitelist=0.0.0.0/0", ["download", "mempool", "noban", "relay"]),
        ]:
            self.log.info("Test {}".format(whitelist))
            self.restart_node(0, extra_args=[onion_bind, whitelist])
            assert_equal(self.permissions_of(port), (expected, "unroutable"))
            assert_equal(self.permissions_of(onion_port), ([], "onion"))

        everything = ["download", "mempool", "noban", "relay"]

        self.log.info("Test a bind for Tor on all addresses of the computer")
        self.restart_node(0, extra_args=["-bind=0.0.0.0:{}=onion".format(onion_port), "-whitelist=0.0.0.0/0"])
        assert_equal(self.permissions_of(port), (everything, "unroutable"))
        assert_equal(self.permissions_of(onion_port), ([], "onion"))
        if test_ipv6_local():
            self.restart_node(0, extra_args=["-bind=[::]:{}=onion".format(onion_port), "-whitelist=::/0"])
            assert_equal(self.permissions_of(onion_port, "::1"), ([], "onion"))

        self.log.info("Test an ordinary bind on all addresses that takes the place of the one for Tor")
        self.restart_node(0, extra_args=["-bind=0.0.0.0:{}".format(onion_port), onion_bind, "-whitelist=0.0.0.0/0"])
        assert_equal(self.permissions_of(onion_port), ([], "onion"))

        self.log.info("Test that -whitebind still gives permissions to peers that connect through Tor")
        self.restart_node(0, extra_args=["-whitebind=noban@127.0.0.1:{}".format(onion_port), onion_bind, "-whitelist=0.0.0.0/0"])
        assert_equal(self.permissions_of(onion_port), (["download", "noban"], "onion"))


if __name__ == '__main__':
    OnionPermissionsTest().main()
