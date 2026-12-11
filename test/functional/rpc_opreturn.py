#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test the rpc calls of the OP_RETURN index through a real node.

Every node keeps the index: the test passes -opreturnindex=1 itself, so that it
runs the same with ferrited, ferrite-qt and ferrite-qt-fext as the node. Node 1
has no wallet; it follows node 0's chain.

- info: getopreturninfo follows the index as blocks with OP_RETURN outputs are
  mined (its tip, the node's tip, its counts, its sequence, the list of
  unconfirmed outputs), and the node without a wallet answers the same;
- states: the index reading older blocks, and paused for lack of disk space,
  as getopreturninfo shows them (the two options for regtest only that hold
  the index there);
- help: the call is in the blockchain category of help, and its help begins
  with the EXPERIMENTAL line;
- named: a call with named parameters, through ferrite-cli -named;
- whitelist: a user whose -rpcwhitelist names the call may call it, and one
  whose list does not name it is refused (HTTP 403).
"""

import http.client
import os
import urllib.parse

from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, str_to_b64str

# The index's names, as src/opreturn/names.h spells them, and the two options for regtest only that hold it.
INDEX_ON = '-opreturnindex=1'
REINDEX_OPTION = '-opreturnreindex'
TEST_FREE_SPACE_OPTION = '-opreturntestfreespace'
TEST_BACKFILL_LOW_OPTION = '-opreturntestbackfilllow'
EXPERIMENTAL = 'EXPERIMENTAL warning: this call may be removed or changed in future releases.'
# Two rpc users of node 0 with the password "54321" (the salted hash of rpc_whitelist.py): one may call
# getopreturninfo and getblockcount, the other only getblockcount.
RPCAUTH_HASH = '8650ba41296f62092377a38547f361de$4620db7ba063ef4e2f7249853e9f3c5c3592a9619a759e3e6f1c63f2e22f1d21'
RPCAUTH_PASSWORD = '54321'
ALLOWED_USER = 'reader'
REFUSED_USER = 'counter'


def rpc_status(node, user, method):
    """The HTTP status of a call of `method` without parameters by `user` on `node`."""
    url = urllib.parse.urlparse(node.url)
    headers = {'Authorization': 'Basic ' + str_to_b64str('{}:{}'.format(user, RPCAUTH_PASSWORD))}
    connection = http.client.HTTPConnection(url.hostname, url.port)
    connection.connect()
    connection.request('POST', '/', '{"method": "' + method + '"}', headers)
    status = connection.getresponse().status
    connection.close()
    return status


class OpReturnRpcTest(BitcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        # A chain of its own, so that every block the index holds is one the test made.
        self.setup_clean_chain = True
        self.extra_args = [[INDEX_ON], [INDEX_ON, '-disablewallet']]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()

    def init_wallet(self, i):
        # Node 1 runs without a wallet.
        if i == 0:
            super().init_wallet(i)

    def setup_chain(self):
        super().setup_chain()
        with open(os.path.join(self.options.tmpdir, 'node0', 'ferrite.conf'), 'a', encoding='utf8') as f:
            f.write('rpcwhitelistdefault=0\n')
            f.write('rpcauth={}:{}\n'.format(ALLOWED_USER, RPCAUTH_HASH))
            f.write('rpcwhitelist={}:getopreturninfo,getblockcount\n'.format(ALLOWED_USER))
            f.write('rpcauth={}:{}\n'.format(REFUSED_USER, RPCAUTH_HASH))
            f.write('rpcwhitelist={}:getblockcount\n'.format(REFUSED_USER))

    def send_message(self, data):
        """A transaction with one OP_RETURN output holding `data`, sent to node 0's mempool; its txid."""
        node = self.nodes[0]
        raw = node.createrawtransaction([], [{'data': data.hex()}])
        funded = node.fundrawtransaction(raw)
        signed = node.signrawtransactionwithwallet(funded['hex'])
        return node.sendrawtransaction(signed['hex'])

    def wait_for_index(self, node, height):
        """Waits until node's index has recorded the node's block at `height`."""
        best = node.getblockhash(height)
        self.wait_until(lambda: node.getopreturninfo().get('tip', {}).get('hash') == best)

    def run_test(self):
        self.test_info()
        self.test_help()
        self.test_named()
        self.test_whitelist()
        self.test_states()

    def test_info(self):
        self.log.info("getopreturninfo follows the index as blocks with OP_RETURN outputs connect")
        node = self.nodes[0]
        self.wait_for_index(node, 0)
        info = node.getopreturninfo()
        assert_equal(info['state'], 'running')
        assert_equal(info['tip'], {'height': 0, 'hash': node.getblockhash(0)})
        assert_equal(info['node_tip'], info['tip'])
        assert_equal(info['synced'], True)
        assert_equal(info['initialblockdownload'], True)
        assert_equal(info['pruned'], False)
        assert_equal(info['gaps'], [])
        assert_equal(info['gaps_truncated'], False)
        assert_equal(info['rows'], 0)
        assert_equal(info['read_errors'], 0)
        assert_equal(info['mempool']['enabled'], True)
        assert_equal(len(info['mempool']['epoch']), 16)
        for key in ['error', 'floor', 'backfill_height']:
            assert key not in info, key

        node.generate(110)
        self.sync_all()
        sequence = node.getopreturninfo()['sequence']
        self.send_message(b'first')
        self.send_message(b'second')
        self.wait_until(lambda: node.getopreturninfo()['mempool']['transactions'] == 2)
        assert_equal(node.getopreturninfo()['mempool']['rows'], 2)
        node.generate(1)
        self.sync_all()
        for each in self.nodes:
            self.wait_for_index(each, 111)
        info = node.getopreturninfo()
        assert_equal(info['tip'], {'height': 111, 'hash': node.getbestblockhash()})
        assert_equal(info['synced'], True)
        assert_equal(info['initialblockdownload'], False)
        assert_equal(info['rows'], 2)
        assert_equal(info['transactions'], 2)
        assert_equal(info['blocks'], 1)
        assert_equal(info['lowest_height'], 0)
        assert info['sequence'] > sequence
        assert info['size_on_disk'] >= 0
        assert_equal(info['max_size'], 0)
        self.wait_until(lambda: node.getopreturninfo()['mempool']['transactions'] == 0)

        self.log.info("A node without a wallet keeps the index and answers the same")
        other = self.nodes[1].getopreturninfo()
        for key in ['state', 'synced', 'tip', 'node_tip', 'rows', 'transactions', 'blocks', 'gaps', 'lowest_height']:
            assert_equal(other[key], node.getopreturninfo()[key])

    def test_help(self):
        self.log.info("The call is in the blockchain category of help, and its help begins with the EXPERIMENTAL line")
        node = self.nodes[0]
        listing = node.help()
        blockchain = listing[listing.index('== Blockchain =='):]
        blockchain = blockchain[:blockchain.index('\n\n')]
        assert 'getopreturninfo' in blockchain.splitlines()
        assert '== Opreturn ==' not in listing
        text = node.help('getopreturninfo')
        assert text.startswith('getopreturninfo\n\n{}\n\nReturns the state of the OP_RETURN index (-opreturnindex).\n'.format(EXPERIMENTAL))
        assert all(c == '\n' or ' ' <= c <= '~' for c in text)

    def test_named(self):
        self.log.info("A call with named parameters works")
        node = self.nodes[0]
        assert_equal(node.cli('-named').getopreturninfo()['tip'], node.getopreturninfo()['tip'])

    def test_whitelist(self):
        self.log.info("-rpcwhitelist: a user may call getopreturninfo only when the list names it")
        node = self.nodes[0]
        assert_equal(rpc_status(node, ALLOWED_USER, 'getopreturninfo'), 200)
        assert_equal(rpc_status(node, ALLOWED_USER, 'getblockcount'), 200)
        assert_equal(rpc_status(node, REFUSED_USER, 'getopreturninfo'), 403)
        assert_equal(rpc_status(node, REFUSED_USER, 'getblockcount'), 200)

    def test_states(self):
        node = self.nodes[0]
        height = node.getblockcount()

        self.log.info("Rebuilt and held above its oldest blocks, the index reads older blocks: state backfilling")
        # The rebuilt index is live at the node's tip and reads the blocks below it, newest first; the test option
        # holds it at height 50, so the heights below stay to be read.
        self.restart_node(0, [INDEX_ON, REINDEX_OPTION, '{}=50'.format(TEST_BACKFILL_LOW_OPTION)])
        self.wait_until(lambda: node.getopreturninfo().get('backfill_height') == 49)
        info = node.getopreturninfo()
        assert_equal(info['state'], 'backfilling')
        assert_equal(info['synced'], False)
        assert_equal(info['tip']['height'], height)
        assert_equal(info['gaps'], [{'from': 0, 'to': 49, 'reason': 'pending'}])
        assert_equal(info['lowest_height'], 50)

        self.log.info("Without its hold it reads the rest and runs again")
        self.restart_node(0, [INDEX_ON])
        self.wait_until(lambda: node.getopreturninfo()['state'] == 'running')
        info = node.getopreturninfo()
        assert_equal(info['gaps'], [])
        assert_equal(info['synced'], True)
        assert 'backfill_height' not in info

        self.log.info("With too little free disk space it writes nothing: state paused_low_disk, and its tip stays")
        self.restart_node(0, [INDEX_ON, '{}=0'.format(TEST_FREE_SPACE_OPTION)])
        self.wait_until(lambda: node.getopreturninfo()['state'] == 'paused_low_disk')
        node.generate(1)
        self.wait_until(lambda: node.getopreturninfo()['node_tip']['height'] == height + 1)
        info = node.getopreturninfo()
        assert_equal(info['state'], 'paused_low_disk')
        assert_equal(info['synced'], False)
        assert_equal(info['tip']['height'], height)
        self.restart_node(0, [INDEX_ON])
        self.wait_for_index(node, height + 1)
        self.wait_until(lambda: node.getopreturninfo()['state'] == 'running')


if __name__ == '__main__':
    OpReturnRpcTest().main()
