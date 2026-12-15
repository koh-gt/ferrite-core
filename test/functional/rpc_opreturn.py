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
- help: the calls are in the blockchain category of help, and their help
  begins with the EXPERIMENTAL line;
- named: calls with named parameters, through ferrite-cli -named;
- whitelist: a user whose -rpcwhitelist names a call may call it, and one
  whose list does not name it is refused (HTTP 403);
- paging: listopreturns in both orders, through ferrite-cli with every
  numeric argument, gives exactly the OP_RETURN outputs that getblock shows;
- block: getblockopreturns, through ferrite-cli, gives each block's
  OP_RETURN outputs and the proof that gettxoutproof makes for their
  transactions, which verifytxoutproof accepts; and its errors;
- follow_cases: a follower that works as the help of listopreturns says
  holds exactly the outputs of the active chain after new blocks, a page
  boundary inside a block, a reorganisation below its cursor (and a second
  one), a start above the tip and restarts of the node;
- reorg: a cursor at, inside and below a fork, and invalidateblock while a
  client pages;
- node_behind: a node that lost its newest blocks answers a stored cursor
  with "waiting" node_behind, and goes on once it has the blocks again;
- follow_after_block: right after each of 200 blocks with a message, the
  follower gets the block's rows (asking again after an answer that waits);
- follow_after_block_unseen: the same with -opreturnmempool=0, where the
  coins of a block's transactions are looked up after the block is written:
  no row is ever stored with its payer "pending";
- states: the index reading older blocks and paused for lack of disk space,
  as getopreturninfo and listopreturns show them (the two options for
  regtest only that hold the index there).
"""

import http.client
import os
import shutil
import urllib.parse

from test_framework.authproxy import JSONRPCException
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error, str_to_b64str

# The index's names, as src/opreturn/names.h spells them, and the two options for regtest only that hold it.
INDEX_ON = '-opreturnindex=1'
REINDEX_OPTION = '-opreturnreindex'
MEMPOOL_OFF = '-opreturnmempool=0'
TEST_FREE_SPACE_OPTION = '-opreturntestfreespace'
TEST_BACKFILL_LOW_OPTION = '-opreturntestbackfilllow'
EXPERIMENTAL = 'EXPERIMENTAL warning: this call may be removed or changed in future releases.'
# Two rpc users of node 0 with the password "54321" (the salted hash of rpc_whitelist.py): one may call the index's
# calls and getblockcount, the other only getblockcount.
RPCAUTH_HASH = '8650ba41296f62092377a38547f361de$4620db7ba063ef4e2f7249853e9f3c5c3592a9619a759e3e6f1c63f2e22f1d21'
RPCAUTH_PASSWORD = '54321'
ALLOWED_USER = 'reader'
REFUSED_USER = 'counter'
# The start of a coinbase's witness commitment, which is not an OP_RETURN row: OP_RETURN, a push of 36 bytes, aa21a9ed.
COMMITMENT_START = '6a24aa21a9ed'


def rpc_status(node, user, method, params='[]'):
    """The HTTP status of a call of `method` by `user` on `node`."""
    url = urllib.parse.urlparse(node.url)
    headers = {'Authorization': 'Basic ' + str_to_b64str('{}:{}'.format(user, RPCAUTH_PASSWORD))}
    connection = http.client.HTTPConnection(url.hostname, url.port)
    connection.connect()
    connection.request('POST', '/', '{"method": "' + method + '", "params": ' + params + '}', headers)
    status = connection.getresponse().status
    connection.close()
    return status


def cursor_height(cursor):
    """The height a cursor names (bytes 2 to 5 of its layout); the clients themselves treat cursors as opaque."""
    return int(cursor[4:12], 16)


def chain_rows(node, first, last):
    """The OP_RETURN outputs of the active chain's blocks from `first` to `last`, as getblock shows them: every output
    whose script begins with OP_RETURN, but the coinbase's witness commitment (its last output that begins as one)."""
    rows = set()
    for height in range(first, last + 1):
        block = node.getblock(node.getblockhash(height), 2)
        for position, tx in enumerate(block['tx']):
            commitments = [o['n'] for o in tx['vout'] if position == 0 and o['scriptPubKey']['hex'].startswith(COMMITMENT_START)]
            for output in tx['vout']:
                if output['scriptPubKey']['hex'].startswith('6a') and output['n'] not in commitments[-1:]:
                    rows.add((block['hash'], tx['txid'], output['n']))
    return rows


class Follower:
    """A follower as the help of listopreturns says one works: order "asc", the same from_height on every call, the
    "next" of the answer before; rows kept under (block hash, txid, vout) with that "next"; after error -5, calls with
    the block hashes of its stored rows, newest first, until one is accepted, dropping the rows above that block. It
    keeps the gaps it was told of."""

    def __init__(self, node, from_height=0, count=1000):
        self.node = node
        self.from_height = from_height
        self.count = count
        self.rows = {}
        self.gaps = []
        self.cursor = ''

    def call(self, cursor):
        return self.node.listopreturns('asc', cursor, self.count, self.from_height)

    def step(self):
        try:
            page = self.call(self.cursor)
        except JSONRPCException as e:
            if e.error['code'] != -5:
                raise
            page = self.recover()
        self.store(page)
        return page

    def recover(self):
        for height, block in sorted({(r['height'], r['blockhash']) for r in self.rows.values()}, reverse=True):
            try:
                page = self.call(block)
            except JSONRPCException as e:
                if e.error['code'] != -5:
                    raise
                continue
            self.rows = {key: row for key, row in self.rows.items() if row['height'] <= height}
            self.gaps = [gap for gap in self.gaps if gap['to'] <= height]
            return page
        self.rows, self.gaps, self.cursor = {}, [], ''
        return self.call('')

    def store(self, page):
        for row in page['rows']:
            key = (row['blockhash'], row['txid'], row['vout'])
            assert key not in self.rows, key
            assert row['paid_by']['type'] != 'pending', row
            self.rows[key] = row
        for gap in page['gaps']:
            assert gap['reason'] != 'pending', gap
            self.gaps.append(gap)
        if 'next' in page:
            self.cursor = page['next']

    def run(self, test, until_height=None):
        """Calls until an answer neither has "more" nor waits, or, with until_height, until the cursor is there."""
        def done():
            page = self.step()
            while page['more']:
                page = self.step()
            if until_height is not None:
                return self.cursor and cursor_height(self.cursor) >= until_height and 'waiting' not in page
            return 'waiting' not in page
        test.wait_until(done)

    def check(self):
        """The follower holds exactly the OP_RETURN outputs of the active chain from from_height up to its cursor's
        block, but those at heights it was told were gaps."""
        last = cursor_height(self.cursor)
        expected = {row for row in chain_rows(self.node, self.from_height, last)
                    if not any(gap['from'] <= self.node.getblock(row[0])['height'] <= gap['to'] for gap in self.gaps)}
        assert_equal(set(self.rows), expected)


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
            f.write('rpcwhitelist={}:getopreturninfo,listopreturns,getblockcount\n'.format(ALLOWED_USER))
            f.write('rpcauth={}:{}\n'.format(REFUSED_USER, RPCAUTH_HASH))
            f.write('rpcwhitelist={}:getblockcount\n'.format(REFUSED_USER))

    def send_message(self, data):
        """A transaction with one OP_RETURN output holding `data`, sent to node 0's mempool; its txid."""
        node = self.nodes[0]
        raw = node.createrawtransaction([], [{'data': data.hex()}])
        funded = node.fundrawtransaction(raw)
        signed = node.signrawtransactionwithwallet(funded['hex'])
        return node.sendrawtransaction(signed['hex'])

    def mine(self, count=1):
        """Mines on node 0, waits for node 1, and for both indexes to have the new tip."""
        self.nodes[0].generate(count)
        self.sync_all()
        for node in self.nodes:
            self.wait_for_index(node, node.getblockcount())

    def wait_for_index(self, node, height):
        """Waits until node's index has recorded the node's block at `height`."""
        best = node.getblockhash(height)
        self.wait_until(lambda: node.getopreturninfo().get('tip', {}).get('hash') == best)

    def run_test(self):
        self.test_info()
        self.test_help()
        self.test_named()
        self.test_whitelist()
        self.test_paging()
        self.test_block()
        self.test_follow_cases()
        self.test_reorg()
        self.test_node_behind()
        self.test_follow_after_block()
        self.test_follow_after_block_unseen()
        self.test_states()
        self.test_failed()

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

        self.mine(110)
        sequence = node.getopreturninfo()['sequence']
        self.send_message(b'first')
        self.send_message(b'second')
        self.wait_until(lambda: node.getopreturninfo()['mempool']['transactions'] == 2)
        assert_equal(node.getopreturninfo()['mempool']['rows'], 2)
        self.mine()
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
        for order in ['asc', 'desc']:
            assert_equal(self.nodes[1].listopreturns(order, '', 1000, 0, None, 2), node.listopreturns(order, '', 1000, 0, None, 2))

    def test_help(self):
        self.log.info("The calls are in the blockchain category of help, and their help begins with the EXPERIMENTAL line")
        node = self.nodes[0]
        listing = node.help()
        blockchain = listing[listing.index('== Blockchain =='):]
        blockchain = blockchain[:blockchain.index('\n\n')].splitlines()
        assert 'getopreturninfo' in blockchain
        assert 'listopreturns "order" ( "cursor" count from_height to_height verbosity )' in blockchain
        assert 'getblockopreturns "blockhash" ( verbosity )' in blockchain
        assert '== Opreturn ==' not in listing
        text = node.help('getopreturninfo')
        assert text.startswith('getopreturninfo\n\n{}\n\nReturns the state of the OP_RETURN index (-opreturnindex).\n'.format(EXPERIMENTAL))
        text = node.help('listopreturns')
        assert text.startswith('listopreturns "order" ( "cursor" count from_height to_height verbosity )\n\n{}\n\n'.format(EXPERIMENTAL))
        text = node.help('getblockopreturns')
        assert text.startswith('getblockopreturns "blockhash" ( verbosity )\n\n{}\n\n'.format(EXPERIMENTAL))
        for call in ['getopreturninfo', 'listopreturns', 'getblockopreturns']:
            assert all(c == '\n' or ' ' <= c <= '~' for c in node.help(call))

    def test_named(self):
        self.log.info("Calls with named parameters work")
        node = self.nodes[0]
        assert_equal(node.cli('-named').getopreturninfo()['tip'], node.getopreturninfo()['tip'])
        named = node.cli.listopreturns(order='desc', count=1, verbosity=2)
        assert_equal(named, node.listopreturns('desc', '', 1, 0, None, 2))
        assert_equal(node.listopreturns(order='asc', from_height=111), node.listopreturns('asc', '', 100, 111))

    def test_whitelist(self):
        self.log.info("-rpcwhitelist: a user may call the index's calls only when the list names them")
        node = self.nodes[0]
        assert_equal(rpc_status(node, ALLOWED_USER, 'getopreturninfo'), 200)
        assert_equal(rpc_status(node, ALLOWED_USER, 'listopreturns', '["desc"]'), 200)
        assert_equal(rpc_status(node, ALLOWED_USER, 'getblockcount'), 200)
        assert_equal(rpc_status(node, REFUSED_USER, 'getopreturninfo'), 403)
        assert_equal(rpc_status(node, REFUSED_USER, 'listopreturns', '["desc"]'), 403)
        assert_equal(rpc_status(node, REFUSED_USER, 'getblockcount'), 200)

    def test_paging(self):
        self.log.info("listopreturns pages in both orders give exactly the OP_RETURN outputs getblock shows")
        node = self.nodes[0]
        for i in range(12):
            self.send_message('page {}'.format(i).encode())
            if i % 4 == 3:
                self.mine()
        tip = node.getblockcount()
        expected = chain_rows(node, 0, tip)
        assert_equal(len(expected), 14)
        for order in ['asc', 'desc']:
            seen = []
            cursor = ''
            while True:
                # Through ferrite-cli, with every numeric argument: count, from_height, to_height, verbosity.
                page = node.cli.listopreturns(order, cursor, 5, 0, tip, 2)
                assert_equal(page['tip'], {'height': tip, 'hash': node.getbestblockhash()})
                seen += [(r['blockhash'], r['txid'], r['vout']) for r in page['rows']]
                for row in page['rows']:
                    assert_equal(row['script'][:2], '6a')
                    assert_equal(row['blockhash'], node.getblockhash(row['height']))
                if not page['more']:
                    break
                cursor = page['next']
            assert_equal(set(seen), expected)
            assert_equal(len(seen), len(expected))
            heights = [node.getblock(row[0])['height'] for row in seen]
            assert_equal(heights, sorted(heights, reverse=(order == 'desc')))
        self.log.info("Its errors: constant messages, and -5 for a cursor whose block left the chain")
        assert_raises_rpc_error(-8, 'order must be "asc" or "desc"', node.listopreturns, 'ascending')
        assert_raises_rpc_error(-8, 'cursor is not valid', node.listopreturns, 'asc', '<b>')
        assert_raises_rpc_error(-8, 'count must be a whole number from 1 to 1000', node.listopreturns, 'asc', '', 1001)
        assert_raises_rpc_error(-8, 'verbosity must be 0, 1 or 2', node.listopreturns, 'asc', '', 1, 0, 1, 3)
        assert_raises_rpc_error(-8, 'from_height and to_height must be whole numbers from 0 to 2147483647, and from_height must not be above to_height',
                                node.listopreturns, 'asc', '', 1, 5, 4)

    def test_block(self):
        self.log.info("getblockopreturns gives each block's OP_RETURN outputs, and a proof as gettxoutproof makes it")
        node = self.nodes[0]
        tip = node.getblockcount()
        with_rows = 0
        for height in range(tip + 1):
            blockhash = node.getblockhash(height)
            block = node.getblock(blockhash)
            # Through ferrite-cli, with its numeric argument.
            answer = node.cli.getblockopreturns(blockhash, 2)
            assert_equal([answer[k] for k in ['hash', 'height', 'time', 'confirmations', 'nTx', 'recorded', 'more']],
                         [blockhash, height, block['time'], block['confirmations'], block['nTx'], True, False])
            expected = chain_rows(node, height, height)
            assert_equal(answer['opreturns'], len(expected))
            assert_equal({(r['blockhash'], r['txid'], r['vout']) for r in answer['rows']}, expected)
            # In block order, as listopreturns returns them.
            listed = node.listopreturns('desc', '', 1000, height, height, 2)['rows'][::-1]
            assert_equal([(r['txid'], r['vout'], r['data']) for r in answer['rows']], [(r['txid'], r['vout'], r['data']) for r in listed])
            if not expected:
                assert 'proof' not in answer
                continue
            with_rows += 1
            txids = sorted({r['txid'] for r in answer['rows']})
            assert_equal(sorted(node.verifytxoutproof(answer['proof'])), txids)
            assert_equal(answer['proof'], node.gettxoutproof(txids, blockhash))
        assert with_rows >= 3, with_rows
        self.log.info("Its errors: constant messages, and -5 for a block that is unknown or not on the active chain")
        best = node.getbestblockhash()
        assert_raises_rpc_error(-8, 'blockhash must be 64 hex digits', node.getblockopreturns, '<b>' + best[3:])
        assert_raises_rpc_error(-8, 'verbosity must be 0, 1 or 2', node.getblockopreturns, best, 3)
        assert_raises_rpc_error(-5, 'Block not found', node.getblockopreturns, 'ab' * 32)
        node.invalidateblock(best)
        assert_raises_rpc_error(-5, 'Block is not in the active chain', node.getblockopreturns, best)
        node.reconsiderblock(best)
        self.wait_for_index(node, tip)

    def test_follow_cases(self):
        self.log.info("A follower holds exactly the chain's outputs: new blocks, a page boundary inside a block, a restart")
        node = self.nodes[0]
        follower = Follower(node, count=5)
        follower.run(self)
        follower.check()
        # A block with twelve rows, read five at a time: the page boundaries fall inside the block.
        for i in range(12):
            self.send_message('many {}'.format(i).encode())
        self.mine()
        page = follower.step()
        assert_equal((len(page['rows']), page['more']), (5, True))
        follower.run(self)
        follower.check()
        # A block without rows moves the cursor only.
        self.mine()
        follower.run(self)
        assert_equal(cursor_height(follower.cursor), node.getblockcount())
        follower.check()
        # A restart of the node on the same chain: the cursor stays valid.
        self.restart_node(0, [INDEX_ON])
        self.connect_nodes(0, 1)
        self.send_message(b'after the restart')
        self.mine()
        follower.run(self)
        follower.check()

        self.log.info("... a reorganisation below the cursor, and a second one, are recovered from the stored block hashes")
        fork = node.getblockcount() - 1
        self.send_message(b'replaced')
        self.mine()
        follower.run(self)
        self.disconnect_nodes(0, 1)
        node.invalidateblock(node.getblockhash(fork))
        self.send_message(b'new branch')
        self.mine_branch(3)
        self.wait_for_index(node, node.getblockcount())
        follower.run(self)
        follower.check()
        node.invalidateblock(node.getblockhash(node.getblockcount() - 1))
        self.mine_branch(3)
        self.wait_for_index(node, node.getblockcount())
        follower.run(self)
        follower.check()
        self.connect_nodes(0, 1)
        self.sync_blocks()

        self.log.info("... a follower that starts above the tip waits there, with a cursor at the tip")
        late = Follower(node, from_height=node.getblockcount() + 2)
        page = late.step()
        assert_equal((page['rows'], page['more'], cursor_height(page['next'])), ([], False, node.getblockcount()))
        early = self.send_message(b'early')
        self.mine()
        late_txid = self.send_message(b'late')
        self.mine()
        self.mine()
        late.run(self)
        late.check()
        txids = [key[1] for key in late.rows]
        assert late_txid in txids and early not in txids

    def test_reorg(self):
        self.log.info("A cursor inside, at and below a fork; invalidateblock while a client pages")
        node = self.nodes[0]
        self.disconnect_nodes(0, 1)
        for i in range(3):
            self.send_message('fork {}'.format(i).encode())
        self.mine_alone()
        fork_height = node.getblockcount()
        page = node.listopreturns('asc', node.getblockhash(fork_height - 1), 1)
        inside = page['next']
        assert cursor_height(inside) == fork_height and page['more']
        at = node.listopreturns('asc', node.getblockhash(fork_height - 1))['next']
        below = node.listopreturns('asc', '', 1000, 0, fork_height - 1)['next']
        node.invalidateblock(node.getblockhash(fork_height))
        self.mine_branch(2)
        self.wait_for_index(node, node.getblockcount())
        for cursor in [inside, at]:
            assert_raises_rpc_error(-5, 'Cursor block is not in the active chain', node.listopreturns, 'asc', cursor)
        # The same position as a cursor of order "desc" (its flags byte), and the block's hash, fail too.
        assert_raises_rpc_error(-5, 'Cursor block is not in the active chain', node.listopreturns, 'desc', inside[:2] + '01' + inside[4:])
        assert_raises_rpc_error(-5, 'Cursor block is not in the active chain', node.listopreturns, 'asc', inside[20:])
        assert_equal(cursor_height(node.listopreturns('asc', below)['next']), node.getblockcount())

        self.log.info("... and a client that pages newest first goes on below its cursor after the tip was replaced")
        page = node.listopreturns('desc', '', 2)
        node.invalidateblock(node.getbestblockhash())
        self.mine_branch(2)
        self.wait_for_index(node, node.getblockcount())
        rest = node.listopreturns('desc', page['next'], 1000)
        assert_equal(rest['tip']['hash'], node.getbestblockhash())
        for row in rest['rows']:
            assert_equal(row['blockhash'], node.getblockhash(row['height']))
            assert row['height'] <= page['rows'][-1]['height']
        self.connect_nodes(0, 1)
        self.sync_blocks()

    def mine_branch(self, count):
        """Mines on node 0 only, paying a new address, so that a block of a new branch is never the block that was
        invalidated at its height."""
        node = self.nodes[0]
        node.generatetoaddress(count, node.getnewaddress())

    def mine_alone(self):
        """Mines one block on node 0 only and waits for its index."""
        self.nodes[0].generate(1)
        self.wait_for_index(self.nodes[0], self.nodes[0].getblockcount())

    def test_node_behind(self):
        self.log.info("A node that lost its newest blocks answers a stored cursor with node_behind, then goes on")
        node = self.nodes[0]
        self.disconnect_nodes(0, 1)
        follower = Follower(node)
        follower.run(self)
        self.stop_node(0)
        saved = os.path.join(self.options.tmpdir, 'node0-saved')
        shutil.copytree(node.datadir, saved)
        self.start_node(0, [INDEX_ON])
        blocks = []
        for i in range(3):
            self.send_message('lost {}'.format(i).encode())
            node.generate(1)
            blocks.append(node.getblock(node.getbestblockhash(), 0))
        self.wait_for_index(node, node.getblockcount())
        follower.run(self)
        tip = node.getblockcount()
        self.stop_node(0)
        shutil.rmtree(node.datadir)
        shutil.move(saved, node.datadir)
        self.start_node(0, [INDEX_ON])
        assert_equal(node.getblockcount(), tip - 3)
        page = follower.call(follower.cursor)
        assert_equal(page['waiting'], {'reason': 'node_behind', 'height': tip - 2})
        assert_equal((page['rows'], page['more'], page['next']), ([], False, follower.cursor))
        for block in blocks:
            node.submitblock(block)
        self.wait_for_index(node, tip)
        follower.run(self)
        follower.check()
        self.connect_nodes(0, 1)
        self.sync_blocks()

        for option in ['-reindex-chainstate', '-reindex']:
            self.log.info("Under {} a stored cursor waits or goes on, and the follower stays complete".format(option))
            self.restart_node(0, [INDEX_ON, option])
            page = follower.call(follower.cursor)
            assert 'waiting' not in page or page['waiting']['reason'] in ('node_behind', 'pending')
            self.wait_until(lambda: node.getblockcount() == tip)
            self.wait_for_index(node, tip)
            follower.run(self)
            follower.check()
            self.connect_nodes(0, 1)
            self.sync_blocks()

    def test_follow_after_block(self):
        self.log.info("Right after each of 200 blocks with a message, a follower gets the block's rows")
        node = self.nodes[0]
        follower = Follower(node)
        follower.run(self)
        at_once = 0
        for i in range(200):
            txid = self.send_message('block {}'.format(i).encode())
            node.generate(1)
            page = follower.step()
            if any(row['txid'] == txid for row in page['rows']):
                at_once += 1
            follower.run(self, until_height=node.getblockcount())
            assert any(key[1] == txid for key in follower.rows)
        self.log.info("{} of 200 blocks' rows were in the first answer after the block".format(at_once))
        follower.check()
        self.sync_all()

    def test_follow_after_block_unseen(self):
        self.log.info("Without the list of unconfirmed outputs, no row reaches a follower with its payer pending")
        node = self.nodes[0]
        self.restart_node(0, [INDEX_ON, MEMPOOL_OFF])
        self.connect_nodes(0, 1)
        follower = Follower(node)
        follower.run(self)
        waited = 0
        for i in range(20):
            txid = self.send_message('unseen {}'.format(i).encode())
            node.generate(1)
            page = follower.step()
            if 'waiting' in page:
                waited += 1
            follower.run(self, until_height=node.getblockcount())
            assert any(key[1] == txid for key in follower.rows)
        self.log.info("{} of 20 first answers waited for the coins to be looked up".format(waited))
        follower.check()
        self.sync_all()
        self.restart_node(0, [INDEX_ON])
        self.connect_nodes(0, 1)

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
        self.log.info("... order desc reports the heights not read yet and goes on; order asc waits at the first")
        page = node.listopreturns('desc', '', 1000)
        assert_equal(page['gaps'], [{'from': 0, 'to': 49, 'reason': 'pending'}])
        assert 'next' not in page and not page['more']
        page = node.listopreturns('asc')
        assert_equal((page['rows'], page['waiting']), ([], {'reason': 'pending', 'height': 0}))
        assert 'next' not in page
        # From height 50 on everything is read: rows, and no wait.
        page = node.listopreturns('asc', '', 1000, 50)
        assert page['rows'] and 'waiting' not in page and page['gaps'] == []

        self.log.info("Without its hold it reads the rest and runs again")
        self.restart_node(0, [INDEX_ON])
        self.wait_until(lambda: node.getopreturninfo()['state'] == 'running')
        info = node.getopreturninfo()
        assert_equal(info['gaps'], [])
        assert_equal(info['synced'], True)
        assert 'backfill_height' not in info
        assert 'waiting' not in node.listopreturns('asc', '', 1000, height)

        self.log.info("With too little free disk space it writes nothing: state paused_low_disk, its tip stays, and listopreturns says the node is ahead")
        self.restart_node(0, [INDEX_ON, '{}=0'.format(TEST_FREE_SPACE_OPTION)])
        self.wait_until(lambda: node.getopreturninfo()['state'] == 'paused_low_disk')
        node.generate(1)
        self.wait_until(lambda: node.getopreturninfo()['node_tip']['height'] == height + 1)
        info = node.getopreturninfo()
        assert_equal(info['state'], 'paused_low_disk')
        assert_equal(info['synced'], False)
        assert_equal(info['tip']['height'], height)
        page = node.listopreturns('asc', '', 1000, height)
        assert_equal(page['waiting'], {'reason': 'pending', 'height': height + 1})
        assert_equal(cursor_height(page['next']), height)
        self.restart_node(0, [INDEX_ON])
        self.wait_for_index(node, height + 1)
        self.wait_until(lambda: node.getopreturninfo()['state'] == 'running')

    def test_failed(self):
        self.log.info("An index that cannot open its files has failed: getopreturninfo says why, listopreturns refuses")
        node = self.nodes[0]
        self.stop_node(0)
        index_dir = os.path.join(node.datadir, self.chain, 'indexes', 'opreturn')
        shutil.rmtree(index_dir)
        # A file where the index's directory belongs.
        with open(index_dir, 'w', encoding='utf-8') as f:
            f.write('not a directory')
        self.start_node(0, [INDEX_ON])
        self.wait_until(lambda: node.getopreturninfo()['state'] == 'failed')
        info = node.getopreturninfo()
        assert_equal((info['error'], info['synced']), ('open_failed', False))
        assert_raises_rpc_error(-1, 'The OP_RETURN index has failed, see getopreturninfo', node.listopreturns, 'asc')
        self.stop_node(0)
        os.remove(index_dir)
        self.start_node(0, [INDEX_ON])
        self.wait_for_index(node, node.getblockcount())


if __name__ == '__main__':
    OpReturnRpcTest().main()
