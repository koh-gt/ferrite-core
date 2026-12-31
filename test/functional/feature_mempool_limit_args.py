#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test -maxmempool startup range bounds (separated so mempool_limit.py runs under GUI CI)."""

import struct
import sys

from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import assert_equal


def is_32bit_binary(path):
    """Inspect ferrited binary header (ELF/PE/Mach-O) rather than Python's sys.maxsize."""
    try:
        with open(path, 'rb') as f:
            hdr = f.read(64)
            if hdr[:4] == b'\x7fELF' and len(hdr) >= 5:
                return hdr[4] == 1  # ELFCLASS32 = 1, ELFCLASS64 = 2
            if hdr[:2] == b'MZ' and len(hdr) >= 64:
                pe_off = struct.unpack_from('<I', hdr, 60)[0]
                f.seek(pe_off)
                pe = f.read(26)
                if pe[:4] == b'PE\x00\x00' and len(pe) >= 26:
                    opt_magic = struct.unpack_from('<H', pe, 24)[0]
                    return opt_magic == 0x10b  # PE32 (0x20b is PE32+)
            if hdr[:4] in (b'\xfe\xed\xfa\xce', b'\xce\xfa\xed\xfe'):
                return True  # Mach-O 32-bit
            if hdr[:4] in (b'\xfe\xed\xfa\xcf', b'\xcf\xfa\xed\xfe'):
                return False  # Mach-O 64-bit
    except OSError:
        pass
    return sys.maxsize < 2**32


class MempoolLimitArgsTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1

    def run_test(self):
        # A 32-bit node allows 500 MB, a 64-bit node allows 1000000 MB
        limit = 500 if is_32bit_binary(self.nodes[0].binary) else 1000000
        too_high = "Error: -maxmempool is set to {} MB but can't be over {} MB"
        self.stop_node(0)
        for value in [limit + 1, 300000000, 9223372036855, 2**63 - 1]:
            self.nodes[0].assert_start_raises_init_error(
                ['-maxmempool={}'.format(value)], too_high.format(value, limit))
        for value in [4, -1, -9223372036855, -2**63]:
            self.nodes[0].assert_start_raises_init_error(
                ['-maxmempool={}'.format(value)], 'Error: -maxmempool must be at least 5 MB')
        self.start_node(0, ['-maxmempool={}'.format(limit)])
        assert_equal(self.nodes[0].getmempoolinfo()['maxmempool'], limit * 1000000)


if __name__ == '__main__':
    MempoolLimitArgsTest().main()
