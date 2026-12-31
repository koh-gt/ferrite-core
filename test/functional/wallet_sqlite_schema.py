#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test that a descriptor wallet file holds the table of a wallet and nothing else.

- A wallet opens again after a restart, after it was encrypted, from a backup
  and after another program has rewritten the file without changing what is in it.
- A wallet opens again after a crash in the middle of a write.
- A file with another table, index, view or trigger, or with another main table,
  is refused with a message that names it, and stays as it was.

The node opens descriptor wallets but does not create them, so the test makes
the file of a blank one, and the node imports a key into it.
"""

import os
import shutil
import sqlite3
import struct
import subprocess
import sys
from contextlib import closing

from test_framework.descriptors import descsum_create
from test_framework.p2p import MAGIC_BYTES
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import (
    assert_equal,
    assert_raises_rpc_error,
    sha256sum_file,
)

MAIN_TABLE = "CREATE TABLE main(key BLOB PRIMARY KEY NOT NULL, value BLOB NOT NULL)"
WALLET_FLAG_BLANK_WALLET = 1 << 33
WALLET_FLAG_DESCRIPTORS = 1 << 34
KEY = "tprv8ZgxMBicQKsPeuVhWwi6wuMQGfPKi9Li5GtX35jVNknACgqe3CY4g5xgkfDDJcmtF7o1QnxWDRYw4H5P26PXq7sbcUkEqeR4fg3Kxp2tigg"


# Changes a wallet file and stops in the middle, as a node does that crashes. The small cache makes SQLite write to the
# file before the change is complete, so that the file needs its journal.
CRASH = """
import os, sqlite3, sys
db = sqlite3.connect(sys.argv[1], isolation_level=None)
db.execute("PRAGMA cache_size = 2")
db.execute("BEGIN EXCLUSIVE")
db.execute("UPDATE main SET value = zeroblob(length(value))")
db.execute("CREATE TABLE notes(note TEXT)")
db.execute("INSERT INTO notes VALUES (zeroblob(100000))")
os._exit(1)
"""


class WalletSQLiteSchemaTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1
        self.extra_args = [['-keypool=1']]

    def skip_test_if_missing_module(self):
        self.skip_if_no_wallet()
        self.skip_if_no_sqlite()

    def file_of(self, name):
        return os.path.join(self.nodes[0].datadir, self.chain, 'wallets', name, 'wallet.dat')

    def make_wallet_file(self, name):
        """Make the file of a descriptor wallet that has no keys yet."""
        os.makedirs(os.path.dirname(self.file_of(name)))
        with closing(sqlite3.connect(self.file_of(name), isolation_level=None)) as db:
            db.execute("PRAGMA application_id = %d" % struct.unpack('>i', MAGIC_BYTES[self.chain]))
            db.execute("PRAGMA user_version = 0")
            db.execute(MAIN_TABLE)
            db.execute("INSERT INTO main VALUES (?, ?)", (
                b'\x05flags', struct.pack('<Q', WALLET_FLAG_BLANK_WALLET | WALLET_FLAG_DESCRIPTORS)))

    def copy_wallet(self, name, statements=()):
        """Copy the wallet "plain", and run SQL statements on the copy."""
        os.makedirs(os.path.dirname(self.file_of(name)))
        shutil.copyfile(self.file_of('plain'), self.file_of(name))
        with closing(sqlite3.connect(self.file_of(name), isolation_level=None)) as db:
            for statement in statements:
                db.execute(statement)

    def schema_of(self, name):
        with closing(sqlite3.connect(self.file_of(name))) as db:
            return db.execute("SELECT type, name, sql FROM sqlite_master ORDER BY type, name").fetchall()

    def check_opens(self, name):
        node = self.nodes[0]
        node.loadwallet(name)
        wallet = node.get_wallet_rpc(name)
        assert_equal(wallet.getwalletinfo()['format'], 'sqlite')
        assert_equal(wallet.getaddressinfo(self.address)['ismine'], True)
        assert_equal(wallet.getaddressinfo(self.address)['labels'], ['a label'])
        wallet.setlabel(wallet.getnewaddress(), 'written')
        wallet.unloadwallet()

    def check_refused(self, name, what):
        before = sha256sum_file(self.file_of(name))
        message = 'The file holds something that is not part of a wallet: ' + what
        assert_raises_rpc_error(-4, message, self.nodes[0].loadwallet, name)
        assert_equal(sha256sum_file(self.file_of(name)), before)

    def run_test(self):
        node = self.nodes[0]
        self.make_wallet_file('plain')
        node.loadwallet('plain')
        wallet = node.get_wallet_rpc('plain')
        assert_equal(wallet.getwalletinfo()['descriptors'], True)
        for internal in [False, True]:
            assert_equal(wallet.importdescriptors([{
                'desc': descsum_create("wpkh({}/0'/{}'/*')".format(KEY, int(internal))),
                'timestamp': 'now',
                'active': True,
                'internal': internal,
            }])[0]['success'], True)
        self.address = wallet.getnewaddress('a label')
        backup = os.path.join(node.datadir, 'backup.dat')
        wallet.backupwallet(backup)
        wallet.unloadwallet()
        assert_equal(self.schema_of('plain'), [
            ('index', 'sqlite_autoindex_main_1', None),
            ('table', 'main', MAIN_TABLE),
        ])

        self.log.info("A wallet opens again")
        self.check_opens('plain')
        self.restart_node(0)
        self.check_opens('plain')

        self.log.info("A backup opens")
        os.makedirs(os.path.dirname(self.file_of('backup')))
        shutil.copyfile(backup, self.file_of('backup'))
        self.check_opens('backup')

        self.log.info("An encrypted wallet opens")
        self.copy_wallet('encrypted')
        node.loadwallet('encrypted')
        node.get_wallet_rpc('encrypted').encryptwallet('passphrase')
        node.unloadwallet('encrypted')
        node.loadwallet('encrypted')
        encrypted = node.get_wallet_rpc('encrypted')
        assert_equal(encrypted.getwalletinfo()['unlocked_until'], 0)
        encrypted.walletpassphrase('passphrase', 60)
        encrypted.walletpassphrasechange('passphrase', 'another')
        encrypted.unloadwallet()

        self.log.info("A file that another program has rewritten opens")
        self.copy_wallet('vacuumed', ["VACUUM"])
        self.check_opens('vacuumed')
        self.copy_wallet('dumped')
        with closing(sqlite3.connect(self.file_of('plain'))) as db:
            script = "\n".join(db.iterdump())
            numbers = [db.execute("PRAGMA " + name).fetchone()[0] for name in ('application_id', 'user_version')]
        os.remove(self.file_of('dumped'))
        with closing(sqlite3.connect(self.file_of('dumped'))) as db:
            db.executescript(script)
            db.execute("PRAGMA application_id = %d" % numbers[0])
            db.execute("PRAGMA user_version = %d" % numbers[1])
        self.check_opens('dumped')

        self.log.info("A wallet opens after a crash in the middle of a write")
        self.copy_wallet('crashed')
        before = sha256sum_file(self.file_of('crashed'))
        subprocess.run([sys.executable, '-c', CRASH, self.file_of('crashed')], check=False)
        assert os.path.getsize(self.file_of('crashed') + '-journal') > 0
        assert sha256sum_file(self.file_of('crashed')) != before
        self.check_opens('crashed')
        assert_equal(self.schema_of('crashed'), self.schema_of('plain'))

        self.log.info("A file with anything else in it is refused and not changed")
        self.copy_wallet('table', ["CREATE TABLE notes(note TEXT)"])
        self.check_refused('table', 'table "notes"')
        self.copy_wallet('index', ["CREATE INDEX by_value ON main(value)"])
        self.check_refused('index', 'index "by_value"')
        self.copy_wallet('view', ["CREATE VIEW keys AS SELECT key FROM main"])
        self.check_refused('view', 'view "keys"')
        self.copy_wallet('trigger', ["CREATE TRIGGER on_insert AFTER INSERT ON main BEGIN SELECT 1; END"])
        self.check_refused('trigger', 'trigger "on_insert"')
        self.copy_wallet('statistics', ["ANALYZE"])
        self.check_refused('statistics', 'table "sqlite_stat1"')

        self.log.info("A file whose main table has other columns is refused")
        self.copy_wallet('column', ["ALTER TABLE main ADD COLUMN note TEXT"])
        self.check_refused('column', 'table "main"')

        self.log.info("Only plain characters of a name from the file are shown")
        self.copy_wallet('name', ['CREATE TABLE "<b>%s</b>"(note TEXT)' % ('n' * 100)])
        self.check_refused('name', 'table "b' + 'n' * 57 + '"')

        self.log.info("The file opens once the addition is gone")
        with closing(sqlite3.connect(self.file_of('table'), isolation_level=None)) as db:
            db.execute("DROP TABLE notes")
        self.check_opens('table')

        self.log.info("A rejected WAL-mode file is left untouched (main file and -wal preserved)")
        self.copy_wallet('wal_src', ["PRAGMA journal_mode=WAL"])
        wal_src = self.file_of('wal_src')
        wal_db_path = self.file_of('wal_bad')
        wal_log_path = wal_db_path + '-wal'
        os.makedirs(os.path.dirname(wal_db_path))
        with closing(sqlite3.connect(wal_src, isolation_level=None)) as db:
            db.execute("PRAGMA wal_autocheckpoint = 0")
            db.execute("CREATE TABLE extra_tbl(x INT)")
            db.execute("INSERT INTO extra_tbl VALUES (1)")
            assert os.path.exists(wal_src + '-wal') and os.path.getsize(wal_src + '-wal') > 0
            shutil.copyfile(wal_src, wal_db_path)
            shutil.copyfile(wal_src + '-wal', wal_log_path)
        wal_before = sha256sum_file(wal_db_path)
        wal_log_before = sha256sum_file(wal_log_path)
        assert_raises_rpc_error(-4, 'The file holds something that is not part of a wallet: table "extra_tbl"', node.loadwallet, 'wal_bad')
        assert_equal(sha256sum_file(wal_db_path), wal_before)
        assert os.path.exists(wal_log_path), "-wal file must not be checkpointed or deleted on rejection"
        assert_equal(sha256sum_file(wal_log_path), wal_log_before)

        self.log.info("An existing table-less SQLite file with Ferrite application_id is refused and not overwritten")
        empty_db_path = self.file_of('empty_no_table')
        os.makedirs(os.path.dirname(empty_db_path))
        with closing(sqlite3.connect(empty_db_path, isolation_level=None)) as db:
            db.execute("PRAGMA application_id = %d" % struct.unpack('>i', MAGIC_BYTES[self.chain]))
            db.execute("PRAGMA user_version = 0")
            db.execute("CREATE TABLE tmp_drop(x INT)")
            db.execute("DROP TABLE tmp_drop")
        empty_before = sha256sum_file(empty_db_path)
        assert_raises_rpc_error(-4, 'The file does not contain a wallet table', node.loadwallet, 'empty_no_table')
        assert_equal(sha256sum_file(empty_db_path), empty_before)
        assert_equal(self.schema_of('empty_no_table'), [])

        self.log.info("A node that starts with the wallet loads it")
        self.restart_node(0, ['-wallet=plain'])
        assert 'plain' in node.listwallets()


if __name__ == '__main__':
    WalletSQLiteSchemaTest().main()
