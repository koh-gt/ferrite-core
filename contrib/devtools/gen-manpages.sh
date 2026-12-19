#!/usr/bin/env bash
# Copyright (c) 2016-2019 The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.

export LC_ALL=C
TOPDIR=${TOPDIR:-$(git rev-parse --show-toplevel)}
BUILDDIR=${BUILDDIR:-$TOPDIR}

BINDIR=${BINDIR:-$BUILDDIR/src}
MANDIR=${MANDIR:-$TOPDIR/doc/man}

BITCOIND=${BITCOIND:-$BINDIR/ferrited}
BITCOINCLI=${BITCOINCLI:-$BINDIR/ferrite-cli}
BITCOINTX=${BITCOINTX:-$BINDIR/ferrite-tx}
WALLET_TOOL=${WALLET_TOOL:-$BINDIR/ferrite-wallet}
BITCOINQT=${BITCOINQT:-$BINDIR/qt/ferrite-qt}
BITCOINQTFEXT=${BITCOINQTFEXT:-$BINDIR/qt/ferrite-qt-fext}

[ ! -x $BITCOIND ] && echo "$BITCOIND not found or not executable." && exit 1

# ferrite-qt-fext is not built with --disable-fext-gui, nor without the GUI or the wallet: its page is made only when
# the program is there.
OPTIONAL_PROGRAMS=""
[ -x "$BITCOINQTFEXT" ] && OPTIONAL_PROGRAMS="$BITCOINQTFEXT"

# The autodetected version git tag can screw up manpage output a little bit
read -r -a BTCVER <<< "$($BITCOINCLI --version | head -n1 | awk -F'[ -]' '{ print $6, $7 }')"

# Create a footer file with copyright content.
# This gets autodetected fine for bitcoind if --version-string is not set,
# but has different outcomes for bitcoin-qt and bitcoin-cli.
echo "[COPYRIGHT]" > footer.h2m
# Some lines of the version text end with a space, which the pages must not keep.
$BITCOIND --version | sed -n '1!p' | sed 's/[[:space:]]*$//' >> footer.h2m

for cmd in $BITCOIND $BITCOINCLI $BITCOINTX $WALLET_TOOL $BITCOINQT $OPTIONAL_PROGRAMS; do
  cmdname="${cmd##*/}"
  help2man -N --version-string=${BTCVER[0]} --include=footer.h2m -o ${MANDIR}/${cmdname}.1 ${cmd}
  sed -i "s/\\\-${BTCVER[1]}//g" ${MANDIR}/${cmdname}.1
done

rm -f footer.h2m
