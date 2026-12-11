#!/usr/bin/env bash
#
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
#
# Check that the OP_RETURN index adds to a node program's -help exactly its committed lines and changes nothing else.
#
#   contrib/devtools/fext-help-diff.sh <base program> <program>
#
# <base program> is ferrited or ferrite-qt built from the commit before the index (the parent of the first commit
# that adds a file under src/opreturn/), <program> the same program built from the commit to check. The check passes
# only when, apart from the first line (the version, which names the commit), the help of <program> is the help of
# <base program> with one block of lines added and none removed or changed, and that block is exactly
# contrib/devtools/fext-help-lines.txt: the four options of the index, as ferrited and ferrite-qt print them.
# (ferrite-qt-fext prints another default for -opreturnindex and another sentence for -opreturnmempool, and has no
# base program.)
#
# It is one of the proofs that the node programs stay as they were, beside test/lint/lint-fext-isolation.sh (the
# source), contrib/devtools/fext-identical-objects.sh (the objects; it keeps each build's ferrited) and
# contrib/devtools/fext-symbol-check.sh (the symbols). CI builds no base program, so it is run by hand; in CI,
# test/functional/feature_opreturn_off.py checks that ferrited's help holds the same lines once.
#
# Exit status 0 when the check passes, 1 when it fails, 2 on wrong usage.

export LC_ALL=C

TOP=$(cd "$(dirname "$0")/../.." && pwd)
LINES_FILE="${TOP}/contrib/devtools/fext-help-lines.txt"

if [ "$#" != 2 ] || [ ! -x "$1" ] || [ ! -x "$2" ]; then
    sed -n '9,24p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
fi

# The GUI programs print their help without a display with Qt's minimal platform.
export QT_QPA_PLATFORM=${QT_QPA_PLATFORM:-minimal}
WORK=$(mktemp -d) || exit 2
trap 'rm -rf "${WORK}"' EXIT
for side in base program; do
    binary=$([ "${side}" = base ] && echo "$1" || echo "$2")
    if ! "${binary}" -help > "${WORK}/${side}.raw" 2> "${WORK}/${side}.err"; then
        echo "${binary} -help failed: $(head -n 3 "${WORK}/${side}.err")"
        exit 1
    fi
    tail -n +2 "${WORK}/${side}.raw" > "${WORK}/${side}.help"
done

# One hunk that only adds lines: diff prints its header as "<line>a<first>,<last>", the added lines after "> ".
diff "${WORK}/base.help" "${WORK}/program.help" > "${WORK}/diff"
HUNKS=$(grep -c -E '^[0-9]' "${WORK}/diff")
ADDING=$(grep -c -E '^[0-9]+a[0-9]+(,[0-9]+)?$' "${WORK}/diff")
grep '^>' "${WORK}/diff" | sed -e 's/^> //' -e 's/^>$//' > "${WORK}/added"

if [ "${HUNKS}" != 1 ] || [ "${ADDING}" != 1 ]; then
    echo "The help differs from the base's in ${HUNKS} places (one block of added lines expected):"
    cat "${WORK}/diff"
    exit 1
fi
if ! cmp -s "${WORK}/added" "${LINES_FILE}"; then
    echo "The lines added to the help are not those of ${LINES_FILE}:"
    diff "${LINES_FILE}" "${WORK}/added"
    exit 1
fi
echo "$2: the help of $1 with the $(wc -l < "${LINES_FILE}") lines of $(basename "${LINES_FILE}") added, nothing else changed"
exit 0
