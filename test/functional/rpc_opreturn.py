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
  whose list does not name it is refused (HTTP 403): the four calls that
  neither list names are refused to both users;
- paging: listopreturns in both orders, through ferrite-cli with every
  numeric argument, gives exactly the OP_RETURN outputs that getblock shows;
- search: searchopreturns in both orders, through ferrite-cli with every
  numeric argument and small budgets, gives exactly the OP_RETURN outputs
  that getblock shows and the filter matches, each examined once; a payer
  given as an address; its errors, an MWEB address among them;
- block: getblockopreturns, through ferrite-cli, gives each block's
  OP_RETURN outputs and the proof that gettxoutproof makes for their
  transactions, which verifytxoutproof accepts; and its errors;
- tx (near the end): gettxopreturns, through ferrite-cli, gives each confirmed transaction
  with OP_RETURN outputs as getrawtransaction shows it, its hex as
  decoderawtransaction reads it, and the coins it spends with their
  addresses; an unconfirmed one from the mempool, and the coin of its child
  without a height until a block holds it; and its errors;
- backfill_reorgs (last): node 1's index is rebuilt and held above a height,
  so that it reads older blocks only down to it; a reorganisation that forks
  below that height, and a second one that puts the old branch back, longer,
  happen while the older blocks are unread; a follower above the height, one
  that waits below it and a new one hold exactly the outputs of the active
  chain once the index has read every block; and again after a third
  reorganisation while node 1 runs without its index, whose next start cuts
  the index at the fork, so that it reads the new branch's blocks, which hold
  no OP_RETURN output, at heights that still hold the old branch's rows;
- mweb (after tx): a peg-in with an OP_RETURN output, and its block with the
  block's HogEx, through both calls: the peg-in's hex hashes to its txid, it
  has no fee, and neither the HogEx nor the coinbase, whose only OP_RETURN
  output is its witness commitment, is found; then an MWEB-to-MWEB payment
  and a peg-out in a block with a message: the block's rows are the
  message's alone, and neither MWEB transaction nor the HogEx, which holds
  the peg-out, is found;
- follow_cases: a follower that works as the help of listopreturns says
  holds exactly the outputs of the active chain after new blocks, a page
  boundary inside a block, a reorganisation below its cursor (and a second
  one), a block that leaves the chain while the follower holds a part of
  it and is back before the follower's next call, a start above the tip
  and restarts of the node;
- search_follow: a follower of searchopreturns with one filter, which works
  as one of listopreturns, holds exactly the matching outputs of the active
  chain after new blocks, page ends inside blocks and a reorganisation below
  its cursor;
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
  regtest only that hold the index there);
- unconfirmed (after failed): a poller that works as the help of
  getmempoolopreturns says, through ferrite-cli, follows a message seen
  unconfirmed and with its fee, replaced by one that pays more ("replaced"),
  mined ("confirmed", and in listopreturns with the same txid and vout under
  that block), put back by invalidateblock and confirmed again after
  reconsiderblock; with the index paused, a message whose block leaves goes
  back to "unconfirmed", and one mined in both branches of a reorganisation
  goes from one block to the other without leaving; a restart gives a new
  epoch; a fresh poller with count 1 holds the whole list after one call, a
  read from 0 at count 1 is the whole list, and after it that poller gets
  one output an answer. The list off and the index failed:
  getmempoolopreturns refuses only the first.
"""

from decimal import Decimal
import http.client
import os
import shutil
import urllib.parse

from test_framework.authproxy import JSONRPCException
from test_framework.fec_util import FIRST_MWEB_HEIGHT
from test_framework.messages import CTransaction, CTxOut, FromHex
from test_framework.script import CScript, OP_RETURN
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
# The confirmations a coinbase output needs before it can be spent.
COINBASE_MATURITY = 100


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


def rpc_error(call, *args):
    """The code and the message of the error a call gives."""
    try:
        call(*args)
    except JSONRPCException as e:
        return e.error['code'], e.error['message']
    raise AssertionError('no error')


def chain_outputs(node, first, last):
    """The OP_RETURN outputs of the active chain's blocks from `first` to `last`, as getblock shows them, each under
    (block hash, txid, vout) with its script in hex: every output whose script begins with OP_RETURN, but the
    coinbase's witness commitment (its last output that begins as one)."""
    outputs = {}
    for height in range(first, last + 1):
        block = node.getblock(node.getblockhash(height), 2)
        for position, tx in enumerate(block['tx']):
            commitments = [o['n'] for o in tx['vout'] if position == 0 and o['scriptPubKey']['hex'].startswith(COMMITMENT_START)]
            for output in tx['vout']:
                if output['scriptPubKey']['hex'].startswith('6a') and output['n'] not in commitments[-1:]:
                    outputs[(block['hash'], tx['txid'], output['n'])] = output['scriptPubKey']['hex']
    return outputs


def chain_rows(node, first, last):
    """The keys of chain_outputs."""
    return set(chain_outputs(node, first, last))


def opreturn_data(script_hex):
    """The data of an OP_RETURN script as the index defines it: the bytes of its data pushes joined (OP_0, OP_1NEGATE,
    OP_RESERVED and OP_1 to OP_16 add none), or every byte after OP_RETURN when an opcode above OP_16 appears or a push
    runs past the end."""
    script = bytes.fromhex(script_hex)
    data, i = b'', 1
    while i < len(script):
        op = script[i]
        if op > 0x60:
            return script[1:]
        if op > 0x4e:
            i += 1
            continue
        header = {0x4c: 1, 0x4d: 2, 0x4e: 4}.get(op, 0)
        start = i + 1 + header
        size = int.from_bytes(script[i + 1:start], 'little') if header else op
        if start + size > len(script):
            return script[1:]
        data += script[start:start + size]
        i = start + size
    return data


class Follower:
    """A follower as the help of listopreturns says one works: order "asc", the same from_height on every call, the
    "next" of the answer before; rows kept under (block hash, txid, vout) with that "next"; after error -5, calls with
    the block hashes of its stored rows, newest first but never that of its newest stored block, until one is
    accepted, dropping the rows above that block. It keeps the gaps it was told of."""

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
        # The newest stored block may be stored in part, since an answer can end inside a block: it is never tried.
        for height, block in sorted({(r['height'], r['blockhash']) for r in self.rows.values()}, reverse=True)[1:]:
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


class SearchFollower(Follower):
    """A follower of searchopreturns with one filter, which works as a follower of listopreturns: the same calls in
    order "asc", with the filter and small budgets, so that pages end inside blocks."""

    def __init__(self, node, search_filter, matches, from_height=0, count=1, maxscan=3):
        super().__init__(node, from_height, count)
        self.filter = search_filter
        self.matches = matches
        self.maxscan = maxscan

    def call(self, cursor):
        return self.node.searchopreturns(self.filter, 'asc', cursor, self.count, self.from_height, None, 1, self.maxscan)

    def check(self):
        """The follower holds exactly the OP_RETURN outputs of the active chain from from_height up to its cursor's
        block whose data `matches`, but those at heights it was told were gaps."""
        last = cursor_height(self.cursor)
        expected = {key for key, script in chain_outputs(self.node, self.from_height, last).items()
                    if self.matches(opreturn_data(script)) and
                    not any(gap['from'] <= self.node.getblock(key[0])['height'] <= gap['to'] for gap in self.gaps)}
        assert_equal(set(self.rows), expected)


class Poller:
    """A client of getmempoolopreturns as the help of the call says one works, the loop of a messenger's relay
    server: it keeps the epoch, "since" and one row per (txid, vout); it applies an answer's removals before its rows
    and calls again at once while "more" is true. An answer to since 0 starts its copy, whatever its epoch; only an
    answer to a since above 0 with "resync" or another epoch than the answer before makes it forget its copy and call
    with since 0. It calls through ferrite-cli with every numeric argument, `count` outputs at a time, and keeps every
    row and removal it was given, in order, the epochs it saw, the number of calls it made, and the number of rows and
    "more" of every answer it applied."""

    def __init__(self, node, count=1000):
        self.node = node
        self.count = count
        self.epoch = None
        self.since = 0
        self.copy = {}
        self.epochs = []
        self.calls = 0
        self.rows = []
        self.removed = []
        self.answers = []

    def poll(self):
        """Calls until an answer says that no change remains."""
        while True:
            answer = self.node.cli.getmempoolopreturns(self.since, self.count, 1)
            self.calls += 1
            if self.since > 0 and (answer['resync'] or answer['epoch'] != self.epoch):
                self.since, self.copy = 0, {}
                continue
            # The answer to since 0 is the whole list, whatever count says: it starts the copy, whatever its epoch.
            assert self.since > 0 or not (answer['resync'] or answer['more'])
            if self.since == 0:
                self.copy = {}
            if answer['epoch'] != self.epoch:
                self.epochs.append(answer['epoch'])
            self.epoch = answer['epoch']
            self.answers.append((len(answer['rows']), answer['more']))
            for removal in answer['removed']:
                self.removed.append(removal)
                self.copy = {key: row for key, row in self.copy.items() if key[0] != removal['txid']}
            for row in answer['rows']:
                self.rows.append(row)
                self.copy[(row['txid'], row['vout'])] = row
            assert answer['next'] >= self.since
            self.since = answer['next']
            if not answer['more']:
                return

    def holds(self, txid, state, blockhash=None):
        """Polls, then says whether the copy holds the transaction, every output of it in this state (and block)."""
        self.poll()
        rows = [row for key, row in self.copy.items() if key[0] == txid]
        return bool(rows) and all(row['state'] == state and row.get('blockhash') == blockhash for row in rows)

    def left(self, txid, reason, blockhash=None, times=1):
        """Polls, then says whether the transaction left the list this often for this reason (from this block)."""
        self.poll()
        found = [r for r in self.removed if r['txid'] == txid and r['reason'] == reason and r.get('blockhash') == blockhash]
        return len(found) >= times and not any(key[0] == txid for key in self.copy)

    def is_list(self):
        """Polls, then says whether the copy is the list as one call from 0 gives it, when that call reads the same
        state of the list (the same epoch and last change)."""
        self.poll()
        whole = self.node.getmempoolopreturns(0, 1000, 1)
        if (whole['epoch'], whole['next'], whole['more']) != (self.epoch, self.since, False):
            return False
        assert_equal(whole['removed'], [])
        return {(row['txid'], row['vout']): row for row in whole['rows']} == self.copy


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

    def send_replaceable(self, data):
        """A message as send_message makes one, but replaceable (BIP 125); its txid and its signed hex."""
        node = self.nodes[0]
        raw = node.createrawtransaction([], [{'data': data.hex()}])
        funded = node.fundrawtransaction(raw, {'replaceable': True})
        signed = node.signrawtransactionwithwallet(funded['hex'])['hex']
        return node.sendrawtransaction(signed), signed

    def replace(self, signed, data):
        """A transaction that spends the same coins as the signed message, with `data` instead and a fee higher by
        0.001, sent to node 0's mempool, where it replaces the message; its txid."""
        node = self.nodes[0]
        tx = node.decoderawtransaction(signed)
        outputs = []
        for out in tx['vout']:
            if out['scriptPubKey']['type'] == 'nulldata':
                outputs.append({'data': data.hex()})
            else:
                outputs.append({out['scriptPubKey']['addresses'][0]: out['value'] - Decimal('0.001')})
        raw = node.createrawtransaction([{'txid': i['txid'], 'vout': i['vout']} for i in tx['vin']], outputs, 0, True)
        return node.sendrawtransaction(node.signrawtransactionwithwallet(raw)['hex'])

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
        self.test_search()
        self.test_block()
        self.test_follow_cases()
        self.test_search_follow()
        self.test_reorg()
        self.test_node_behind()
        self.test_follow_after_block()
        self.test_follow_after_block_unseen()
        self.test_states()
        self.test_failed()
        self.test_unconfirmed()
        # Last: its wallet transactions would otherwise be undone by the reorganisations of the tests above.
        self.test_tx()
        self.test_mweb()
        self.test_backfill_reorgs()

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
        assert 'searchopreturns filter "order" ( "cursor" count from_height to_height verbosity maxscan )' in blockchain
        assert 'getblockopreturns "blockhash" ( verbosity )' in blockchain
        assert 'gettxopreturns "txid" ( verbosity )' in blockchain
        assert 'getmempoolopreturns ( since count verbosity )' in blockchain
        assert '== Opreturn ==' not in listing
        text = node.help('getopreturninfo')
        assert text.startswith('getopreturninfo\n\n{}\n\nReturns the state of the OP_RETURN index (-opreturnindex).\n'.format(EXPERIMENTAL))
        text = node.help('listopreturns')
        assert text.startswith('listopreturns "order" ( "cursor" count from_height to_height verbosity )\n\n{}\n\n'.format(EXPERIMENTAL))
        text = node.help('searchopreturns')
        assert text.startswith('searchopreturns filter "order" ( "cursor" count from_height to_height verbosity maxscan )\n\n{}\n\n'.format(EXPERIMENTAL))
        text = node.help('getblockopreturns')
        assert text.startswith('getblockopreturns "blockhash" ( verbosity )\n\n{}\n\n'.format(EXPERIMENTAL))
        text = node.help('gettxopreturns')
        assert text.startswith('gettxopreturns "txid" ( verbosity )\n\n{}\n\n'.format(EXPERIMENTAL))
        text = node.help('getmempoolopreturns')
        assert text.startswith('getmempoolopreturns ( since count verbosity )\n\n{}\n\n'.format(EXPERIMENTAL))
        for call in ['getopreturninfo', 'listopreturns', 'searchopreturns', 'getblockopreturns', 'gettxopreturns', 'getmempoolopreturns']:
            assert all(c == '\n' or ' ' <= c <= '~' for c in node.help(call))

    def test_named(self):
        self.log.info("Calls with named parameters work")
        node = self.nodes[0]
        assert_equal(node.cli('-named').getopreturninfo()['tip'], node.getopreturninfo()['tip'])
        named = node.cli.listopreturns(order='desc', count=1, verbosity=2)
        assert_equal(named, node.listopreturns('desc', '', 1, 0, None, 2))
        assert_equal(node.listopreturns(order='asc', from_height=111), node.listopreturns('asc', '', 100, 111))
        everything = {'min_data_size': 0}
        named = node.cli('-named').searchopreturns(filter=everything, order='desc', count=2, from_height=100, verbosity=2, maxscan=3)
        assert_equal(named, node.searchopreturns(everything, 'desc', '', 2, 100, None, 2, 3))
        assert_equal(node.searchopreturns(filter=everything, order='asc', maxscan=1)['scanned'], 1)
        blockhash = node.getblockhash(111)
        assert_equal(node.cli('-named').getblockopreturns(blockhash=blockhash, verbosity=2), node.getblockopreturns(blockhash, 2))
        txid = node.getblockopreturns(blockhash)['rows'][0]['txid']
        assert_equal(node.cli('-named').gettxopreturns(txid=txid, verbosity=2), node.gettxopreturns(txid, 2))
        assert_equal(node.cli('-named').getmempoolopreturns(since=0, count=10, verbosity=2), node.getmempoolopreturns(0, 10, 2))
        assert_equal(node.getmempoolopreturns(verbosity=0), node.getmempoolopreturns(0, 100, 0))

    def test_whitelist(self):
        self.log.info("-rpcwhitelist: a user may call the index's calls only when the list names them")
        node = self.nodes[0]
        assert_equal(rpc_status(node, ALLOWED_USER, 'getopreturninfo'), 200)
        assert_equal(rpc_status(node, ALLOWED_USER, 'listopreturns', '["desc"]'), 200)
        assert_equal(rpc_status(node, ALLOWED_USER, 'getblockcount'), 200)
        assert_equal(rpc_status(node, REFUSED_USER, 'getopreturninfo'), 403)
        assert_equal(rpc_status(node, REFUSED_USER, 'listopreturns', '["desc"]'), 403)
        assert_equal(rpc_status(node, REFUSED_USER, 'getblockcount'), 200)
        # The four calls that the lists do not name are refused to both users: a list allows only what it names.
        blockhash = node.getbestblockhash()
        txid = node.getblockopreturns(blockhash)['rows'][0]['txid']
        for user in [ALLOWED_USER, REFUSED_USER]:
            assert_equal(rpc_status(node, user, 'getblockopreturns', '["{}"]'.format(blockhash)), 403)
            assert_equal(rpc_status(node, user, 'gettxopreturns', '["{}"]'.format(txid)), 403)
            assert_equal(rpc_status(node, user, 'getmempoolopreturns'), 403)
            assert_equal(rpc_status(node, user, 'searchopreturns', '[{"text": "x"}, "desc"]'), 403)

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

    def test_search(self):
        self.log.info("searchopreturns pages in both orders give exactly the outputs getblock shows that the filter matches")
        node = self.nodes[0]
        tip = node.getblockcount()
        outputs = chain_outputs(node, 0, tip)
        cases = [
            ({'text': 'page 1'}, lambda data: b'page 1' in data),
            ({'prefix': b'page'.hex(), 'max_data_size': 6}, lambda data: data.startswith(b'page') and len(data) <= 6),
            ({'contains': b'ge 1'.hex(), 'min_data_size': 7}, lambda data: b'ge 1' in data and len(data) >= 7),
            ({'min_data_size': 0, 'not_flags': ['empty']}, lambda data: len(data) > 0),
        ]
        for search_filter, matches in cases:
            expected = {key for key, script in outputs.items() if matches(opreturn_data(script))}
            assert expected
            for order in ['asc', 'desc']:
                seen, scanned, cursor = [], 0, ''
                # Each call examines at least one output, so the search ends within as many calls as there are outputs.
                for _ in range(len(outputs) + 1):
                    # Through ferrite-cli, with every numeric argument: count, from_height, to_height, verbosity, maxscan.
                    page = node.cli.searchopreturns(search_filter, order, cursor, 2, 0, tip, 2, 5)
                    assert len(page['rows']) <= 2 and page['scanned'] <= 5
                    assert_equal(page['partial'], 0)
                    for row in page['rows']:
                        key = (row['blockhash'], row['txid'], row['vout'])
                        assert_equal((row['script'], row['data']), (outputs[key], opreturn_data(outputs[key]).hex()))
                        seen.append(key)
                    scanned += page['scanned']
                    if not page['more']:
                        break
                    # With "more", "next" is past the cursor given, also after a call that found no match.
                    assert page['next'] != cursor
                    cursor = page['next']
                else:
                    raise AssertionError('the search did not end')
                assert_equal(set(seen), expected)
                assert_equal(len(seen), len(expected))
                assert_equal(scanned, len(outputs))

        self.log.info("... a payer given as an address, and as its script")
        payer = next(r['paid_by'] for r in node.listopreturns('desc', '', 1000)['rows']
                     if r['paid_by']['type'] == 'script' and 'address' in r['paid_by'])
        everything, cursor = [], ''
        while True:
            page = node.listopreturns('asc', cursor, 1000)
            everything += page['rows']
            if not page['more']:
                break
            cursor = page['next']
        paid = {r['txid'] for r in everything if r['paid_by'].get('script') == payer['script']}
        for given in [payer['address'], payer['script']]:
            rows = node.searchopreturns({'paid_by': given}, 'asc', '', 1000, 0, None, 0, 1000000)['rows']
            assert_equal({r['txid'] for r in rows}, paid)

        self.log.info("... and its errors: constant messages, -5 for an MWEB address")
        mweb = node.getnewaddress(address_type='mweb')
        assert_raises_rpc_error(-5, 'paid_by is an MWEB address, which no transparent input spends', node.searchopreturns,
                                {'paid_by': mweb}, 'desc')
        assert_raises_rpc_error(-5, 'paid_by is not a valid address or hex script', node.searchopreturns,
                                {'paid_by': '<b>'}, 'desc')
        assert_raises_rpc_error(-8, 'filter must be an object with at least one key', node.searchopreturns, {}, 'desc')
        assert_raises_rpc_error(-8, 'filter has an unknown or repeated key', node.searchopreturns, {'regex': 'a'}, 'desc')
        assert_raises_rpc_error(-8, 'contains and prefix must be hex strings of 1 to 256 bytes, and text a string of 1 to 256 bytes',
                                node.searchopreturns, {'text': 'x' * 257}, 'desc')
        assert_raises_rpc_error(-8, 'maxscan must be a whole number from 1 to 1000000', node.cli.searchopreturns,
                                {'text': 'x'}, 'desc', '', 1, 0, tip, 1, 1000001)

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

    def test_tx(self):
        self.log.info("gettxopreturns gives each confirmed transaction with OP_RETURN outputs as getrawtransaction shows it")
        node = self.nodes[0]
        # The index was built again by the test before: wait until it has read every block.
        self.wait_until(lambda: node.getopreturninfo()['synced'])
        tip = node.getblockcount()
        txs = {}
        for blockhash, txid, vout in chain_rows(node, 0, tip):
            txs.setdefault((blockhash, txid), []).append(vout)
        for (blockhash, txid), vouts in txs.items():
            # Through ferrite-cli, with its numeric argument.
            answer = node.cli.gettxopreturns(txid, 2)
            assert_equal(node.decoderawtransaction(answer['hex'])['txid'], txid)
            if answer['coinbase']:
                assert_equal(answer['prevouts'], [{'state': 'none'}])
                continue
            raw = node.getrawtransaction(txid, True, blockhash)
            block = node.getblock(blockhash)
            assert_equal([answer[k] for k in ['txid', 'blockhash', 'height', 'confirmations', 'blocktime', 'blockindex']],
                         [txid, blockhash, block['height'], block['confirmations'], block['time'], block['tx'].index(txid)])
            assert_equal([answer[k] for k in ['version', 'locktime', 'size', 'vsize', 'weight', 'inputs', 'outputs']],
                         [raw['version'], raw['locktime'], raw['size'], raw['vsize'], raw['weight'], len(raw['vin']), len(raw['vout'])])
            assert_equal([r['vout'] for r in answer['rows']], sorted(vouts))
            assert_equal(answer['opreturns'], len(vouts))
            assert_equal(len(answer['prevouts']), len(raw['vin']))
            for prevout, vin in zip(answer['prevouts'], raw['vin']):
                assert_equal(prevout['state'], 'known')
                # The coin as the block that made it holds it, found by the height the answer gives.
                spent = node.getrawtransaction(vin['txid'], True, node.getblockhash(prevout['height']))['vout'][vin['vout']]
                assert_equal(prevout['script'], spent['scriptPubKey']['hex'])
                assert_equal(prevout['address'], spent['scriptPubKey']['addresses'][0])
                assert_equal(prevout['value'], spent['value'])
            assert_equal(answer['paid_by']['address'], answer['prevouts'][0]['address'])
        assert len(txs) >= 10, len(txs)

        self.log.info("An unconfirmed transaction comes from the mempool; one without OP_RETURN output is not found")
        txid = self.send_message(b'unconfirmed')
        answer = node.gettxopreturns(txid, 2)
        assert_equal(answer['confirmations'], 0)
        assert 'height' not in answer and 'blockhash' not in answer
        assert_equal(node.decoderawtransaction(answer['hex'])['txid'], txid)
        assert_equal(answer['rows'][0]['data'], b'unconfirmed'.hex())

        self.log.info("A coin that an unconfirmed transaction made has no height until a block holds it")
        change = [out for out in node.getrawtransaction(txid, True)['vout'] if out['scriptPubKey']['type'] != 'nulldata'][0]
        raw = node.createrawtransaction([{'txid': txid, 'vout': change['n']}],
                                        [{'data': b'child'.hex()}, {node.getnewaddress(): change['value'] - Decimal('0.001')}])
        child = node.sendrawtransaction(node.signrawtransactionwithwallet(raw)['hex'])
        coin = node.gettxopreturns(child, 2)['prevouts'][0]
        assert_equal([coin[k] for k in ['state', 'value', 'script', 'coinbase']],
                     ['known', change['value'], change['scriptPubKey']['hex'], False])
        assert 'height' not in coin, coin

        plain = node.sendtoaddress(node.getnewaddress(), 1)
        not_found = 'No such transaction with OP_RETURN outputs in the OP_RETURN index or the mempool'
        assert_equal(rpc_error(node.gettxopreturns, plain), (-5, not_found))
        self.mine_alone()
        assert_equal(node.gettxopreturns(txid)['confirmations'], 1)
        assert_equal(node.gettxopreturns(child, 2)['prevouts'][0]['height'], node.getblockcount())
        assert_equal(rpc_error(node.gettxopreturns, plain), (-5, not_found))
        assert_equal(rpc_error(node.gettxopreturns, 'x' * 64), (-8, 'txid must be 64 hex digits'))
        assert_equal(rpc_error(node.gettxopreturns, txid, -1), (-8, 'verbosity must be 0, 1 or 2'))

    def test_mweb(self):
        self.log.info("A peg-in with an OP_RETURN output and its block's HogEx go through both calls")
        node = self.nodes[0]
        # MWEB is active from FIRST_MWEB_HEIGHT on, and a block from then on cannot be mined before a peg-in.
        assert node.getblockcount() < FIRST_MWEB_HEIGHT - 1
        # A wallet with coins of its own, from coinbase outputs that the chain shows unspent: test_node_behind put the
        # node's data, its wallet among it, back to an older copy, so the first wallet can count a coin as unspent
        # that the chain has spent.
        node.createwallet(wallet_name='mweb', load_on_startup=True)
        wallet = node.get_wallet_rpc('mweb')
        coins = []
        height = node.getblockcount() - COINBASE_MATURITY
        while len(coins) < 5:
            coinbase = node.getblock(node.getblockhash(height), 2)['tx'][0]
            if node.gettxout(coinbase['txid'], 0) is not None:
                coins.append((coinbase['txid'], coinbase['vout'][0]['value']))
            height -= 1
        raw = node.createrawtransaction([{'txid': txid, 'vout': 0} for txid, _ in coins],
                                        [{wallet.getnewaddress(): value - Decimal('0.001')} for _, value in coins])
        first_wallet = node.get_wallet_rpc(self.default_wallet_name)
        node.sendrawtransaction(first_wallet.signrawtransactionwithwallet(raw)['hex'])
        node.generate(FIRST_MWEB_HEIGHT - 1 - node.getblockcount())
        wallet.sendtoaddress(wallet.getnewaddress(address_type='mweb'), 1)
        self.mine_alone()
        # The wallet pegs in canonical coins only for an amount above its MWEB coins, which hold at most the coins
        # that the peg-in above spent, a small part of its balance. Made without being sent, the peg-in gets an
        # OP_RETURN output and is signed again.
        self.restart_node(0, extra_args=[INDEX_ON, '-walletbroadcast=0'])
        wallet = node.get_wallet_rpc('mweb')
        amount = (wallet.getbalance() * 9 / 10).quantize(Decimal('0.00000001'))
        built = wallet.sendtoaddress(wallet.getnewaddress(address_type='mweb'), amount)
        tx = FromHex(CTransaction(), wallet.gettransaction(built)['hex'])
        assert tx.mweb_tx is not None and tx.vin
        tx.vout.append(CTxOut(0, CScript([OP_RETURN, b'peg-in'])))
        pegin = node.sendrawtransaction(wallet.signrawtransactionwithwallet(tx.serialize_with_mweb().hex())['hex'])
        self.mine_alone()
        self.wait_until(lambda: node.getopreturninfo()['synced'])
        blockhash = node.getbestblockhash()
        block = node.getblock(blockhash, 2)
        coinbase, hogex = block['tx'][0]['txid'], block['tx'][-1]['txid']
        assert_equal([t['txid'] for t in block['tx']], [coinbase, pegin, hogex])
        assert 'witness_mweb_pegin' in [o['scriptPubKey']['type'] for o in block['tx'][1]['vout']]

        answer = node.gettxopreturns(pegin, 2)
        assert_equal([answer[k] for k in ['blockhash', 'blockindex', 'pegin', 'hogex', 'coinbase', 'opreturns', 'more']],
                     [blockhash, 1, True, False, False, 1, False])
        # A peg-in pays part of its fee in MWEB: no fee is given.
        assert 'fee' not in answer
        assert_equal([(r['vout'], r['data']) for r in answer['rows']], [(len(tx.vout) - 1, b'peg-in'.hex())])
        assert_equal(node.decoderawtransaction(answer['hex'])['txid'], pegin)
        raw = node.getrawtransaction(pegin, True, blockhash)
        assert_equal(len(answer['prevouts']), len(raw['vin']))
        for prevout, vin in zip(answer['prevouts'], raw['vin']):
            spent = node.getrawtransaction(vin['txid'], True, node.getblockhash(prevout['height']))['vout'][vin['vout']]
            assert_equal([prevout['state'], prevout['script'], prevout['value']], ['known', spent['scriptPubKey']['hex'], spent['value']])
        assert_equal(answer['paid_by']['script'], answer['prevouts'][0]['script'])

        listed = node.getblockopreturns(blockhash, 2)
        assert_equal([listed[k] for k in ['nTx', 'recorded', 'opreturns', 'more']], [3, True, 1, False])
        assert_equal({(r['blockhash'], r['txid'], r['vout']) for r in listed['rows']}, chain_rows(node, block['height'], block['height']))
        assert_equal(node.verifytxoutproof(listed['proof']), [pegin])
        assert_equal(listed['proof'], node.gettxoutproof([pegin], blockhash))
        # The HogEx has no OP_RETURN output, and the coinbase's only one is its witness commitment: neither is found.
        assert_equal([o['scriptPubKey']['hex'][:12] for o in block['tx'][0]['vout'] if o['scriptPubKey']['type'] == 'nulldata'],
                     [COMMITMENT_START])
        not_found = 'No such transaction with OP_RETURN outputs in the OP_RETURN index or the mempool'
        for txid in [hogex, coinbase]:
            assert_equal(rpc_error(node.gettxopreturns, txid), (-5, not_found))

        self.log.info("An MWEB-to-MWEB payment and a peg-out, in a block with a message, go through both calls")
        # The node runs with -walletbroadcast=0: the wallet builds each transaction, which is sent with its MWEB part.
        def build(txid):
            built = FromHex(CTransaction(), wallet.gettransaction(txid)['hex'])
            assert built.mweb_tx is not None
            return built
        payment_id = wallet.sendtoaddress(wallet.getnewaddress(address_type='mweb'), 1)
        payment = build(payment_id)
        # MWEB to MWEB: no transparent input or output at all.
        assert_equal([payment.vin, payment.vout], [[], []])
        node.sendrawtransaction(payment.serialize_with_mweb().hex())
        # More than the wallet's transparent coins hold, to a transparent address: paid from MWEB coins, a peg-out.
        # Two wallets are loaded now, so the first is named.
        first_wallet = node.get_wallet_rpc(self.default_wallet_name)
        receiver = first_wallet.getnewaddress()
        amount = (wallet.getbalances()['mine']['trusted'] / 2).quantize(Decimal('0.00000001'))
        pegout_id = wallet.sendtoaddress(receiver, amount)
        pegout = build(pegout_id)
        assert_equal([pegout.vin, pegout.vout], [[], []])
        node.sendrawtransaction(pegout.serialize_with_mweb().hex())
        funded = first_wallet.fundrawtransaction(node.createrawtransaction([], [{'data': b'beside MWEB'.hex()}]))
        message = node.sendrawtransaction(first_wallet.signrawtransactionwithwallet(funded['hex'])['hex'])
        self.mine_alone()
        self.wait_until(lambda: node.getopreturninfo()['synced'])
        blockhash = node.getbestblockhash()
        block = node.getblock(blockhash, 2)
        coinbase, hogex = block['tx'][0]['txid'], block['tx'][-1]['txid']
        assert_equal([t['txid'] for t in block['tx']], [coinbase, message, hogex])
        # The peg-out is an output of the block's HogEx, which has no OP_RETURN output.
        hogex_outputs = block['tx'][-1]['vout']
        assert receiver in [a for o in hogex_outputs for a in o['scriptPubKey'].get('addresses', [])]
        assert 'nulldata' not in [o['scriptPubKey']['type'] for o in hogex_outputs]
        listed = node.getblockopreturns(blockhash, 2)
        assert_equal([listed[k] for k in ['nTx', 'recorded', 'opreturns', 'more']], [3, True, 1, False])
        assert_equal({(r['blockhash'], r['txid'], r['vout']) for r in listed['rows']},
                     chain_rows(node, block['height'], block['height']))
        assert_equal([r['txid'] for r in listed['rows']], [message])
        assert_equal(node.verifytxoutproof(listed['proof']), [message])
        answer = node.gettxopreturns(message, 2)
        assert_equal([answer[k] for k in ['blockhash', 'pegin', 'hogex', 'opreturns']], [blockhash, False, False, 1])
        assert_equal(node.decoderawtransaction(answer['hex'])['txid'], message)
        # Neither MWEB transaction has a transparent part, and the HogEx and the coinbase have no OP_RETURN output
        # of their own: none of them is found.
        for txid in [hogex, coinbase, payment_id, pegout_id]:
            assert_equal(rpc_error(node.gettxopreturns, txid), (-5, not_found))

    def test_backfill_reorgs(self):
        self.log.info("Followers of an index that is reading older blocks meet two reorganisations")
        node0, node1 = self.nodes
        # Node 0 runs with two wallets and -walletbroadcast=0 since test_mweb: messages are paid by the first wallet.
        wallet = node0.get_wallet_rpc(self.default_wallet_name)

        def mine_messages(count, tag):
            for i in range(count):
                raw = node0.createrawtransaction([], [{'data': '{} {}'.format(tag, i).encode().hex()}])
                funded = wallet.fundrawtransaction(raw)
                node0.sendrawtransaction(wallet.signrawtransactionwithwallet(funded['hex'])['hex'])
                node0.generate(1)
        # test_mweb mined on node 0 alone.
        self.connect_nodes(0, 1)
        mine_messages(12, 'old')
        self.sync_blocks()
        tip = node0.getblockcount()
        # Node 1's index is rebuilt and may read older blocks only down to `low`: below it, heights stay pending.
        low = tip - 6
        self.restart_node(1, [INDEX_ON, '-disablewallet', REINDEX_OPTION, '{}={}'.format(TEST_BACKFILL_LOW_OPTION, low)])
        self.connect_nodes(0, 1)
        self.wait_until(lambda: node1.getopreturninfo().get('backfill_height') == low - 1)
        above = Follower(node1, from_height=low)
        above.run(self)
        above.check()
        # A follower from below `low` waits at its first height, which the index has not read.
        fork = low - 3
        below = Follower(node1, from_height=fork - 2)
        page = below.step()
        assert_equal(page['waiting']['reason'], 'pending')

        # The first reorganisation forks below `low`, where the index has not read the blocks yet: a longer branch
        # replaces the blocks it has read.
        old_first = node0.getblockhash(fork)
        node0.invalidateblock(old_first)
        mine_messages(tip - fork + 2, 'branch')
        self.sync_blocks()
        self.wait_for_index(node1, node1.getblockcount())
        # The index recorded the new branch's blocks as they connected, from the fork up, below `low` too: what it has
        # left to read ends below the fork.
        assert_equal(node1.getopreturninfo()['backfill_height'], fork - 1)
        above.run(self)
        above.check()

        # The second puts the old branch back, longer, while the index still has not read below `low`.
        branch_first = node0.getblockhash(fork)
        node0.reconsiderblock(old_first)
        node0.invalidateblock(branch_first)
        mine_messages(3, 'old again')
        self.sync_blocks()
        assert_equal(node1.getblockhash(fork), old_first)
        self.wait_for_index(node1, node1.getblockcount())
        assert_equal(node1.getopreturninfo()['backfill_height'], fork - 1)
        above.run(self)
        above.check()

        # Let the index read the rest: every follower then holds exactly the outputs of the active chain.
        self.restart_node(1, [INDEX_ON, '-disablewallet'])
        self.connect_nodes(0, 1)
        self.wait_until(lambda: node1.getopreturninfo()['synced'])
        for follower in [above, below, Follower(node1)]:
            follower.run(self)
            follower.check()

        # A third reorganisation, while node 1 runs without its index. Its next start cuts what the index covers at
        # the fork, and the index reads the new branch's blocks as older blocks, at heights that still hold the rows
        # of the old branch's blocks, which it must replace. The new branch mines the two old blocks' messages in its
        # first block, so that its block at the old tip's height holds no OP_RETURN output: an old row left in place
        # there shows. That path runs in CI's steps "Functional tests" and "Functional tests with ferrite-qt-fext as
        # the node", whose programs keep the index off here (ferrited by default, ferrite-qt-fext with -disablewallet).
        # The step "Functional tests with the OP_RETURN index on" starts every node with the index, so there node 1
        # keeps it on through this third reorganisation, and the case passes without reaching that path.
        self.restart_node(1, ['-disablewallet'])
        self.connect_nodes(0, 1)
        old_tip = node0.getblockcount()
        assert chain_rows(node0, old_tip, old_tip)
        third_first = node0.getblockhash(old_tip - 1)
        node0.invalidateblock(third_first)
        node0.generate(3)
        assert_equal(chain_rows(node0, old_tip, old_tip), set())
        self.sync_blocks()
        self.restart_node(1, [INDEX_ON, '-disablewallet'])
        self.connect_nodes(0, 1)
        self.wait_until(lambda: node1.getopreturninfo()['synced'])
        for follower in [above, below, Follower(node1)]:
            follower.run(self)
            follower.check()
        node0.reconsiderblock(branch_first)
        node0.reconsiderblock(third_first)
        self.sync_blocks()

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

        self.log.info("... a block that leaves the chain while the follower holds a part of it, and is back before its next call")
        for i in range(12):
            self.send_message('part {}'.format(i).encode())
        self.mine()
        block = node.getbestblockhash()
        # An answer of order "asc" ends before an output whose coins are still being looked up, which the index does
        # after it has written the block: wait for that, so that the follower's next answer holds five of the block's
        # outputs and ends inside the block.
        self.wait_until(lambda: all(row['paid_by']['type'] != 'pending' for row in node.getblockopreturns(block)['rows']))
        page = follower.step()
        assert_equal((len(page['rows']), page['more'], page['rows'][-1]['blockhash']), (5, True, block))
        self.disconnect_nodes(0, 1)
        node.invalidateblock(block)
        assert_raises_rpc_error(-5, 'Cursor block is not in the active chain', follower.call, follower.cursor)
        node.reconsiderblock(block)
        self.wait_for_index(node, node.getblockcount())
        assert_equal(node.getbestblockhash(), block)
        # The follower's newest stored block is this one, which it holds in part. A call with its hash is answered now,
        # with what comes after the block: the follower never makes it, and gets all of the block again.
        assert_equal(node.listopreturns('asc', block)['rows'], [])
        follower.store(follower.recover())
        follower.run(self)
        follower.check()
        assert_equal(len([key for key in follower.rows if key[0] == block]), 12)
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

    def test_search_follow(self):
        self.log.info("A follower of one search holds exactly the matching outputs of the chain: new blocks, page ends inside blocks")
        node = self.nodes[0]
        follower = SearchFollower(node, {'prefix': b'sf:'.hex()}, lambda data: data.startswith(b'sf:'),
                                  from_height=node.getblockcount() - 10)
        follower.run(self)
        follower.check()
        for i in range(8):
            self.send_message(b'sf:%d' % i)
            self.send_message(b'other %d' % i)
            if i % 3 == 2:
                self.mine()
        self.mine()
        follower.run(self)
        follower.check()
        assert_equal(len(follower.rows), 8)

        self.log.info("... and a reorganisation below its cursor, recovered from the stored block hashes")
        fork = node.getblockcount() - 1
        self.disconnect_nodes(0, 1)
        node.invalidateblock(node.getblockhash(fork))
        self.send_message(b'sf:new branch')
        self.mine_branch(3)
        self.wait_for_index(node, node.getblockcount())
        follower.run(self)
        follower.check()
        assert_equal(len(follower.rows), 9)
        self.connect_nodes(0, 1)
        self.sync_blocks()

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
        assert_raises_rpc_error(-1, 'The list of unconfirmed OP_RETURN outputs is off', node.getmempoolopreturns)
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
        # CI checks the nodes' logs afterwards and takes a failed index for a fault, unless the log says before the
        # start that a test makes the index fail (contrib/devtools/fext-node-logs.py).
        with open(os.path.join(node.datadir, self.chain, 'debug.log'), 'a', encoding='utf-8') as f:
            f.write('fext-node-logs: the OP_RETURN index is expected to fail in the next start\n')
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
        # The list of unconfirmed outputs does not need the index: it still answers.
        assert_equal(len(node.getmempoolopreturns()['epoch']), 16)
        self.stop_node(0)
        os.remove(index_dir)
        self.start_node(0, [INDEX_ON])
        self.wait_for_index(node, node.getblockcount())


    def test_unconfirmed(self):
        self.log.info("getmempoolopreturns: a poller follows a message from the mempool into a block")
        node = self.nodes[0]
        assert_raises_rpc_error(-8, 'since must be a whole number from 0 to 9007199254740991', node.getmempoolopreturns, -1)
        assert_raises_rpc_error(-8, 'count must be a whole number from 1 to 1000', node.getmempoolopreturns, 0, 0)
        assert_raises_rpc_error(-8, 'verbosity must be 0, 1 or 2', node.getmempoolopreturns, 0, 1, 3)
        # The node replaces a transaction by one that pays more only with -mempoolreplacement=1. Node 1 would take the
        # blocks this test invalidates and give node 0 its own: a restart leaves the two unconnected.
        self.restart_node(0, [INDEX_ON, '-mempoolreplacement=1'])
        assert_equal(node.getpeerinfo(), [])
        poller = Poller(node)
        self.wait_until(poller.is_list)

        txid, signed = self.send_replaceable(b'chat 1')
        vouts = [o['n'] for o in node.decoderawtransaction(signed)['vout'] if o['scriptPubKey']['type'] == 'nulldata']
        self.wait_until(lambda: poller.holds(txid, 'unconfirmed') and 'fee' in poller.copy[(txid, vouts[0])])
        # The list publishes a transaction before its coins are looked up, and again with its fee; a poll that came
        # after the look-up sees it once, with its fee.
        seen = [row for row in poller.rows if row['txid'] == txid]
        assert_equal([row['sequence'] for row in seen], sorted({row['sequence'] for row in seen}))
        assert_equal(seen[-1]['data'], b'chat 1'.hex())
        assert_equal(seen[-1]['paid_by']['type'], 'script')
        assert_equal(node.getmempoolentry(txid)['fees']['base'], seen[-1]['fee'])
        if 'fee' not in seen[0]:
            assert_equal(seen[0]['paid_by'], {'type': 'pending'})
        self.log.info("... seen {} time(s), first {}".format(len(seen), 'without its fee' if 'fee' not in seen[0] else 'with its fee'))
        assert poller.is_list()

        self.log.info("... replaced by a transaction that pays more: it leaves as replaced, and the new one comes")
        replacement = self.replace(signed, b'chat 1, edited')
        self.wait_until(lambda: poller.left(txid, 'replaced') and poller.holds(replacement, 'unconfirmed'))
        assert_equal(poller.copy[(replacement, vouts[0])]['data'], b'chat 1, edited'.hex())
        removal = [r for r in poller.removed if r['txid'] == txid][-1]
        assert 'blockhash' not in removal

        self.log.info("... mined: it leaves as confirmed with its block, and listopreturns has it there")
        node.generate(1)
        height, blockhash = node.getblockcount(), node.getbestblockhash()
        self.wait_until(lambda: poller.left(replacement, 'confirmed', blockhash))
        listed = node.listopreturns('desc', '', 1000, height, height)['rows']
        assert_equal({(r['txid'], r['vout'], r['blockhash']) for r in listed if r['txid'] == replacement},
                     {(replacement, vout, blockhash) for vout in vouts})
        for row in poller.rows:
            if row['txid'] == replacement and row['state'] == 'confirming':
                assert_equal((row['height'], row['blockhash']), (height, blockhash))
        self.wait_until(poller.is_list)

        self.log.info("Confirmed, then its block left: back in the mempool it is added again; mined again, it confirms again")
        node.invalidateblock(blockhash)
        self.wait_until(lambda: poller.holds(replacement, 'unconfirmed'))
        node.reconsiderblock(blockhash)
        assert_equal(node.getbestblockhash(), blockhash)
        self.wait_until(lambda: poller.left(replacement, 'confirmed', blockhash, times=2))
        self.wait_until(poller.is_list)

        self.log.info("The index paused: a message stays confirming; a restart gave the list a new epoch")
        epochs = len(poller.epochs)
        self.restart_node(0, [INDEX_ON, '{}=0'.format(TEST_FREE_SPACE_OPTION)])
        self.wait_until(lambda: node.getopreturninfo()['state'] == 'paused_low_disk')
        self.wait_until(poller.is_list)
        assert_equal(len(poller.epochs), epochs + 1)
        txid = self.send_message(b'chat 2')
        self.wait_until(lambda: poller.holds(txid, 'unconfirmed'))
        base = node.getblockcount()
        node.generate(3)
        x = node.getblockhash(base + 1)
        assert txid in node.getblock(x)['tx']
        self.wait_until(lambda: poller.holds(txid, 'confirming', x))
        assert_equal({row['height'] for key, row in poller.copy.items() if key[0] == txid}, {base + 1})

        self.log.info("... its block leaves before the index wrote it: unconfirmed again, and a block without it changes nothing")
        node.invalidateblock(x)
        self.wait_until(lambda: poller.holds(txid, 'unconfirmed'))
        assert txid in node.getrawmempool()
        node.generateblock(node.getnewaddress(), [])
        node.generate(1)
        y = node.getbestblockhash()
        assert txid in node.getblock(y)['tx']
        self.wait_until(lambda: poller.holds(txid, 'confirming', y))

        self.log.info("... mined in both branches: it goes from the one block to the other without leaving the list")
        node.reconsiderblock(x)
        assert_equal(node.getblockhash(base + 1), x)
        assert_equal(node.getblockcount(), base + 3)
        self.wait_until(lambda: poller.holds(txid, 'confirming', x))
        assert not any(r['txid'] == txid for r in poller.removed)

        self.log.info("... the index back: it records the block, where listopreturns finds the message")
        self.restart_node(0, [INDEX_ON])
        self.wait_for_index(node, base + 3)
        self.wait_until(lambda: node.getopreturninfo()['synced'])
        listed = node.listopreturns('desc', '', 1000, base + 1, base + 1)['rows']
        assert txid in {r['txid'] for r in listed if r['blockhash'] == x}
        self.wait_until(poller.is_list)
        assert_equal(len(poller.epochs), epochs + 2)
        assert not any(key[0] == txid for key in poller.copy)

        self.log.info("A read from 0 is the whole list in one answer, whatever count says; after it, count cuts the answers")
        # A first message, so that the poller with count 1 stands at a change above 0 once it holds the list.
        sent = [self.send_message(b'page 0')]
        self.wait_until(lambda: poller.holds(sent[0], 'unconfirmed') and
                        all('fee' in row for key, row in poller.copy.items() if key[0] == sent[0]))
        paged = Poller(node, count=1)
        # A fresh poller holds the whole list after one call: the answer to since 0 starts its copy, whatever count and
        # its epoch.
        paged.poll()
        assert_equal(paged.calls, 1)
        self.wait_until(paged.is_list)
        assert paged.since > 0
        sent += [self.send_message('page {}'.format(i).encode()) for i in range(1, 4)]
        self.wait_until(lambda: all(poller.holds(sent_txid, 'unconfirmed') for sent_txid in sent) and
                        all('fee' in row for key, row in poller.copy.items() if key[0] in sent))
        whole = node.getmempoolopreturns(0, 1)
        assert_equal((whole['more'], whole['next'], whole['removed']), (False, poller.since, []))
        assert_equal({(row['txid'], row['vout']) for row in whole['rows']}, set(poller.copy))
        assert len(whole['rows']) >= len(sent)
        # After a since above 0, count 1 cuts: one output an answer for the three later messages.
        first = len(paged.answers)
        assert paged.is_list()
        cut = paged.answers[first:]
        assert len(cut) >= len(sent) - 1, cut
        assert all(rows == 1 for rows, _ in cut), cut
        assert all(more for _, more in cut[:-1]) and not cut[-1][1], cut
        node.generate(1)
        blockhash = node.getbestblockhash()
        self.wait_until(lambda: all(poller.left(sent_txid, 'confirmed', blockhash) for sent_txid in sent))
        self.connect_nodes(0, 1)
        self.sync_blocks()


if __name__ == '__main__':
    OpReturnRpcTest().main()
