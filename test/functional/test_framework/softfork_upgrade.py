#!/usr/bin/env python3
# Copyright (c) 2026 The Ferrite Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""The texts of the warning at start for a data directory that a version without the rules of an active soft fork
used (src/softfork_upgrade.cpp), as feature_softfork_upgrade.py and feature_softfork_upgrade_compat.py expect them.

Both tests take the texts from here, so that a change of a text is made in one place: the compat test is skipped
where no older release is present, as in CI, and a copy of its own could go stale unseen. The unit test case texts
in src/test/softfork_upgrade_tests.cpp pins the same texts.
"""

PRUNED_SENTENCE = " This node is pruned, so -reindex will download the whole chain again."

# In debug.log only when the check at start found something.
ANY_FINDING = ["Soft fork ", "an older version was used on this data directory"]


def warning(names, pruned=False):
    """The warning the RPCs show, for the deployments named (for example "p2mr, coinbasematurity")."""
    text = ("Warning: an older version was used on this data directory after a soft fork became active ({}). The "
            "blocks it accepted were not checked against the new rules, so this node may be on a chain that other "
            "nodes reject, and blocks mined on such a chain are lost. Restart once with -reindex.").format(names)
    return text + PRUNED_SENTENCE if pruned else text


def blocks_line(name, count, lowest, highest):
    """The log line for blocks of the active chain that were connected without the rules of a deployment."""
    if count == 1:
        return ("Soft fork {}: 1 block of the active chain (height {}) was connected without its rules and has not "
                "been checked against them since. -reindex checks it again; so does -reindex-chainstate, which cannot "
                "be used on a pruned node.").format(name, lowest)
    return ("Soft fork {}: {} blocks of the active chain (heights {} to {}) were connected without its rules and have "
            "not been checked against them since. -reindex checks them again; so does -reindex-chainstate, which "
            "cannot be used on a pruned node.").format(name, count, lowest, highest)


def headers_line(name, count, lowest_hash, height):
    """The log line for stored block headers that break the rules of a deployment."""
    if count == 1:
        return ("Soft fork {}: 1 stored block header breaks its rules ({} at height {}). Only -reindex removes it: "
                "-reindex-chainstate does not check block headers.").format(name, lowest_hash, height)
    return ("Soft fork {}: {} stored block headers break its rules (the lowest is {} at height {}). Only -reindex "
            "removes them: -reindex-chainstate does not check block headers.").format(name, count, lowest_hash, height)
