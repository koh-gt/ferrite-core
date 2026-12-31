### This is a major release of Ferrite Core after v3.3.0: soft forks, new features, security and stability fixes.
v4.0.0 is the release that follows v3.3.0; v3.3.0 and its pre-release v3.3.0r1 do not contain its fixes. Every node
should upgrade: wallets, miners, pools and exchanges included.
* **Three soft forks, switched on by miners.** From block 1,250,000, blocks signal for `coinbasematurity`: a coinbase
  output created under its rule can be spent only 100 blocks after its block, instead of 10. From the same block they
  signal for `timewarp`, a rule that tightens the block timestamps the difficulty calculation uses. From block
  1,300,000, blocks signal for `p2mr`, the rules of P2MR outputs. A soft fork locks in when 39 of the 40 blocks of a
  window signal, and its rules apply two weeks later: from block 1,270,200 for the first two and from block 1,320,200
  for `p2mr`, at the earliest.
* **P2MR outputs (BIP 360)**, with addresses that start with `fec1z`. A P2MR output holds only a hash of its scripts,
  so no public key is on the chain while it is unspent: someone who could one day derive a private key from a public
  key, as a large quantum computer might, has nothing to work on until the output is spent, provided its keys are
  published nowhere else. This is a first step. It does not protect a spend while it waits for confirmation, v4.0.0
  contains no post-quantum signature scheme, and it moves no coins, so the coins in your wallet are exactly as exposed
  as before. Until `p2mr` is active anyone can spend a P2MR output: do not pay to a `fec1z` address before then. The
  wallet gives out P2MR addresses of its own once `p2mr` has been active for 10 blocks, and none before.
* **The OP_RETURN index**: an index of every OP_RETURN output of the chain, for block explorers, messengers and
  indexers of tokens, read through six new RPC calls (`getopreturninfo`, `listopreturns`, `searchopreturns`,
  `getblockopreturns`, `gettxopreturns` and `getmempoolopreturns`), experimental in this release. ferrited and
  ferrite-qt keep it only with `-opreturnindex`.
* **ferrite-qt-fext**, a second wallet program: ferrite-qt with a FEXT tab that shows the messages written into the
  chain, read from the OP_RETURN index, which it keeps by default, and sends messages.
* **Security and stability fixes** in the network code, the handling of MWEB blocks and addresses, signing, PSBTs and
  the wallet. They take effect as soon as a node runs v4.0.0.

**Who must upgrade by when.** Every node now, for the fixes. Miners and pools before block 1,250,000, so that their
blocks signal and their pay-outs wait for the new coinbase maturity. Exchanges and services before block 1,250,000,
for the nodes that check deposits. The expected dates of these blocks are under "Soft forks".

## v4.0.0 wallets
| <img alt=download-logo-1 src=https://github.com/koh-gt/ferrite-core/assets/101822992/ce12f90e-286d-4229-b5db-db4c462e6256 height=32> <br> `-        Windows        -` | SHA256 Hash |
|-|-|
| [<img alt="Download the Windows installer for both wallets" src=https://github.com/koh-gt/ferrite-core/assets/101822992/70ae208a-caaa-40ff-856c-42e87745e8c3 height=32>](https://github.com/koh-gt/ferrite-core/releases/download/v4.0.0/ferrite-4.0.0-win64-setup.exe) | `<SHA256>` <br> **Installer · Standard and FEXT wallets** _ferrite-4.0.0-win64-setup.exe_ |
| [<img alt="Download the standard Windows wallet update" src=https://github.com/koh-gt/ferrite-core/assets/101822992/70ae208a-caaa-40ff-856c-42e87745e8c3 height=32>](https://github.com/koh-gt/ferrite-core/releases/download/v4.0.0/ferrite-qt.exe) |  `<SHA256>` <br> **Standard wallet update** _ferrite-qt.exe_ |
| [<img alt=download-3 src=https://github.com/koh-gt/ferrite-core/assets/101822992/70ae208a-caaa-40ff-856c-42e87745e8c3 height=32>](https://github.com/koh-gt/ferrite-core/releases/download/v4.0.0/ferrite-win-4.0.0.zip) | `<SHA256>` <br> **Server** |

| <img alt=download-logo-1 src=https://github.com/koh-gt/ferrite-core/assets/101822992/1c13b30a-95de-43bc-82c7-864a86e4658c height=32> <br> `-         Linux         -` | SHA256 Hash |
|-|-|
|  [<img alt="Download the standard Linux wallet" src=https://github.com/koh-gt/ferrite-core/assets/101822992/70ae208a-caaa-40ff-856c-42e87745e8c3 height=32>](https://github.com/koh-gt/ferrite-core/releases/download/v4.0.0/ferrite-qt)           | `<SHA256>` <br> **Standard wallet** _ferrite-qt_   |
|  [<img alt="Download the Linux wallet with the FEXT tab" src=https://github.com/koh-gt/ferrite-core/assets/101822992/70ae208a-caaa-40ff-856c-42e87745e8c3 height=32>](https://github.com/koh-gt/ferrite-core/releases/download/v4.0.0/ferrite-qt-fext)           | `<SHA256>` <br> **Wallet with the FEXT tab** _ferrite-qt-fext_   |
|  [<img alt=download-1 src=https://github.com/koh-gt/ferrite-core/assets/101822992/70ae208a-caaa-40ff-856c-42e87745e8c3 height=32>](https://github.com/koh-gt/ferrite-core/releases/download/v4.0.0/ferrite-unix-4.0.0.zip)               | `<SHA256>` <br> **Server**  |

## v3.1.3 wallets
| <img alt=download-logo-1 src=https://github.com/koh-gt/ferrite-core/assets/101822992/c07963c6-718e-4ee3-a9d5-a9a96010f99a height=32> <br> `-         MacOS         -` | SHA256 Hash |
|-|-|
|  [<img alt=download-1 src=https://github.com/koh-gt/ferrite-core/assets/101822992/70ae208a-caaa-40ff-856c-42e87745e8c3 height=32>](https://github.com/koh-gt/ferrite-core/releases/download/v3.1.3/Ferrite-Qt.dmg)               | `e076cfd1515066708fc2b9417d13311ea1cbcf16102962b6b8bf9dfadcda6003` <br> **Wallet (v3.1.3)** _Ferrite-Qt.dmg_      |
|  [<img alt=download-1 src=https://github.com/koh-gt/ferrite-core/assets/101822992/70ae208a-caaa-40ff-856c-42e87745e8c3 height=32>](https://github.com/koh-gt/ferrite-core/releases/download/v3.1.3/Ferrite-Mac.7z)               | `335a9d3f41682f67ac2ac82f5832b4ea26ad0e8c215eb10db3b9f1f66cb918d6` <br> **Server (v3.1.3)**  |

The macOS downloads are still v3.1.3. They lack the security updates of v3.2.0, v3.3.0 and v4.0.0 and do not signal for
the MWEB soft fork or for the soft forks of v4.0.0.

## Changes in v4.0.0
v4.0.0 is v3.3.0 with the changes below. What the v3.3.0 release notes describe still applies unless a change below
says otherwise, the MWEB soft fork included; they are in `doc/ferrite-release-notes/release-notes-3.3.0.md`. The
consensus rules are those of v3.3.0 until one of the soft forks below becomes active; the new checkpoints are described
under Checkpoints.

### How to upgrade
Shut down the version you are running and wait until it has stopped completely. Then replace its programs with those of
v4.0.0 and start again. v4.0.0 uses the data directory, the wallets and the `ferrite.conf` of v3.3.0 as they are and
needs no `-reindex`. There are two exceptions: a node that holds an MWEB block it cannot read back (see the note under
Security Updates), and a data directory on which an earlier version ran after one of the soft forks of v4.0.0 had
become active (see "Upgrading after a soft fork has become active"). Your `ferrite.conf` is not changed: "New
ferrite.conf in new data directories" below lists the lines worth removing from a file that an earlier version wrote.
If you upgrade from v3.2.x or older, the v3.3.0 release notes apply as well.

Keep a backup of every wallet, made with `backupwallet` or copied while the program is stopped. If a wallet has a
passphrase, make a new backup after its first start with v4.0.0 (see "Encrypted wallets" under Security Updates). If
somebody else may have a copy of a wallet file, treat its keys as known to them, even if the wallet has a passphrase:
create a new wallet and send all coins to it.

To restore a backup, stop the program, move the wallet file and the folder `database` beside it to another place, and
copy the backup to where the wallet file was. Log files that are left in that folder belong to the old file: the
program would apply them to the backup, which can damage it. Earlier versions do the same. Keep the backup itself.

Most wallets without MWEB coins need nothing more. If a wallet has received MWEB payments, run `rescanblockchain` once
with v4.0.0: it corrects a payment that an earlier version showed as confirmed by mistake or counted twice, and a
wallet that an earlier version restored from its seed or that shares its seed with another wallet (on a pruned node,
see "MWEB payments in the wallet" under Security Updates). Do the same if `listreceivedbyaddress` or the transaction
list of ferrite-qt shows a payment to a transparent address twice. A service that credited deposits to MWEB addresses
should look at the `confirmations` of each of them again after the rescan, and one that credited deposits by the
totals of `listreceivedbyaddress` or `listreceivedbylabel` should compare these totals with the ones from before the
rescan. A transaction that an earlier version made but never sent can be abandoned with `abandontransaction`; the end
of "Wallet and raw transactions" says which transactions these are. Two rarer cases have instructions of their own: a
wallet with MWEB keys in which an earlier version called `sethdseed` with `newkeypool` false (see Security Updates),
and coins that were sent to a P2SH address which `decodescript` returned for a Taproot, P2MR or MWEB script (see
`decodescript` under "Other RPC changes"). The Overview tab of ferrite-qt no longer shows watch-only balances in a
second column unless you tick a new option (see "Watch-only balances on the Overview tab"). The OP_RETURN index, when
it is switched on, keeps its files in `indexes/opreturn` in the data directory (see "The OP_RETURN index").
> Downgrading: v3.3.0 reads what v4.0.0 writes (block files, chain state, wallets, `peers.dat` and a `ferrite.conf`
written by v4.0.0), so going back to v3.3.0 needs no `-reindex`. v3.3.0 then has the problems listed under Security
Updates again, and it does not check the rules of the soft forks of v4.0.0: if one of them was active while v3.3.0
ran, v4.0.0 can show the warning described under "Upgrading after a soft fork has become active" when it is started
on that data directory again. Under v3.3.0 a wallet can again show a spent MWEB coin as unspent, or hide an unspent one;
see "A wallet restored from its seed" and "An MWEB coin hidden after a reorganisation". Going back to a version older
than v3.3.0 needs `-reindex`, because of the block undo files, as the v3.3.0 release notes describe.

If an encrypted wallet got a new seed with `sethdseed` and v4.0.0 has loaded it since, v3.3.0 can no longer spend the
MWEB coins of the earlier seed: it stops when it tries. v4.0.0 can spend them. If you use an encrypted wallet with
v3.3.0 again, and a wallet without a passphrase is loaded too, private keys of that wallet can get into the file of the
encrypted one (see "Encrypted wallets" under Security Updates). v4.0.0 does not notice that later.

### Soft forks
v4.0.0 contains three soft forks. Miners switch each of them on by signalling with a version bit, as for the
`mwebkernel` soft fork of v3.3.0. Until a soft fork is active, none of its rules apply. Once it is active, its rules
only refuse what was valid before.

| Soft fork | What it does | Version bit | Signalling from block (mainnet) | First block under the rules, at the earliest |
|-|-|-|-|-|
| `coinbasematurity` | a coinbase output created under the rule can be spent only 100 blocks after its block, instead of 10 | 7 | 1,250,000 | 1,270,200 |
| `p2mr` | Pay to Merkle Root outputs (BIP 360): witness version 2 outputs that commit to a tree of scripts and have no key path | 6 | 1,300,000 | 1,320,200 |
| `timewarp` | a block's time must not be earlier than the time of the block 23 below it | 8 | 1,250,000 | 1,270,200 |

At the block spacing observed when this release was made (about 65 seconds, with block 1,149,000 on 25 December
2026), block 1,250,000 is expected around 11 March 2027, block 1,270,200 around 26 March 2027, block 1,300,000 around
18 April 2027 and block 1,320,200 around 3 May 2027.

How activation works on mainnet:
* Blocks signal in windows of 40 blocks. A window in which 39 or more blocks set the bit locks the soft fork in; a
  window with two or more blocks that do not set it does not.
* A soft fork that is locked in stays locked in for 504 windows (20,160 blocks, two weeks of 60-second blocks)
  before its rules apply, so that nodes and miners have time to upgrade between lock-in and the first block under
  the new rules. If all 40 blocks from block 1,250,000 to 1,250,039 signal for `coinbasematurity`, it is locked in
  from block 1,250,040 and its rule applies from block 1,270,200; the same for `p2mr` gives block 1,320,200.
* Signalling has no deadline in practice: without signalling, a soft fork would lock in only at its timeout height,
  about two centuries away, as for the earlier soft forks.
* `getblockchaininfo` lists `coinbasematurity`, `timewarp` and `p2mr` under `softforks`. While a soft fork is locked
  in, it shows `activation_height`, the height of the first block under its rules.

What lock-in tells you, and what it does not:
* Lock-in means that one window of 40 blocks signalled. It does not mean that most miners have upgraded. Blocks are
  found at random, so a window can reach 39 of 40 while a sizeable share of the hash rate does not signal: with 90%
  of blocks signalling about one window in twelve locks in (some hours), with 80% about one in 700 (about 19 days
  on average), with 75% about one in 7,000 (about six months on average). It does not take a majority either: a
  single miner or pool with about a quarter of the hash rate can bring such a window about by itself within days,
  also while nobody else signals. So do not read the threshold as "the soft fork waits until nearly all miners are
  ready".
* Later blocks cannot cancel a lock-in. From the block that completes the window, the rule applies 20,160 blocks later
  whether or not the rest of the network has upgraded by then. Only a reorganisation that replaces blocks of that
  window can undo the lock-in or move it to a later window: look at `activation_height` again after one. Treat
  `locked_in` as a deadline of about two weeks for every miner, pool and service that has not upgraded, and watch for
  it (see "Monitoring" below). The time is counted in blocks, so it can be shorter.
* If part of the hash rate still runs an older version when `coinbasematurity` applies, the chain can split at the
  first block in which an older node spends a new coinbase too early (see "What not upgrading costs" below), and once
  `timewarp` applies, at the first block of an older node whose time the rule refuses (see "Block times" below).
  Upgraded nodes then stay on the chain that keeps the rule, also while the other chain has more work. They also
  disconnect a peer that builds on a block which breaks the maturity rule, and, later, a peer that keeps announcing
  blocks built on a block refused for its time. As a rule they show no warning about the other chain. Older nodes
  follow the chain with more work.
  The two chains differ for a few blocks if the large majority of the hash rate has upgraded, and for as long as it
  has not otherwise.

v4.0.0 keeps signalling for the `mwebkernel` soft fork of v3.3.0 (bit 5, from block 1,250,000, one locked-in
window), unchanged.

#### Miners and pools
The coinbase maturity rule is the one most likely to cost a pool that has not upgraded its blocks. Check these
points before block 1,250,000:
* **Upgrade before block 1,250,000.** From that block templates signal for `coinbasematurity` and `timewarp`, next to
  `mwebkernel`.
* **Take `version` from `getblocktemplate`.** From block 1,250,000 templates set bits 7 and 8, from block 1,300,000
  also bit 6, while the soft fork is started or locked in, also for clients that do not name the new rules; the names
  are listed under `vbavailable` meanwhile and under `rules` once active. A pool that sets its own block version does
  not signal, and a window locks in only if at most one of its 40 blocks does not signal. Bits 5 to 8 lie outside bits
  13 to 28, which BIP 320 leaves to version rolling, so mining hardware that rolls the version does not touch them.
* **Pay-outs from coinbase rewards wait for 100 blocks.** Once `coinbasematurity` is active, a coinbase output
  created at or above the activation height can be spent only in a block at least 100 blocks after its own; the
  wallet counts it as mature at 101 confirmations. Coinbase outputs created below the activation height keep the
  maturity of 10, also when they are spent later. An earlier spend is refused with
  `bad-txns-premature-spend-of-coinbase`. Pay-out software that takes maturity from a v4.0.0 node (`listunspent`, or
  the `category` of `listtransactions` and `gettransaction` turning from `immature` to `generate`) needs no change.
  Software with its own confirmation count must wait until a coinbase created at or above the activation height has
  100 confirmations; the wallet waits for 101.
* **What not upgrading costs.** A pool on an older version does not signal, which delays lock-in for everyone. Once the
  maturity rule applies, the wallet of an older version still counts a new coinbase as spendable at 11 confirmations.
  When the pool pays from it, with an ordinary payment, upgraded nodes refuse that payment and every block of the pool
  that contains it. The payment stays in the old node's mempool and goes into each of its next block templates, so the
  pool loses every block it finds until the coinbase is 100 blocks deep, and upgraded nodes disconnect it when it builds
  on such a block. More generally, a miner that has not upgraded accepts and mines payments that spend new coinbases too
  early, its own or ones relayed by other nodes that have not upgraded, and upgraded nodes refuse every block that holds
  one. An older node also neither relays nor mines spends of P2MR outputs, so it collects none of their fees, and it
  can check none of the new rules.
* **Warnings of older versions.** An older node logs `Warning: unknown new rules activated (versionbit 7)` (bit 8 for
  `timewarp`, bit 6 for `p2mr`) from the block that completes the window that locks the soft fork in, and shows the
  warning in the `warnings` field of `getblockchaininfo` and `getnetworkinfo` and in ferrite-qt one window (40 blocks)
  later. The field holds one text: once several of these bits count as active there, it names only the highest.
  debug.log names a bit only in the lines of the 40 blocks from the one that completes the window that locks it in,
  and not during the initial block download.
  Older versions do not know about the 504 locked-in windows: the warning appears about two weeks before the rule
  applies, while v4.0.0 shows the soft fork as `locked_in` with its `activation_height`. Upgrade when you see it.
* **Monitoring.** `ferrite-cli getblockchaininfo` shows, under `softforks`, `coinbasematurity`, `timewarp` and `p2mr`
  with the status `defined`, then `started` with `statistics` (the number of signalling blocks of the current window
  in `count`, and `possible`), then `locked_in` with `activation_height`, then `active` with `height`.
* **Block times.** Once `timewarp` is active, `curtime` of `getblocktemplate` already follows its rule, and `mintime`
  is the earliest time a block may have. Use `curtime`, or the later of `mintime` and your clock: software that sets
  the block time itself must not go below `mintime`, also when `mintime` is ahead of its clock, as it is when the
  block 23 below the next block has a time ahead of that clock; `curtime` can then be up to two hours ahead. An older
  node does not know the rule, so upgraded nodes refuse a block that it builds with a time earlier than that of the
  block 23 below it. The older node keeps such a block as its tip and reports no error: the block is lost once the
  other nodes have built on another one.

#### Exchanges and services
* Do not pay to, and do not accept deposits to, `fec1z` addresses (witness version 2) before `p2mr` is active
  (`"active": true` under `softforks`, `p2mr` of `getblockchaininfo`): anyone can spend such outputs until then. The
  wallet of v4.0.0 refuses to pay to them; wallets of earlier versions and other software pay to them without a
  warning. After activation, too, only a `fec1z` address with a program of 32 bytes (63 characters on the main
  network) is a P2MR output; one with a program of another length stays spendable by anyone.
* Once `p2mr` is active, a P2MR output can be spent only by a valid P2MR spend, which runs the leaf script it reveals,
  also when the tree has a single leaf: such a tree is as safe as its leaf. Only leaves of version 0xc0 are run: a leaf
  of another version, or one with an `OP_SUCCESSx` opcode, lets anyone who knows it spend the output, so do not use one.
  Use a new P2MR address for every payment you receive (see "P2MR outputs"). The wallet gives out such addresses, with
  one key each, once `p2mr` has been active for 10 blocks (see "P2MR addresses of the wallet"). `doc/p2mr.md` explains
  how to build and spend other P2MR outputs and what they do and do not protect.
* If your service credits or forwards coinbase outputs, for example pay-outs made straight from coinbases: once
  `coinbasematurity` is active, a coinbase created under the rule cannot be spent before it is 100 blocks deep, and
  a payment that spends it earlier is refused.
* Upgrade the nodes that check deposits before block 1,250,000. An older node cannot check the new rules and can
  follow a chain that upgraded nodes refuse: for a few blocks if the large majority of the hash rate has upgraded,
  for longer if it has not (see "What lock-in tells you" above). A payment confirmed only on such a chain is lost
  when the chain is given up.

#### Wallet users
* Until `p2mr` has been active for 10 blocks, the wallet refuses to pay to a `fec1z` address (witness version 2), to use
  one as the change address, or to peg out to one from MWEB, with the message "Witness version 2 outputs can be spent by
  anyone until the p2mr soft fork is active. The wallet pays to them once it has been active for 10 blocks". The send
  dialog of ferrite-qt shows it. After the wait, the wallet accepts only `fec1z` addresses with a 32-byte P2MR
  program for payments, change and MWEB peg-outs. Other program lengths remain unprotected.
* The wallet gives out P2MR addresses of its own from the same block on, without a restart. Until then the Receive tab
  shows "P2MR (fec1z) - pending activation", which cannot be chosen, and from which block it can be available at the
  earliest (see "P2MR addresses of the wallet").
* Once `coinbasematurity` is active, coinbase rewards created under the rule show as immature until they have 101
  confirmations (11 before), in the balances, the transaction list, `listunspent` and coin selection.
* Nothing else changes for wallets. Native SegWit (`fec1q`) stays the default address type, and the coins in your
  wallet are exactly as exposed as they were. This release does not make them safe against computers that could derive
  a private key from a public key.

#### Node operators
* Upgrade before block 1,250,000. A node that is upgraded before a soft fork becomes active needs nothing else for
  it.
* Older versions keep following the chain, but they do not check the new rules. They show the warning described
  under "Miners and pools".
* A node that is upgraded after a soft fork has become active: see the next section.
* A node in prune mode (`-prune` other than 0) now refuses to start with `-reindex-chainstate`, with "Error: Prune mode
  is incompatible with -reindex-chainstate. Use full -reindex instead." (Bitcoin Core #24626). Before, that option
  wiped the chain state of a pruned node, and the node never finished starting. Such a node uses `-reindex`.

#### Upgrading after a soft fork has become active
Ferrite Core 4.0.0 checks every block it connects against the rules of `p2mr` and `coinbasematurity`, and every
block header against the rule of `timewarp` when it first receives the header. It does not go back over blocks
that an earlier version connected, or over headers that an earlier version stored. If an earlier version was
still running on your data directory after `p2mr` or `coinbasematurity` became active, the blocks it connected
from then on were never checked against these rules. For `timewarp`, Ferrite Core 4.0.0 tests the stored headers
of every branch, from the start height of the soft fork on, against the rule at each start. If it finds blocks that
were never checked, or a header that breaks the block time rule, it says:

    Warning: an older version was used on this data directory after a soft fork became active (p2mr).
    The blocks it accepted were not checked against the new rules, so this node may be on a chain that
    other nodes reject, and blocks mined on such a chain are lost. Restart once with -reindex.

The warning is written to debug.log, appears in the "warnings" field of getnetworkinfo, getblockchaininfo
and getmininginfo, and is shown in the alert label at the top of the Overview page of ferrite-qt and in its
node window; while no wallet is loaded, the main window of ferrite-qt has no Overview page and shows nothing.
The "warnings" field shows one warning at a time: while this warning stands, it is the one shown, unless a
warning about a fork of the chain is set. debug.log also names the heights of the blocks concerned and, for
`timewarp`, the lowest header that breaks the rule.

What to do: restart once with -reindex:

    ferrited -reindex        (or: ferrite-qt -reindex)

-reindex rebuilds the block index and the chain state from the block files on disk and checks every block
again. It takes about as long as a first synchronisation without the download. Wallets and settings are
not changed; until it has finished, balances and confirmations reflect only the part of the chain
processed so far. On a pruned node -reindex deletes the block files and downloads the whole chain again.
A -reindex that is stopped continues at the next start; after a crash or a power loss it may have to be
started again. For p2mr and coinbasematurity -reindex-chainstate is enough as well and is faster, but a pruned
node must use -reindex: a node in prune mode refuses to start with -reindex-chainstate. For timewarp only
-reindex helps, because -reindex-chainstate does not check block headers.

If Ferrite Core 4.0.0 shows no such warning, there is nothing to do. A node that was upgraded before the
soft fork became active never shows it.

What the warning does not do:
- It does not check the blocks again and it does not change the chain. Until you restart with `-reindex`, or a
  chain that keeps the new rules has more work, the node keeps the chain it has. If the warning names `timewarp`,
  the node can also still connect the block of a header that an earlier version stored, and follow a chain that
  builds on it: a header that the node already has is not tested again when its block arrives.
- For `p2mr` and `coinbasematurity` it does not say that a block is invalid. It says that some blocks were never
  checked against the new rules by this node. Usually they are all valid, and `-reindex` ends on the same chain. If
  it names `timewarp`, a stored header does break the rule, and `-reindex` removes it.
- It does not stop the node, the wallet or mining. A miner should not mine on a node that shows it.
- It is worked out when the node starts. It does not go away while the node runs, and it comes back at every
  start until the blocks have been checked, or for `timewarp` until `-reindex` has removed the header.
- It covers the three soft forks that are new in 4.0.0. It does not cover the
  `mwebkernel` soft fork of 3.3.0: a data directory that a version older than 3.3.0 used after that soft fork
  became active gets no warning.
- If an older version is started on the data directory again later, the blocks it connects are not checked
  either, and 4.0.0 warns again.

#### P2MR outputs (BIP 360)
`p2mr` implements
[BIP 360](https://github.com/bitcoin/bips/blob/0920e60638546bbb982dd5f2b7ad21a9f4617ea6/bip-0360.mediawiki),
version 0.13.0. A P2MR output is a native SegWit output of witness version 2 whose 32-byte program is the Merkle root
of a tree of scripts, built as in Taproot but with no key path: every spend reveals one leaf script and its Merkle
path, and the leaf script is run. The leaves are tapscript (leaf version 0xc0), unchanged from Taproot; as in Taproot,
a leaf of another version is not run, and the spend succeeds. Addresses
start with `fec1z` (testnet `tfec1z`, regtest `rfec1z`), and RPC results show such outputs with the new type
`witness_v2_p2mr`. Versions 0.12.0 and 0.12.1 of the BIP let a spend of a tree whose only leaf is its root (depth
zero) succeed without running that leaf; version 0.13.0, and this release, run it like any other. BIP 360 is still
a draft. Blocks made by v4.0.0 signal for the rules of version 0.13.0 from block 1,300,000; if the BIP changes again
before then, only a new release can follow it.

BIP 360 was called P2QRH in its earlier versions, and the v3.3 release notes announced it as "post-quantum (P2QRH)
outputs". What v4.0.0 brings is the first step that BIP 360 describes: P2MR outputs, which resist long-exposure attacks
(explained below) and which later soft forks can extend with post-quantum signatures. v4.0.0 contains no post-quantum
signature scheme, and P2MR does not protect a spend while it waits for confirmation.
* **What it protects, and what it does not.** BIP 360 is about someone who can derive a private key from its public key,
  as a large quantum computer might one day, and names two attacks. A *long-exposure attack* works on a public key that
  is on the chain, for as long as coins can still be spent with it. A *short-exposure attack* works on a key while the
  spend that published it waits for confirmation. A P2MR output holds only a hash of its scripts, so no public key is on
  the chain while the output is unspent: P2MR outputs resist long-exposure attacks. They do not resist short-exposure
  attacks.
  * A spend is authorised by the same Schnorr signatures as a Taproot spend and publishes the key of the leaf it
    uses. That key is public from the moment the spend is sent to the network, whether or not the spend confirms.
  * The protection holds only for a key that is published nowhere else. Use each P2MR address for one payment: once
    one output of an address has been spent, the key of the leaf it used is public, and every other output paid to
    that address is exposed for as long as it stays unspent.
  * Coins in other outputs are not changed, and v4.0.0 moves no coins. A `fec1q`, P2PKH or P2SH address that has never
    been spent from also shows only a hash of its key or script; an address that has been spent from, and every Taproot
    output, shows the key.
  * Further script rules, such as new signature schemes, would be separate soft forks, and none is scheduled. The
    leaves of a P2MR output are fixed when it is created: coins in a P2MR output made today would have to be moved
    again to use such a rule.

  `doc/p2mr.md` has the details and a worked example.
* **Which outputs.** Once `p2mr` is active, its rules apply to every output `OP_2 <32 bytes>` (witness version 2 with
  a 32-byte program), also to outputs created before activation: such an output can then be spent only by a valid
  P2MR spend. Until then anyone can spend these outputs.
  `contrib/devtools/p2mr_census.py`, run next to a synchronised node that is not pruned, counts those that are unspent
  on mainnet: its line `RESULT: v2_32_unspent` gives their number and value.
* **Relay.** Until `p2mr` is active for the next block, spends of P2MR outputs are not relayed
  (`bad-txns-nonstandard-inputs`), as before; payments to P2MR outputs are. Once it is active, nodes relay and mine
  valid spends through a leaf of version 0xc0 at any depth, also of a tree whose only leaf is its root. They do not
  relay, though blocks may contain, spends with an annex or with an initial stack element of more than 80 bytes in a
  leaf of version 0xc0, spends through a leaf of another version at any depth, and spends that run an `OP_SUCCESSx`
  opcode or use a public key of unknown type. Nodes that do not require standard transactions (testnet) relay valid
  spends through a leaf of version 0xc0 before activation too, and refuse invalid ones.
* **libbitcoinconsensus does not verify P2MR spends.** `bitcoinconsensus_verify_script` has no flag for the P2MR rules
  and treats a spend of a P2MR output as valid whatever its witness, as before.
* **Older versions** show P2MR outputs as `witness_unknown`, do not relay or mine spends of them, and accept such
  spends in blocks without checking them.

#### P2MR addresses of the wallet
Once `p2mr` has been active for 10 blocks, the wallet gives out P2MR addresses, shows what they receive, and spends it.
* **When.** Once the rules have applied to 10 blocks, about ten minutes after `getblockchaininfo` first shows `p2mr`
  with `"active": true`, without a restart or a setting; being locked in is not enough. The ten blocks are there because
  a short reorganisation could otherwise bring back a block without the rules. The wallet follows the chain in this,
  also while the node synchronises and when a longer reorganisation goes back to before that point: then it gives out no
  P2MR address, and its balance does not count P2MR outputs, until the chain has passed it again.
  The earliest mainnet tip for wallet use is 1,320,209 if the rules first apply at block 1,320,200.
  The Receive tab keeps earlier requests in its history and stops displaying or copying P2MR payment details
  until the wallet can use them again.
* **Payments from before.** Whoever knows a public key of the wallet can pay the P2MR address of that key before
  activation, and anyone can take such a payment back. The wallet counts only what still exists when it begins to count
  P2MR outputs, also after a rescan of a part of the chain and after `importprunedfunds`. `rescanblockchain` completes
  the list of transactions, and finds payments to such addresses alone.
* **How.** `getnewaddress "" p2mr`, or "P2MR (fec1z)" under "Address type" on the Receive tab of ferrite-qt and
  ferrite-qt-fext. Native SegWit stays the default type; `-addresstype=p2mr` changes that. Change goes to a P2MR address
  only with the change type `p2mr`.
* **What the address is.** Its script tree has one leaf, a key of the wallet and `OP_CHECKSIG`. For a single key it
  protects as much as a `fec1q` address, and no more: both show only a hash until they are spent, and spending either
  publishes the key.
* **Backups.** The keys come from the same seed and key pool as before. The wallet file has no new record, and a wallet
  restored from a backup, a dump or its seed finds the coins. A version before v4.0.0 opens the same wallet file, but
  does not show or spend coins on P2MR addresses, and does not record payments to them: after such a version has run the
  wallet, call `rescanblockchain` once in v4.0.0.
* **Signing.** `signrawtransactionwithwallet`, `signrawtransactionwithkey` and `walletprocesspsbt` sign for these
  addresses when all the outputs that the transaction spends are known. For a P2MR input that explicitly
  requests `SIGHASH_ALL` in the PSBT, `walletprocesspsbt` includes the type byte in the 65-byte signature.
  With no type specified in the PSBT, the usual `ALL` option still produces a 64-byte default signature.
* **Not included**: multi-signature P2MR addresses, trees with more than one leaf, and P2MR addresses from wallets
  without private keys.

`doc/p2mr.md` has the details.

#### Coinbase maturity 100
Once `coinbasematurity` is active, a coinbase output created in a block at or above the activation height can be
spent only in a block at least 100 blocks after its own. The height at which a coinbase was created decides:
coinbase outputs created below the activation height keep the maturity of 10, also when they are spent after it.
Peg-out outputs of MWEB keep their maturity of 6. With the earliest activation height, 1,270,200:

| Coinbase created in block | First block that may spend it | The wallet shows it as mature at |
|-|-|-|
| 1,270,190 | 1,270,200 | 11 confirmations |
| 1,270,199 | 1,270,209 | 11 confirmations |
| 1,270,200 | 1,270,300 | 101 confirmations |
| 1,270,201 | 1,270,301 | 101 confirmations |

The wallet keeps its extra block of margin: it counts a coinbase as mature one block after the node accepts its
spend. A spend that is too early is refused with `bad-txns-premature-spend-of-coinbase`. After a reorganisation onto a
chain on which the rule applies from an earlier height, the mempool drops the spends of coinbase outputs that are not
mature on that chain.

#### Block time rule
Once `timewarp` (bit 8) is active for a block, the block's time must not be earlier than the time of the block 23
below it; the same time is valid. The rule tightens the block timestamps the difficulty calculation uses. The two
limits of before stay: a block's time must be later than the median time past (`time-too-old`, checked first) and at
most two hours ahead of the node's clock (`time-too-new`). A node refuses a block below the new limit with
`time-timewarp-span`, without penalty for the peer that sends it. A block that carries the time of its miner's clock
keeps the rule, unless the block 23 below it has a time ahead of that clock; Ferrite Core then gives the block that
later time. The rule is not scheduled on testnet; regtest can switch it on with `-vbparams`.

#### Testnet and regtest
The soft forks are not scheduled on testnet in this release.

On regtest the three soft forks are inactive unless `-vbparams` sets them, with the names `p2mr`,
`coinbasematurity` and `timewarp`. The option now takes the number of windows a soft fork stays locked in as an
optional sixth field: `-vbparams=deployment:start:end[:start_height:end_height[:locked_in_periods]]`.
* `-vbparams=p2mr:-1:0` makes the soft fork active from the first block.
* `-vbparams=p2mr:0:0:144:99999999:3` lets blocks signal from block 144 (regtest windows have 144 blocks, of which
  108 must signal) and keeps the soft fork locked in for three windows. With a tip at block 287:
  ```
  $ ferrite-cli -regtest getblockchaininfo
  ```
  shows under `softforks`:
  ```
      "p2mr": {
        "type": "bip8",
        "bip8": {
          "status": "locked_in",
          "start_height": 144,
          "timeout_height": 99999999,
          "since": 288,
          "activation_height": 720
        },
        "active": false
      }
  ```
* To mine past block 431 with the generate RPCs, also give `-vbparams=mweb:-2:0`, which switches MWEB off: the
  block that starts MWEB on regtest needs a peg-in, which these RPCs do not make.
* A start or timeout height left out of `-vbparams` is now 0; before, it could take an arbitrary value.
* A malformed sixth field stops the node at start:
  ```
  $ ferrited -regtest -vbparams=p2mr:0:0:144:99999999:0
  Error: Invalid nLockedInPeriods (0), expecting a whole number of at least 1
  ```

#### Scripts that count what the soft forks touch
Two read-only scripts in `contrib/devtools` read the chain from a node and count what the new rules touch:
* `p2mr_census.py` lists every output of witness version 2: the unspent ones with a 32-byte program, by value, and
  every spend of one, with the result of the structure check of BIP 360. It counts the spends of coinbase outputs 10
  to 99 blocks after their block, by miner tag and by address, and the blocks that signal bits 6, 7 and 8 in each
  window.
* `timewarp_count.py` counts the blocks whose time the block time rule would refuse.

They need Python 3.8 or later and nothing else. They send only `getblockchaininfo`, `getblockhash`, `getblock` and
`getblockheader`, connect only to the host and port of `--rpcurl` (no proxy, no redirect), accept only
`http://HOST:PORT/`, and read the RPC cookie or the `rpcuser` and `rpcpassword` lines of `ferrite.conf` only for a node
on the same computer. Run them on the computer that runs the node, from the root of the source tree:
```
python3 contrib/devtools/p2mr_census.py > census.txt
python3 contrib/devtools/timewarp_count.py > timewarp.txt
```
`--datadir`, `--rpcuser`, `--rpcpassword`, `--testnet` and `--start` adjust them; `contrib/devtools/README.md` has the
details. The report ends with `RESULT:` lines.

`mweb_history_check.py` now also connects only to the host and port of `--rpcurl`, with no proxy and no redirect.
It refuses an `--rpcurl` without a port, with a path, a query, a fragment or user information, and `https://` (the
node serves no TLS); a redirect is reported instead of followed, and a connection that keeps failing ends with one
line instead of a traceback. It now reads the RPC cookie, which is the password of the node on the computer it
runs on, only when `--rpcurl` names that computer (`localhost`, `127.0.0.1` or `::1`); for a node on another
computer it stops and asks for that node's `--rpcuser` and `--rpcpassword` instead of sending the cookie there.
Its checks and output are unchanged.

#### RPC and command-line changes of the soft forks
No RPC is added or removed, and no RPC gains or loses an argument.
* `getblockchaininfo` (and REST `/rest/chaininfo.json`): `softforks` lists `p2mr`, `coinbasematurity` and `timewarp`
  after `mwebkernel`. Every soft fork that is locked in, `mwebkernel` included, shows `activation_height`; the help
  text describes it: "height of the first block at which the rules are enforced (only for "locked_in" status)".
* `getblocktemplate`: while one of the three soft forks is started or locked in, `version` has its bit set (7 for
  `coinbasematurity`, 8 for `timewarp`, 6 for `p2mr`) and `vbavailable` lists it, for example `"timewarp": 8`, also
  for clients that request only `segwit`; once active, the name is listed under `rules`, without `!`, so clients need
  not know the rules. The help texts of `mintime` and `curtime` gain a sentence: "Once the timewarp rules are active,
  also not earlier than the time of the block 23 below the next block." and "Once the timewarp rules are active, at
  least mintime, so it can be ahead of the node's clock."
* Output type `witness_v2_p2mr` for `OP_2 <32 bytes>`, in place of `witness_unknown`, in every result that describes
  a script: `decodescript`, `decoderawtransaction`, `getrawtransaction`, `getblock`, `gettxout`, `gettransaction`,
  `decodepsbt`, the REST interface and `ferrite-tx -json`; and in the `script` field of `getaddressinfo` for a P2SH or
  P2WSH address whose known script is such an output. Other witness version 2 programs keep `witness_unknown`. The
  help of `decodescript` lists the new type after `witness_v1_taproot`.
* `testmempoolaccept`, `sendrawtransaction`: spends of P2MR outputs are refused with `bad-txns-nonstandard-inputs`
  until `p2mr` is active for the next block. Once it is, valid spends are accepted within the relay limits above;
  spends with an annex or with an initial stack element of more than 80 bytes in a leaf of version 0xc0 are refused with
  `bad-witness-nonstandard`, another leaf version with `non-mandatory-script-verify-flag (Taproot version reserved for
  soft-fork upgrades)`, and invalid spends with `non-mandatory-script-verify-flag (<error>)` or
  `bad-witness-nonstandard`. Three script errors are new: "P2MR witness must contain a script and a control block",
  "Invalid P2MR control block size" and "P2MR control block must have its lowest bit set". On nodes that do not require
  standard transactions (testnet), valid spends through a leaf of version 0xc0 are accepted before activation too,
  and an invalid one is refused with its P2MR error instead of "Witness version reserved for soft-fork upgrades".
  Once `coinbasematurity` is active, an early spend of a coinbase created under the rule is refused as an early spend
  is today: `bad-txns-premature-spend-of-coinbase`, and from `sendrawtransaction` error -26
  "bad-txns-premature-spend-of-coinbase, tried to spend coinbase at depth N".
* `submitblock`, block proposals (`getblocktemplate` with `mode` `proposal`) and `generateblock`, once the rule is
  active for the block: a block that breaks the P2MR rules is refused with `block-validation-failed`, or with
  `non-mandatory-script-verify-flag (<error>)` when scripts are checked without the script check threads
  (`-par=1`); a block with an early coinbase spend with `bad-txns-premature-spend-of-coinbase`. `generateblock`
  reports error -25 "TestBlockValidity failed: " followed by the reason.
* Wallet: until `p2mr` has been active for 10 blocks, the wallet refuses to create an output of witness version 2, with
  "Witness version 2 outputs can be spent by anyone until the p2mr soft fork is active. The wallet pays to them once it
  has been active for 10 blocks": `sendtoaddress` and `sendmany` with error -6;
  `send`, `fundrawtransaction` and `walletcreatefundedpsbt` with error -4, also when such an address is given as
  `change_address` (or `changeAddress` for the last two) and no change output is needed; `bumpfee` and `psbtbumpfee`
  with error -4, after "Unable to create transaction. ". After the wait, the same calls still refuse other
  witness version 2 program lengths with the same error codes and the message "The wallet only supports witness
  version 2 addresses with a 32-byte P2MR program". `createrawtransaction`, `createpsbt`,
  `sendrawtransaction`, the signing RPCs, `generatetoaddress` and `ferrite-tx` are not affected.
* Address type `p2mr` (new): `getnewaddress`, `getrawchangeaddress`, the `change_type` of `fundrawtransaction`,
  `walletcreatefundedpsbt` and `send`, and the settings `-addresstype` and `-changetype` take it. Until `p2mr` has been
  active for 10 blocks the calls fail with error -4 "P2MR addresses are not available until the p2mr soft fork has been
  active for 10 blocks, because anyone can spend coins sent to one before it is active"; in a wallet without private
  keys, with error -4 "P2MR addresses are not available in a wallet without private keys". Before, the type was unknown:
  error -5 "Unknown address type 'p2mr'". A node with one of the two settings starts at any time. With
  `-addresstype=p2mr`, `getnewaddress` without a type fails until then, and change is bech32; with `-changetype=p2mr`,
  change is bech32 until then and P2MR from then on. `createmultisig` and `addmultisigaddress` refuse the type with
  error -5 "P2MR address type not supported for multi-sig".
* From the same block on, the wallet counts an output that pays the P2MR address of one of its keys as its own:
  `getaddressinfo` shows `ismine`, `solvable`, `pubkey` and the derivation path, and balances, `listunspent` and the
  lists of transactions contain it. `importprivkey` and `importpubkey` include the P2MR address of the key,
  `dumpprivkey` takes one, and `dumpwallet` lists those that the wallet has given out.
* Wallet: once `coinbasematurity` is active, a coinbase created under the rule is immature until 101 confirmations in
  `getbalance`, `getbalances` (`immature`), `getwalletinfo` (`immature_balance`), `listunspent`, coin selection and
  the categories of `listtransactions`, `listwallettransactions`, `listsinceblock` and `gettransaction`, whose help
  now reads: "generate" means "Coinbase transactions received with more than 10 confirmations, or more than 100 for a
  coinbase at or above the activation height of the coinbasematurity deployment." and "immature" "Coinbase
  transactions received with fewer confirmations." (before: more than 100, and 100 or fewer).
* Signing: `signrawtransactionwithkey`, `signrawtransactionwithwallet` and `walletprocesspsbt` sign a native P2MR
  input whose script tree has one leaf, `<public key> OP_CHECKSIG` with a key they have, when every output that the
  transaction spends is known with its amount.
* Signing (Bitcoin Core #21365): `signrawtransactionwithkey`, `signrawtransactionwithwallet` and `ferrite-tx sign`
  keep the witness of any other native Taproot or P2MR input, which they cannot sign, byte for byte, and check it: the
  input is complete when the witness is valid. A signature can be checked only when every output the transaction
  spends is known with its amount: when another output that the transaction spends is not known, the input reports
  "unknown error". When such an input with a witness has no amount, the call fails with error -3 "Missing amount for
  CTxOut(...)", as for any input with a witness. `combinerawtransaction` keeps, for a native Taproot or P2MR input,
  the first witness that one of the given transactions has. `walletprocesspsbt` and `finalizepsbt` add the
  `witness_utxo` of a native Taproot or P2MR input that comes with its previous transaction only.
* With `timewarp` active: the miner, the `curtime` of `getblocktemplate` and the generate RPCs use the later of the
  earliest valid time and the node's clock, and `mintime` is the earliest valid time; `submitblock`, `submitheader`
  (error -25) and block proposals refuse an earlier block with `time-timewarp-span`, without penalty for the peer that
  sends it. As before, templates and the generate RPCs fail with error -1 "CreateNewBlock: TestBlockValidity failed:
  time-too-new, block timestamp too far in the future" while the earliest valid time is more than two hours ahead of
  the node's clock; with the rule that takes a clock that went back since the node accepted the block 23 below.
* `getblocktemplate` after the node's clock went back, with or without `timewarp`: the next call makes a new template
  if the one the node keeps has a later time than a new one would have, so `curtime` can be lower than in the call
  before (was: the later time stayed until the next block or the next transactions, even where the node itself would
  refuse it as `time-too-new`). New transactions no longer wait until the clock has caught up with the time at which
  the kept template was made.
* `-vbparams` (regtest only): the sixth field and the default heights described under "Testnet and regtest"; its help
  text now reads "Use given start/end times, start/end block heights and number of locked-in periods (default: 1) for
  specified version bits deployment (regtest-only)".
* `-reindex-chainstate` together with `-prune` (Bitcoin Core #24626): refused at start, as described under "Node
  operators"; the option's help text is unchanged.
* `warnings` of `getblockchaininfo`, `getnetworkinfo` and `getmininginfo`: can show the warning described under
  "Upgrading after a soft fork has become active".
* Older versions (not v4.0.0) show "Warning: unknown new rules activated (versionbit N)" for bits 6, 7 and 8, as
  described under "Miners and pools".

### Security Updates
v3.3.0 and v3.3.0r1 do not have these fixes; most of the problems also affect v3.2.x. None of the fixes changes which
blocks are valid.
* MWEB blocks (Ferrite fix): a block holding certain unusual MWEB kernels could be accepted and then fail to be read
  back from disk, which could stop the node. Such blocks are now stored and relayed in a form that reads back. Kernel
  IDs, kernel roots and block hashes are computed exactly as before.
* Blocks that cannot be read back (Ferrite fix): a node stopped when it could not read a stored block that a peer
  asked for, or that it wanted to announce as a compact block, because the block file was damaged or an earlier
  version had stored the block in the form above. It now logs an error, disconnects the peer that asked, so that the
  peer asks another node, and keeps running. Other uses of such a block, for example a reorganisation across it,
  still stop the node until the block files are repaired with `-reindex`.
* Block templates (Litecoin Core and Ferrite): a transaction that no block can hold could enter the mempool, and while
  one was there `getblocktemplate` and the generate calls failed. The mempool now refuses such transactions, and the
  wallet does not make them.
* Block templates after a block with MWEB transactions (Ferrite fix): while certain transactions waited,
  `getblocktemplate` failed with `bad-txns-inputs-missingorspent` until one of them was gone. Every transaction in the
  mempool now counts exactly the unconfirmed transactions that it depends on.
* Reorganisations with MWEB transactions (Litecoin Core and Ferrite): a node could stop with an assertion when a block
  with MWEB transactions was replaced by another one. The mempool now holds one transaction per MWEB kernel and per
  MWEB output, and a transaction of a replaced block comes back after the transactions that it depends on.
* Block download (Ferrite fix): after it had discarded a bad copy of a block, a node could fail to ask its connected
  peers for the block again, and stay behind until it found a new peer or was restarted. It now asks them again. A
  peer that sent a bad copy and stays connected is, as a rule, asked again only after a minute; the node asks its other
  peers meanwhile.
* MWEB payments in the wallet (Litecoin Core): the wallet now counts a transaction as confirmed only when a block holds
  all of it, its MWEB part included, and counts each MWEB coin once. Before, it could show a payment as confirmed that
  no block holds. **Run `rescanblockchain` once after the upgrade if the wallet has received MWEB payments:** the
  rescan corrects an entry that an earlier version confirmed by mistake. On a pruned node, give the call the
  `pruneheight` of `getblockchaininfo` as its start height; older payments can be corrected only after `-reindex`,
  which downloads the chain again. If the wallet file cannot be written while a
  block corrects an entry, for example because the disk is full, the node now stops; before, it ignored the error.
* Restored wallets (Ferrite fix): a coin that the wallet found in a block did not mark the key of its address as used,
  so the key pool did not move past it. A wallet restored from its seed could then hand out an address that had
  received coins already, and found the coins beyond its first key pool only with further rescans. The key is now
  marked, as for a payment that the wallet sees in the mempool. For a wallet that an earlier version restored, one
  `rescanblockchain` with this version does it.
* Passphrase change (Ferrite fix): after `walletpassphrasechange` on an unlocked wallet with MWEB keys, the next MWEB
  key that the wallet derived, for an MWEB address or when it refilled its key pool, stopped the node. The wallet now
  loads its MWEB keys again.
* Encrypted wallets (Ferrite fix): the file of an encrypted wallet could hold private keys that were not encrypted, so
  that whoever had the file could take coins without the passphrase. These were the keys that spend the wallet's MWEB
  coins, and keys from before the wallet was encrypted, in parts of the file that are not in use. Where several wallet
  files are in one directory, they could also be keys of another one of these wallets. The wallet no longer stores such
  keys. It calculates the key of an MWEB coin when it spends the coin. When this version loads an encrypted wallet for
  the first time, it writes the file again without them. Only a key that the wallet could not calculate again stays, so
  that you do not lose the coin, and the program says so each time it loads the wallet.
  For a moment this needs as much free disk space as the file takes. If it is not
  possible, the wallet works as before, the program says so, and the next start tries again. As after `encryptwallet` in
  earlier versions, only the user who runs the program can read the new file. If another user has to, for example to
  make backups, give them access again.
  **Copies of the file from before can still hold such keys, your backups too.** Check that `walletpassphrase` unlocks
  the wallet, make a new backup, and only then delete the old ones. If somebody else may have such a copy, create a new
  wallet with a passphrase and send all coins to it: a wallet keeps its keys, so the copy can also give access to coins
  that the wallet receives later. The file of a wallet without a passphrase is not written again. If it is in one
  directory with the files of other wallets, it can hold keys of these from before, until you encrypt that wallet too.
* `sethdseed` with `newkeypool` false (Ferrite fix): in a wallet with MWEB keys that has a seed, the MWEB addresses that
  the wallet handed out next combined keys of the old and the new seed, and it could not spend coins sent to them.
  This version can spend such coins, as long as the wallet file has the keys of both seeds: keep the file, because
  neither seed alone finds the coins again. The call is now refused; with a new key pool, `sethdseed` works as before.
  An upgrade does not replace the key pool of a wallet in which an earlier version made such a call: its key pool still
  holds those keys, and `getaddressinfo` of a new MWEB address then shows another `hdseedid` than `getwalletinfo`.
  Before it gives out another MWEB address, unlock it, call `sethdseed` once more without arguments, and make a new
  backup.
* Work and memory that a peer can cause (Litecoin Core): a message cannot make the node set aside memory for more than
  about twice the witness items that a valid block can hold, a long list is read in time proportional to its length, a
  peer cannot choose MWEB hashes that slow down the node's tables, and unbalanced MWEB transactions and most refused
  headers leave no line of their own in `debug.log` unless the log category is on. Refused copies of a block do not
  make the block files grow.
* MWEB transactions in a full mempool (Litecoin Core): their MWEB weight now counts like virtual bytes when the
  mempool ranks transactions and when its minimum fee rises, so transactions that are only MWEB data cannot push
  transactions that pay a higher fee rate out of a full mempool. While the mempool minimum is above the relay minimum,
  the wallet pays that rate for MWEB weight too.
* Coins paid to an MWEB key (Litecoin Core): a transparent output that pays the spend key of one of the wallet's MWEB
  addresses no longer counts as the wallet's. No address that the wallet gave out leads to such an output; a balance
  that held one becomes smaller after the upgrade.
* Copies of a block with other MWEB data (Litecoin Core and Ferrite): such a copy is no longer blamed on the peer that
  sent the real block, also when MWEB data is attached to one of its transactions. As a rule the node disconnects the
  peer that sent the copy. The signatures and range proofs of a block's MWEB data are checked once, after the data is
  tied to the block's header.
* The MWEB state on disk (Litecoin Core): a write that fails or falls short now stops the node with an error. Before, it
  could leave a coin database that was marked consistent without the change. The upgrade does not repair a database
  that an earlier version left that way: a node that refuses blocks which other v4.0.0 nodes accept needs one start
  with `-reindex`.
* MWEB addresses (Ferrite fix): a malformed MWEB address, given to an RPC, ferrite-qt or ferrite-tx, or found in a
  wallet's address book, could stop the node. It is now rejected like any other invalid address. Valid MWEB addresses
  are not affected.
* Signing (Bitcoin Core #21330 and part of #21365): a transaction that spends a Taproot output could stop the node in
  `signrawtransactionwithkey`, `signrawtransactionwithwallet` or `combinerawtransaction`, and could stop `ferrite-tx`.
  They no longer stop, and they keep the witness of such an input, as "Signing" under "RPC and command-line changes of
  the soft forks" describes. The signing code also no longer makes or accepts a witness v0 signature for an input
  whose amount is negative, which stands for a missing amount.
* Private keys and MWEB amounts (libsecp256k1 0.2.0, 0.3.1 and 0.3.2): parts of the library that makes the signatures
  are written to take the same time whatever the private key or the amount is. Newer compilers, above all clang from
  version 14 on, could undo this in places. These parts now have the corrections that the authors of the library made
  for this. Keys, addresses and signatures come out the same as before, and a wallet needs no change.
* Wallet (from Bitcoin Core #23304): a legacy wallet that has been moved to a new HD seed with `sethdseed` could stop
  the node when it received a payment to some keys of its earlier seed. Such payments are now recorded normally. The
  wallet also derives the next keys of an earlier seed when an encrypted wallet is unlocked or its key pool is
  refilled, so later payments to them are no longer missed while the node runs. After a restart with the wallet
  locked, a payment to the next address of an earlier seed can still need `rescanblockchain`, run while the wallet is
  unlocked. Keys it derives for an earlier seed after the wallet is loaded again get the right derivation path. It no
  longer records MWEB keys of its current seed under an earlier seed.
* PSBT (Bitcoin Core #29855): a malformed PSBT could stop the node in one of the PSBT RPCs. Such a PSBT is now
  rejected when it is decoded.
* Block index (Bitcoin Core #35070): a block waiting for the data of an earlier block could be recorded twice as
  waiting. When that data arrived, the block was processed twice, which could leave the node's set of candidate chain
  tips inconsistent. Each waiting block is now recorded only once.
* Network, builds other than Linux, such as the Windows release (CVE-2026-117350, Bitcoin Core #36665): the node
  watched every peer connection for exceptional conditions, also while it had paused receiving from that peer, and a
  peer could use this to keep the node reading from it. Connections are no longer watched for these conditions: the node
  wakes up when a connection can be read from or written to. Linux builds wait for sockets with `poll()` instead of
  `select()` and were not affected.
* Network (CVE-2026-117349, Bitcoin Core #36667): a peer whose send buffer stays full for more than 20 minutes is now
  disconnected. Before, a peer that read too slowly to drain its send buffer could keep its connection slot for much
  longer, in some cases indefinitely.
* Network (Ferrite fix): incoming messages are limited to 4 MB again, apart from blocks; see "Network message sizes"
  below.
* Network (CVE-2024-52919, Bitcoin Core #30568): the address manager numbered its entries with a counter that could
  wrap around, which could stop the node. Entries now have 64-bit numbers, so the counter cannot wrap. `peers.dat` does
  not change.
* Network (Ferrite fix, the MWEB counterpart of CVE-2024-52921): when a block arrived from another peer as a compact
  block whose MWEB data then failed its checks, the node gave up its request to the peer it had asked for the block and
  had to ask for the block again. A request to another peer now ends only once the block has connected, its MWEB data
  included.
* Network (Ferrite fix): a look-up of a peer's state could race with the removal of a disconnecting peer's state on
  another thread and stop the node, for example when the node sent the peer a transaction it had asked for. Every
  look-up of a peer's state now holds the lock that guards these states.
* Tor control (Bitcoin Core #35087): a reply of the Tor control port with more than 1,000 lines now closes the control
  connection, as an overlong line already did, so that such replies cannot make the node's memory use grow without
  bound.
* Compact blocks (Ferrite and Bitcoin Core): the node can ask up to three peers for the missing transactions of one
  compact block at the same time, so a peer that does not answer no longer holds the block up alone. It asks only one
  peer at a time for a whole block.
* Orphan transactions (Ferrite fix): a transaction whose inputs the node does not know yet is kept only while it takes
  at most 1,000,000 bytes of memory. Standard transactions stay well below this.
* Signature checks (Bitcoin Core): the node keeps the first part of the signature hash of an input and uses it again for
  the next signature of that input. It checks the scripts of a transaction that it refuses for the mempool once, and it
  no longer disconnects the peer that sent such a transaction. Every signature hash and the checks of blocks stay the
  same.
* `debug.log`: how much one place in the code can write within an hour is limited, see "Size of debug.log" below.
* Wallet files: a descriptor wallet file is opened only if it holds a wallet and nothing else, see "Wallet files" below.
* Permissions of Tor peers: `-whitelist` gives no permission to peers that connect through Tor, see "Updated settings"
  below.

> An upgrade does not repair an MWEB block of the kind described under "MWEB blocks" above that an earlier version
> already stored. A node holding
one may refuse to start, stop later when it reads that block, or read the block wrongly without reporting an error,
so a log without errors does not show that a node holds none. Starting the node once with `-reindex` after upgrading
repairs it: the node then downloads that block and every later one again from peers that run v4.0.0. `-reindex`
rebuilds the block index and the chain state from the block files, which can take hours; a pruned node downloads the
chain again.

### New features
#### The OP_RETURN index
ferrited and ferrite-qt can now keep an index of every OP_RETURN output of the chain, so that programs can read the
messages, token inscriptions and other data written into OP_RETURN outputs without scanning blocks. Block explorers,
the relay server of a messenger and indexers of tokens read it through six new RPC calls, and the FEXT tab of
ferrite-qt-fext shows it. The index stores and returns the bytes and facts about the transactions that carry them; it
interprets no convention, and nothing about tokens is built into the node.

The index is off by default in ferrited and ferrite-qt; `-opreturnindex` (or `opreturnindex=1` in `ferrite.conf`)
turns it on. ferrite-qt-fext keeps it by default, except with `-disablewallet`. While it is off, nothing changes: the
node writes no file of the index, starts no thread for it and offers none of its calls, and with none of its options
set it writes no line about it to its log. Its options:

* `-opreturnindex`: keep the index, in `indexes/opreturn` in the data directory.
* `-opreturnmaxsize=<n>`: keep it under `<n>` MiB by removing its oldest outputs (0 for no limit, or 100 to 4194304;
  default: on a pruned node the larger of the prune target and 1024, and 1024 with manual pruning; otherwise 0).
* `-opreturnmempool`: also keep the unconfirmed OP_RETURN outputs of the mempool in a list in memory, at most 1356
  transactions and 12 MiB of their scripts, which `getmempoolopreturns` returns (default: 1).
* `-opreturnreindex`: delete the index at start and build it again from the blocks on disk.

Each option also works under a second name, `-fextindex`, `-fextmaxsize`, `-fextmempool` and `-fextreindex`. Switched
on for the first time on a node that has the chain, the index records new blocks at once and reads the older ones from
disk, newest first, in the background. `-reindex` and `-reindex-chainstate` keep it. The index fails alone: if it
cannot read or write its files, it stops, the node and its wallet go on, and the node shows the warning "The OP_RETURN
index has failed and is no longer updated. See getopreturninfo." Restarting the node opens it again; if it fails
again, `-opreturnindex` together with `-opreturnreindex` for one start rebuilds it. Rebuild it once as well if a build
of v4.0.0 from before this release has kept it: it can lack outputs of a few blocks without reporting them.

#### Pruned nodes
The index works on pruned nodes and keeps the outputs it has recorded after their blocks are deleted, up to its size
limit, which is on by default there. Blocks that were deleted before the index read them, for example because it was
switched on after the node had pruned, stay gaps in its history until `-reindex` downloads them again, and so do the
outputs removed for the size limit until `-opreturnreindex` while the blocks are still on disk; the calls report every
such gap. On a pruned node the payer of a transaction can also be unknown, when the block's undo data was deleted
before the index looked it up. A service that needs the complete history of OP_RETURN outputs, such as an indexer of
tokens, runs a node that does not prune.

#### ferrite-qt-fext, the wallet with a FEXT tab
This release adds a second GUI program, ferrite-qt-fext: the wallet of ferrite-qt with one more tab, FEXT, which shows
the messages written into the chain, the data of its OP_RETURN outputs, read from the node's OP_RETURN index, and
sends the user's own. Everything else is ferrite-qt's: the wallet and its tabs, the options, `ferrite.conf` and the
data directory. Only the Send tab has one more field, for a public note. The window's title begins with "Ferrite Core
FEXT", and the tab's button is the fifth of the toolbar (Alt+5). ferrite-qt itself has no FEXT tab and is unchanged by
it.

* **Where it is.** On Linux it is the download "Wallet with the FEXT tab", `ferrite-qt-fext`. On Windows the installer
  puts `ferrite-qt-fext.exe` beside `ferrite-qt.exe`, with its own Start menu entry, "Ferrite Core FEXT (64-bit)". The
  standard wallet update and the server zip files do not hold it. `ferrite:` links still open ferrite-qt. The disk
  image of a macOS build holds Ferrite-Qt.app only. The manual page is `ferrite-qt-fext.1`.
* **One data directory, one program at a time.** ferrite-qt-fext uses the data directory, `ferrite.conf`, wallets and
  settings of ferrite-qt. Only one of ferrite-qt-fext, ferrite-qt and ferrited can use a data directory at a time; the
  programs can be used one after the other.
* **The tab.** The messages, as a table or as chat cards: the confirmed ones in the order of the chain, then the
  unconfirmed ones of the node's mempool. A count of new messages on the tab's button while the tab is not shown.
  Search by text, by transaction, by the address that paid, and by block or date. Hiding messages, texts and payers on
  this computer only. A details window for each message and a view of the transaction behind it, copy actions, and an
  export of up to 100,000 messages to a CSV file. Messages are written by strangers, so the tab shows them as plain
  text only: never as a link or as formatted text, with every character that could hide text or turn its direction
  replaced by a visible mark, and never inside the program's own texts. "Paid by" names the coin that paid for a
  message, not a person.
* **Sending a message.** Under the list is a box to write a message in. The wallet that the window shows pays for it:
  the program shows the message, the fee and the address that readers will see, and sends nothing until the user
  confirms. The transaction holds the message in an OP_RETURN output without value and returns the change to the
  wallet. The smallest confirmed coin that covers the fee pays alone where one does, and MWEB coins never pay. Where
  coins of several addresses pay, the program says so before it sends: everyone can then see that these addresses
  belong together. A message of up to 80 bytes fits the older default relay limit. Nodes that keep it refuse a
  longer one, so it may never confirm, which the program says before it sends one. A message is public for good and
  leads back to the coins that paid for it.
* **Sorting and expanding.** A click on a header of the table sorts it by that column: by the paying address, the size,
  the fee or the amount burned, where a second click turns the order round, and by time or block with the newest first.
  The next click shows the order of the chain again. A sorted table holds at most 10,000 messages and stands still until
  the user refreshes it. A message that its row cannot show whole has a small arrow, which expands the row in place to
  as many as 12 lines.
* **The coins of a message.** The Coins button under the box chooses the coins that pay for the next message: the ones
  ticked pay all together, and no other coin does. With one coin ticked, its change can go back to the address of that
  coin, for a user who wants several messages to show the same "Paid by" address; everyone can then see that they come
  from one wallet. Without a choice, and again after each message, the wallet chooses the coin and the change goes to
  a new address. The confirmation shows the number and total value of the coins, the first paying address when
  available and how the wallet will return change.
* **The fee of a message.** The Fee button under the box chooses the fee rate of the next message, for example while
  blocks are full; without a choice, and again after each message, the wallet's own rate holds. `-maxtxfee` limits it
  as it does any other fee. For a fee of 1 FEC or more, whether the user or the wallet chose the rate, the program asks
  for a tick that names the amount before it sends.
* **A public note with a payment.** A one-line note goes into a public OP_RETURN output beside the amounts and
  addresses. The local `-datacarriersize` and standard transaction size still apply. Above 80 UTF-8 bytes the Send
  tab asks you to acknowledge that the whole payment may never confirm. A higher fee can attract miners that accept
  longer notes, but nodes with an 80-byte limit still refuse the transaction. The suggested 1 to 100 FEC, or up to
  500 FEC for a very large note, is advice only. The program keeps your fee rate and shows the fee and total.
  Fees from 1 FEC require a separate tick even without a note. The wallet's `-maxtxfee` defaults to 500 FEC.
  A payment with a note has no MWEB part and requires a wallet with private keys. Without a note the wallet builds
  the same transaction as ferrite-qt. The private message of a `ferrite:` link never becomes a public note.
* **The index.** ferrite-qt-fext keeps the OP_RETURN index by default, except with `-disablewallet`, which also
  removes the tab. The index takes about 700 bytes of disk for each short message. Its options are the index's:
  `-opreturnindex`, `-opreturnmaxsize`, `-opreturnmempool` and `-opreturnreindex`, or `-fextindex`, `-fextmaxsize`,
  `-fextmempool` and `-fextreindex`. The tab calls the index "the FEXT record", and its dialog "History on this
  computer" switches the index and its list of unconfirmed messages on and off, sets the size limit (and asks before a
  lower limit removes messages) and rebuilds the index. The program remembers these choices for its next start, unless
  an option set in `ferrite.conf` or on the command line says otherwise.
* **Files it adds**, in the data directory (for testnet and regtest, in their folders of it): `indexes/opreturn`, the
  index; and `fext`, which holds the user's lists of hidden messages, muted payers and hidden texts with the key of
  their hashes (`hidden-messages`, `muted-payers`, `hidden-texts`, `text-key`), made when the user first hides or
  mutes something. A list that cannot be read is set aside as `<name>.bad-<time>`, never deleted, and a list made by a
  newer version is left as it is. The tab's settings are kept with ferrite-qt's.
* **Known limits.** The tab's own texts are in English in this release. The list of unconfirmed messages holds at most
  1,000 transactions, and 356 more while their coins are looked up; when it is full, the transactions that pay the
  lowest fee rates are left out until they are mined, and so are further ones, whatever they pay, while more arrive
  at once than it can look up. The hidden and muted lists hold at most 20,000 messages, 10,000
  payers and 10,000 texts. Hiding by text counts texts that differ only in letter case, white space, marks such as
  accents and vowel signs, or invisible, control, direction and private-use characters as the same, so in writing
  systems whose letters carry such marks two different words can count as the same text, and hiding one hides the
  other. A text search reads the first 64 KiB of a long message, unless the settings ask for whole messages. With
  millions of messages on a slow disk, a fast scroll can show rows that are not read yet for a while; and when the
  whole list must be read again, after a reorganisation deeper than about 128 blocks with messages and in rarer
  cases, the window does not answer for about a fifth to a quarter of a second per million messages in the list.
* **Not in this release:** saved filters.

### Changed defaults and settings
Two of these changes affect block templates: the node now mines data carrier (OP_RETURN) transactions with a script of
up to 100,000 bytes, and the time of a new template follows the time offset of outbound peers only.

#### New ferrite.conf in new data directories
When Ferrite Core starts on a data directory that has no `ferrite.conf`, it still writes one, but the file now holds
only comments and the `addnode` lines: the main network's under `[main]` and the test network's under `[test]`. The
`addnode` lines name only the project's own nodes; the file that earlier versions wrote also named nodes run by others,
three of them in the file of v3.3.0, and those lines can be removed from an existing file. Every other setting comes
from the built-in defaults. Compared with the file that v3.3.0 and earlier versions wrote, a new install:
* uses cookie authentication for RPC: no RPC user name or password is written, and `ferrite-cli` on the same computer
  logs in through the `.cookie` file, also during the first run;
* runs ferrite-qt without an RPC server unless you add `server=1` (`ferrited` always runs one);
* does not run `ferrited` in the background (add `daemon=1` on Linux or macOS if you want that; Windows does not
  support it);
* keeps no transaction index (add `txindex=1` if you need one);
* follows the pruning, incoming-connection and UPnP choices made in ferrite-qt;
* uses the default limits: 125 connections, 4 RPC threads, a wallet fee limit (`-maxtxfee`) of 500 FEC and the default
  OP_RETURN relay size (`-datacarriersize`);
* starts on regtest and signet with the file in place.

> Existing installs: the file is written only when none exists, so your `ferrite.conf` is not changed.
> * Files written by earlier versions (since v2.1.1) contain an `rpcuser` and an `rpcpassword` line with the same
>   values on every install. Remove both lines (`ferrite-cli` then uses the cookie file), or replace them with your own
>   `rpcauth` line. Do it while the node is stopped, because `ferrite-cli stop` reads the same file. As written,
>   these files let only programs on your own computer connect to the RPC port (`rpcallowip=127.0.0.1`). If you added
>   `rpcallowip` or `rpcbind` lines to let other computers in, do not keep the two values.
> * Depending on the version that wrote them, these files also set `daemon=1`, `server=1`, `txindex=1`, `listen=1`,
>   `upnp=1`, `rpcallowip=127.0.0.1`, `rpcthreads=32` and `maxconnections=500` (since v2.1.1), `prune=0` (since
>   v2.1.2), `blockfilterindex=basic` and `maxtxfee=1000` (since v3.1.2), and `datacarriersize=10000` (v3.2.0 and
>   v3.3.0). These lines override the defaults and the ferrite-qt options; remove any you did not choose. On Windows,
>   remove every `daemon=1` line, the one in the `[test]` section included.
> * Removing `prune=0` lets the pruning option of ferrite-qt take effect, if it is on. A pruning node does not start
>   with `txindex=1` or `blockfilterindex=basic`; without them it deletes old block files, and a wallet can then no
>   longer be rescanned over the deleted blocks.
> * Files written by v2.1.1 to v3.1.0 also contain `rpcconnect=500`, with which `ferrite-cli` cannot reach the node
>   ("Could not connect to the server 500:9573"). Remove it.
> * Files written since v3.0.1 end with a `[test]` section, so a line added at the end of the file applies only to the
>   test network. Put such lines near the top instead.

#### Unrecognized ferrite.conf sections
A section header that names no known network, such as `[testnet]` instead of `[test]`, stopped the node at start-up
with an internal error. The node now prints the warning `<file>:<line> Section [<name>] is not recognized.` and starts,
as Bitcoin Core does.

#### Data carrier (OP_RETURN) size: `-datacarriersize`
The node now relays and mines transactions with a data carrier (OP_RETURN) script of up to 100,000 bytes by default, up
from 83 bytes, as Bitcoin Core does since v30. The limit counts the whole script, not just the data in it, as before,
and the `-datacarriersize` help text now says so. It applies both to OP_RETURN outputs and to the script of an MWEB
peg-out. With the new default, the standard transaction weight limit is what limits such a script, to just under
100,000 bytes. A standard transaction may still carry only one OP_RETURN script among its outputs and peg-outs. A
`ferrite.conf` written by v3.2.0 or v3.3.0 contains `datacarriersize=10000`, which keeps a 10,000-byte limit; remove
the line to use the new default. Use `-datacarriersize=83` to keep the old limit, or `-datacarrier=0` to relay and mine
no data carrier transactions. This changes relay and mining policy only, not which blocks are valid.

#### Network time
The time offset that the node applies to its own clock (`getnetworkinfo` "timeoffset", also shown by
`ferrite-cli -getinfo`) is now taken only from outbound peers, the connections the node opens itself, as in Bitcoin Core
23.0 and later (Bitcoin Core #23631). Inbound peers no longer change it and no longer count toward the warning to check the
computer's date and time. Everything that uses the node's adjusted time, such as the time of new block templates,
follows the same offset. `getpeerinfo` still shows each peer's own time offset. The help text of `-maxtimeadjustment`
now says that only outbound peers influence the node's time (Bitcoin Core #24609).

#### Network message sizes
The node again limits incoming network messages to 4 MB, as Bitcoin Core does; v3.3.0 accepted every message of up to
32 MB. The exception is a block or compact block message from a peer that has completed the version handshake: it may
be up to 32 MB, because a block with MWEB data can be larger than 4 MB. The large messages that inbound peers are still
sending also share a total of 128 MB, described in the next section; messages from outbound peers do not count toward
it. A peer whose message exceeds one of these limits is disconnected. Relay of large MWEB blocks is unchanged.

#### Large block messages from inbound peers
The block and compact block messages over 4 MB that inbound peers are still sending share a total of
128 MB. Such a message counts toward the total with the bytes the node has received of it so far, not with the
whole length that its header announces. A peer therefore holds only as much of the total as it has sent: peers that
send their messages slowly, or stop in the middle of one, take no more room from other inbound peers than
that. A peer whose next bytes would take the total over 128 MB is disconnected at that point, in the middle of its
message. It is not banned and may reconnect, and messages of up to 4 MB and messages from outbound peers do not
count.

A peer is now also disconnected when its message that counts toward the total stays unfinished for longer than 20
minutes, whatever the peer's protocol version; until now only the ping timeout ended such a message, and only for
peers recent enough to answer the node's pings.

Inbound peers with the `noban` permission do not count toward the total either, so it never disconnects them;
each of them can make the node hold one unfinished message of up to 32 MB outside the total. `noban` is among the
default permissions of `-whitelist` and `-whitebind`: every entry without a permission list grants it. Do not
whitelist an address through which peers you do not know connect, such as a proxy's: every peer that connects through
it gets the permission. `-whitelist` gives it to no peer that connects through Tor to the address that the node keeps
for Tor, `127.0.0.1:9575` or the one given with `-bind=<addr>:<port>=onion`. An onion service that leads to the
ordinary port 9574 is like a proxy.

#### Built-in peer list
The fixed seeds, the addresses a node falls back to when it knows no peer addresses a minute after starting, still held
Litecoin's nodes. They now hold the project's nodes on mainnet (see `contrib/seeds/nodes_main.txt`). Testnet has no
fixed seeds: a testnet node finds peers through the DNS seeds, `-addnode` or `-seednode`. The DNS seeds are unchanged.

#### Watch-only balances on the Overview tab
The Overview tab no longer shows the balances of watch-only addresses in a second column beside a wallet's own
balances, unless the new option "Show watch-only balances separately" (Settings > Options > Wallet; on macOS:
Preferences > Wallet) is ticked. The option is off by default, also after an upgrade, and Reset Options turns it off
again. While it is off, a wallet that has private keys and watch-only addresses with funds shows a line under Total
that says the watch-only balances are hidden (not in privacy mode). A wallet without private keys still shows its
watch-only balances; the Transactions tab and the RPCs are unchanged. ferrite-qt and ferrite-qt-fext share the option.

#### Updated settings
* `-changetype=mweb`: payments use the change type that the wallet uses without `-changetype`, and bech32
  where that would be "mweb" (was: every payment, from `sendtoaddress`, `sendmany`, `fundrawtransaction`,
  `walletcreatefundedpsbt` or `send`, ended in error -1 "Internal bug detected"). A node with this setting
  starts as before, and each wallet that it loads writes one line to the debug log that says that "mweb" is
  not a type of transparent change. `getrawchangeaddress` without an address type fails with error -5 under
  this setting, as before. The help of `-changetype` says what "mweb" does.
* `-addresstype=mweb`: the transparent change of a payment is bech32 unless `-changetype` sets another type
  (was: error -1 "Internal bug detected" for every payment that paid no bech32 address). `getnewaddress`
  gives MWEB addresses as before.
* `-bind`: the listener for inbound Tor connections that the node adds when no `-bind=...=onion` is given,
  and a `-bind=<addr>=onion` without a port, use the P2P port plus one: 9575, testnet 19575, regtest 19445;
  signet 39574 as before (was: the P2P port, which the ordinary listener holds by default, so that this
  listener was not bound). The help of `-bind` shows the new defaults.
* `-whitelist`: it no longer gives permissions to peers that connect through Tor to the address that the node keeps for
  Tor. This is `127.0.0.1:9575`, or each address given with `-bind=<addr>:<port>=onion`. Such a peer reaches the node
  from the address of the local Tor daemon, which says nothing about who the peer is. If you set up an onion service
  yourself in `torrc`, let it lead to this address (see `doc/tor.md`) and not to the ordinary port 9574: the node cannot
  tell that a peer on the ordinary port comes through Tor, so `-whitelist` still gives it permissions there. To give
  permissions to peers that connect through Tor, point an onion service at an address of its own and name this address
  in `-whitebind`.
* `-maxmempool`: at most 1000000 MB (1 TB) on 64-bit systems and 500 MB on 32-bit systems. A node with a higher value
  does not start and says why. The option takes megabytes, so this also catches a value given in bytes. The default of
  300 MB is not affected.

#### Size of debug.log
Each place in the code now writes at most 1 MiB to `debug.log` within an hour. After that its messages are left out of
the file until the hour is over, so that messages which other nodes cause cannot fill the disk. The file says when this
starts, marks every line with `[*]` while messages are being left out, and says afterwards how much is missing.
Messages of the categories that `-debug` turns on, the message for each new block and the output of `-printtoconsole`
are not limited. If this output is kept, for example by Docker or by the system journal, set a limit on its size there.
`-logratelimit=0` turns the limit off.

The limit also holds for a wallet's own messages. If a rescan finds more than about 7,000 transactions of a wallet
within an hour, `debug.log` names only some of them. The wallet has all of them.

#### Positions in the block files
Positions in the block files and undo files are now kept in 64 bits, on Windows and on 32-bit systems too. The files and
the block index are stored as before, so nothing has to be built again, and an earlier release can read them as long as
none of the files is larger than 4 GiB.

### Wallet and raw transactions
The problem that "Restoring a wallet that holds MWEB coins" in the v3.3.0 release notes describes is fixed; see
"A wallet restored from its seed" below.

In these notes a transparent coin, input or address is one that is not in the MWEB.
* Peg-outs (Litecoin Core): a payment to a transparent address that the transparent coins do not cover is a peg-out. It
  is now paid from MWEB coins alone when they suffice, and transparent coins are added only when they do not: a
  transparent input of a peg-out shares its kernel, which links it in public to the peg-out's amount and recipient.
* Sending (Ferrite fix): a transaction that spends MWEB coins together with transparent coins pays the fee of
  its transparent part from the transparent coins. Where those coins were worth less than that share of the
  fee, creating the transaction stopped the node. This could happen in `sendtoaddress`, `sendmany` and the
  send dialog of ferrite-qt when the fee is subtracted from the amount or the coins are chosen by hand, in
  `bumpfee` and `psbtbumpfee`, and in `fundrawtransaction`, `walletcreatefundedpsbt` and `send` with such a
  coin as a given input. Creating such a transaction now fails with an error that says to send a smaller
  amount or to use a lower fee rate (`psbtbumpfee` and the three funding calls give the error of the next
  item); nothing is added to the wallet.
* Funding (Ferrite fix): `fundrawtransaction`, `walletcreatefundedpsbt`, `send` and `psbtbumpfee` keep only
  the transparent part of the transaction they create, and a PSBT cannot hold an MWEB part. Where the wallet's
  transparent coins did not pay the outputs, they selected MWEB coins all the same and dropped the MWEB part:
  the result had no inputs, or paid less than the amount asked for. `send` stored such a transaction without
  inputs in the wallet, and with given inputs it could broadcast a payment of less than the amount asked
  for. These calls now add transparent coins only and otherwise fail with error -4. To spend MWEB coins use
  `sendtoaddress` or `sendmany`, or first send MWEB coins to a transparent address of the wallet.
* Outputs (Ferrite fix): `createrawtransaction`, `createpsbt`, `walletcreatefundedpsbt`, `send` and
  `ferrite-tx` (`outaddr`) accepted an MWEB address and built an output with an empty script. Nodes do not
  relay such a transaction, but anyone could spend that output once a block held it. These calls now refuse
  an MWEB address (RPC error -5; `ferrite-tx` exits with an error). Pay an MWEB address with `sendtoaddress`
  or `sendmany`.
* Fee bumps (Ferrite fix): `bumpfee` and `psbtbumpfee` stopped the node when they were given a transaction
  with an MWEB part (a peg-in, or a peg-out that also spends a transparent coin) or a transaction with an
  output that has no address, such as an OP_RETURN output. Both now fail with an error, and ferrite-qt no
  longer offers "Increase transaction fee" for a transaction with an MWEB part. The fee of a transaction
  with an MWEB part cannot be raised after it was sent; in this version neither can the fee of a payment
  with an OP_RETURN output. A node with the default `-mempoolreplacement=0` does not take the replacement
  that `bumpfee` makes into its memory pool: the wallet keeps it, and it is conflicted once the original
  transaction is mined.
* Peg-in below the dust threshold (Ferrite fix): a transaction that spends MWEB coins together with
  transparent coins moves what the transparent coins leave, after their share of the fee, into the MWEB.
  Where that was less than the dust threshold, the wallet made a transaction that nodes do not relay: it
  returned a txid, the transaction was never sent, and its inputs counted as spent until
  `abandontransaction`. This could happen in `sendtoaddress`, `sendmany`, `bumpfee` and the send dialog of
  ferrite-qt when a very small transparent coin was spent together with MWEB coins, for example when the
  whole balance was sent with the fee subtracted from the amount. Creating such a transaction now fails
  with an error that says to send a smaller amount or to use a lower fee rate; nothing is added to the
  wallet.
* MWEB spends in blocks (Ferrite fix): where a block spends an MWEB coin of the wallet and a transaction of
  the wallet that the block does not hold spends the same coin, the wallet now records the block's spend
  and marks that transaction, and the wallet's transactions that spend its outputs, as conflicted, as it
  does for a transparent coin. It does so when the block arrives and in every rescan (`rescanblockchain`,
  `-rescan`, an import call that rescans, or the catch-up when a wallet is loaded), also for a transaction
  that was abandoned or that the rescan of an earlier version had marked as confirmed. The other inputs of
  such a transaction count as unspent again. Before, a rescan marked such a transaction as confirmed in that
  block, and the wallet counted its change, which does not exist, and its other inputs as spent; a wallet
  that followed the chain left it unconfirmed with its inputs counted as spent, and after
  `abandontransaction` showed the coin that the block spent as unspent. A wallet restored from its seed with
  an earlier version that then tried to send holds such a transaction, and so can a wallet that shares its
  seed with another wallet. When a block with MWEB data is disconnected, every transaction of the wallet that it
  confirmed or marked as conflicted becomes unconfirmed, also where the conflict is about a transparent coin
  (as Bitcoin Core #27145 does), and the block that takes its place marks them again. A wallet that is loaded
  at that moment also erases the record of a spend that it knew only from that block. Before, only the first of
  several transactions on one MWEB coin became unconfirmed, and none that conflicted over a transparent coin.
  Such a transaction stayed marked as conflicted although no block held the other one, and after a
  reorganisation to another block with the same spend and a restart it showed as unconfirmed, with its other
  inputs counted as spent, until `rescanblockchain`.
* Two transactions on one output (Ferrite fix): where two transactions of the wallet spend the same output,
  as a payment and its replacement, or an abandoned transaction and the one sent after it, the wallet now
  marks both as conflicted when a block conflicts with the transaction that created the output, and abandons
  both when that transaction is abandoned. Before, it marked only the first: the other stayed unconfirmed,
  or not abandoned, and its inputs counted as spent.
* `removeprunedfunds` (Bitcoin Core #34358): removing a transaction made the wallet forget, until it was
  loaded again, that other transactions spend the same coins: a transaction that conflicts with the
  removed one, or a spend of an MWEB coin that the wallet knows from a block. It showed those coins as
  unspent and could try to spend them again. It now forgets only the spends of the transaction that is
  removed.
* `removeprunedfunds` and MWEB coins (Ferrite fix): after `removeprunedfunds` removed a transaction that
  created an MWEB coin of the wallet, a later payment that spent that coin could stop the node. The payment
  is now made.
* ferrite-qt and removed wallet entries (Ferrite fix): where the wallet removed an entry that
  the transaction list of ferrite-qt showed, as `removeprunedfunds` does, or as the wallet now does with its
  entry for an MWEB coin (next item), ferrite-qt read the removed entry and could stop. It no longer reads it;
  the details of such an entry say that the transaction is no longer in the wallet.
* An MWEB coin counted twice (Ferrite fix): a wallet that found one of its MWEB coins in a
  block without the transaction that created it, and later learned that transaction, for example from its
  node's memory pool after a reorganisation, counted the coin twice in `getbalance`, `getbalances`,
  `listunspent` and `listaddressgroupings`, also after a rescan and a restart, and a payment could fail with
  "MWEB change calculation failed". The transaction now takes the place of the wallet's entry for the coin:
  `gettransaction` of that entry's ID answers error -5, and `listwallettransactions` and the wallet's
  transaction count (`txcount` of `getwalletinfo`) show one entry fewer; `listtransactions` is unchanged.
  The entry stays until the transaction is confirmed. Loading a wallet repairs a wallet file that holds both
  with the transaction confirmed. Not changed: `listtransactions` does not list a coin that the wallet knows
  only from a block, without the transaction that created it (`listwallettransactions` does). Where the
  transaction is a payment of another wallet with the same seed, and this wallet was not loaded when the block
  was disconnected, its record of that spend stays beside the transaction, so that `listwallettransactions` and
  `txcount` show the spend twice, once as conflicted. Balances are not affected.
* A pegout counted twice (Ferrite fix): a payment from MWEB coins to a transparent address of the wallet reaches it
  as an output of the block's last transaction (the HogEx). Where the wallet knew the payment already, because it
  had made it or had seen it before it was in a block, and was not loaded when the block came,
  `listreceivedbyaddress`, `listreceivedbylabel`, `listwallettransactions` and the transaction list of ferrite-qt
  showed it twice afterwards; the balance and `getreceivedbyaddress` were right. They now show it once, however the
  wallet gets the block. A wallet that an earlier version left this way needs one `rescanblockchain` with this
  version; ferrite-qt shows the corrected list when the wallet is opened again.
* An MWEB coin hidden after a reorganisation (Ferrite fix): where a block spent one of the
  wallet's MWEB coins by a transaction that the wallet does not have, such as a payment of another wallet with
  the same seed, and a reorganisation then dropped that spend for good, the wallet kept the coin hidden from
  `getbalance`, `getbalances`, `listunspent`, `listaddressgroupings`, coin selection and the coin control of
  ferrite-qt. Such a spend now counts only while a block holds it, or while the wallet has the transaction
  that makes it, for example from its node's memory pool. So the coin is shown again, and can be spent, as
  soon as the block is disconnected, unless that transaction returns to the memory pool or a payment of the
  wallet itself from the coin still waits. (Such a payment counts again even if it had been abandoned before the
  block came; `abandontransaction` frees the coin once more.) If a block holds the spend again, the coin is
  spent again, and a payment that the wallet made from the coin in the meantime is marked as conflicted; no coin
  is lost. A wallet that shares its seed with another should not pay from such a coin until the other wallet's
  payment is settled. A wallet that is loaded when the block is disconnected erases its record of the dropped
  spend: `gettransaction` of its ID answers error -5, and the transaction list of ferrite-qt no longer shows it.
  A wallet that is not loaded at that moment keeps the record, with 0 confirmations. Version 3.3.0 counts such a
  record as a spend unless it is abandoned (`abandontransaction` with the record's ID), so a wallet that goes
  back to 3.3.0 can hide the coin again.
* ferrite-qt, wallets without private keys (Ferrite fix): "Create Unsigned" could prepare a payment to an
  MWEB address. The PSBT that it makes holds only the transparent part of a transaction, so the payment
  was missing from it and nodes would have refused the signed transaction. The send dialog now refuses to
  pay an MWEB address from such a wallet.
* Many MWEB coins (Ferrite fix): nodes do not relay a transaction with more than 1,000 MWEB inputs, and the
  wallet did not know that limit. A wallet with many small MWEB coins could make such a transaction for a
  large payment in `sendtoaddress`, `sendmany`, `bumpfee` or the send dialog of ferrite-qt: it returned a
  txid, the transaction was never sent, and its inputs counted as spent until `abandontransaction`. The
  wallet now pays such an amount from its 1,000 largest MWEB coins and its transparent coins where they are
  enough. Otherwise, and where some inputs are fixed, as with coin control or in `bumpfee`, the payment fails
  with an error that says to send a smaller amount, or first to combine coins by sending part of the balance
  to an MWEB address of the wallet; nothing is added to the wallet.
* A coin received and spent in one block (Ferrite fix): where a wallet learned of one of its MWEB coins and of
  the spend of that coin from the same block, as a second copy of a wallet does, or a wallet restored from its
  seed on a node that is still catching up, it kept the coin as unspent. Its balance was too high until
  `rescanblockchain`, and a payment could choose the coin, which nodes refuse. The wallet now looks at the
  outputs of a block before its spends, as a rescan does.
* MWEB keys missing after a restart (Ferrite fix): where a wallet skipped keys that it held already, for example
  keys imported from the dump of another wallet with the same seed, it stored the next key with the derivation
  paths of the skipped keys in front of its own, and refused that record when it was loaded again. The wallet
  then came up with a warning, gave no MWEB address and did not show payments to the MWEB addresses it had
  given out. Every key is now stored with its own path. A record that an earlier version stored that way is
  corrected when the wallet is loaded, in the wallet file too, so that v3.3.0 can load the file again, and the
  log says how many keys were corrected. No coin was lost: the keys come from the wallet's seed.
* `sethdseed` in a blank wallet (Ferrite fix): a wallet that `createwallet` made blank and without a passphrase
  had no MWEB keys after `sethdseed` until it was loaded again, so a wallet restored from its seed that way
  showed no MWEB coins. It now has them at once.
* A wallet restored from its seed (Ferrite fix): a wallet that knows one of its MWEB coins and the spend of
  that coin only from blocks, as a wallet restored from its seed does after its rescan, did not record the
  spend. It showed the coin in `getbalance`, `getbalances` and `listunspent`, and a payment could choose it;
  nodes refused such a payment, while the wallet counted its inputs as spent until `abandontransaction`.
  The wallet now records such a spend as an entry of its own: `listwallettransactions` and `gettransaction`
  show it under an ID of its own, `txcount` of `getwalletinfo` counts it, and the wallet file keeps it in a
  record of a new type. Where a wallet that follows the chain saw such a spend in a block, `getbalance`
  counted the coin until the wallet was loaded again; it no longer does. A wallet restored with an earlier
  version gets the spends that it lacks with one `rescanblockchain` with this version. Earlier versions skip
  the new records, so there the wallet shows such coins as unspent again; back in this version it knows the
  spends again.
* Change into the MWEB in the funding calls (Ferrite fix): `fundrawtransaction`, `walletcreatefundedpsbt`
  and `send` with the option `change_type` "mweb" ended in an internal error ("Internal bug detected").
  Their change is transparent, so they now refuse that change type with error -5. Use "legacy",
  "p2sh-segwit" or "bech32", or `sendtoaddress` or `sendmany`, which put the change into the MWEB when the
  payment has an MWEB part. A wallet started with `-changetype=mweb` failed every payment with the same
  internal error, and a wallet started with `-addresstype=mweb` failed the same way for every payment that
  paid no bech32 address, such as a payment to a legacy or to an MWEB address. Payments now work with both
  settings. The change of a payment with an MWEB part, one that pays an MWEB address or spends MWEB coins,
  goes into the MWEB to the wallet's MWEB change address, as without these settings. The change of any other
  payment is transparent: `-changetype=mweb` counts as not given, and where the change type would be "mweb",
  from `-addresstype=mweb`, it is bech32.
* Mining to an MWEB address (Ferrite fix): `generateblock` and `generatetodescriptor` took an MWEB address, or
  a descriptor of one, for the block reward. The reward is paid by the coinbase, which has only transparent
  outputs: before MWEB was active, `generateblock` mined a block that paid the reward to an empty script,
  which anyone can spend, and once MWEB was active both calls ended in an internal error. These two calls and
  `generatetoaddress` now refuse an MWEB address with error -5; use a transparent address. Known issue, not
  changed in this release: once MWEB is active, `generateblock` ends in an internal error for every address;
  use `generatetoaddress` or `generatetodescriptor`.
* A wallet in the first moments after a start (Ferrite fix): at the first start of a data directory, and at a
  start with `-reindex` or `-reindex-chainstate`, the wallet is loaded before the node has a block, and its
  first block can reach it a moment after the node has finished starting. A program that read the wallet in
  that moment stopped with "Assertion `m_last_block_processed_height >= 0' failed": ferrite-qt and
  ferrite-qt-fext could stop right after such a start, most easily on a busy computer and with a wallet that
  holds mined coins, and ferrited stopped when `rescanblockchain`, `importprivkey`, `importaddress` or
  `importpubkey` with a rescan, `importmulti`, `importdescriptors`, `importwallet` or `importprunedfunds` was
  called then. The wallet now answers in that moment: until its first block arrives none of its transactions
  is confirmed, so the Overview tab shows no balance, and the Transactions list shows payments as unconfirmed
  and mined coins as "Generated but not accepted". Both follow the blocks as they arrive, as they do during
  any `-reindex`. The eight calls now first wait until the wallet has caught up with the node's blocks, as
  most wallet calls already did.
* The end of `encryptwallet` (Ferrite fix): it writes the wallet file again, and it removed the old file before
  the new one had its name. If the program was stopped in that moment, the wallet did not load any more. The
  new file now takes the place of the old one in one step. If all that is left of a wallet from an earlier
  version is a file whose name ends in `.rewrite`, stop the program and give a copy of that file the name of the
  wallet file, such as `wallet.dat`. If there is a file of that name again, a new and empty one, first give it
  another name. Keep the file itself until the wallet loads and shows all of its coins. If the wallet does not load
  because it is "corrupt", the folder `database` beside it no longer has the log files of that moment, for example
  because a new wallet was made in that place. The file still has the keys of the wallet: make another copy, and let
  `db_load -r lsn`, a program that comes with Berkeley DB 4.8, prepare that copy before you give it the name. If such a
  file lies beside a wallet that loads and shows all of its coins, delete it: it can hold private keys that are not
  encrypted. If this version is stopped while it writes the new file, a folder can stay whose name is that of the
  wallet file with `.rewrite-1` or another number at its end. The wallet does not need it: delete it.
* Loading wallets (Ferrite fix): loading two wallet files of one directory at the same time, for example with two
  calls of `loadwallet`, could stop the program. So could loading a wallet while the last wallet of the same
  directory was unloaded. After a failed attempt to open a wallet file, for example because the disk was full,
  a call such as `encryptwallet` could wait without end, and the program did not stop any more. Until its end, no
  other program could use the wallet's directory either.
* Wallet files on a disk that is full or fails (Ferrite fix): at its end, the program moves the last changes to a
  wallet from the log files of the database into the wallet file, and removes the log files. It also removed them if
  the first step had failed. The wallet could then be impossible to load ("corrupt") and lack private keys, also keys
  that it had before. The log files now stay in that case, the wallet file gets no change that they do not have, and the
  next start completes it from them once the disk has room again. Until then the program does not load the wallet, and
  the error says that the disk is almost full. Earlier versions could load it at that point, and then never again. While
  the program runs, it also moves changes into the wallet file. If only a part of the file could be written then, it now
  changes the wallet no further before the rest is written; before, a change that it had reported as done could be lost.
  It also tries again after a minute, instead of only after the next change.
  Also, after a change that could not be written, Berkeley DB 4.8 could put a wrong record into the log files or a wrong
  page into the wallet file, and the wallet could then be impossible to load. `depends` and `contrib/install_db4.sh` now
  build that library with the corrections from its later versions. A wallet that an earlier version left in one of these
  states still does not load: restore a backup as "How to upgrade" describes, and keep the damaged file. The error for
  such a file now says what to do with the log files before that.
* Passphrases on a disk that is full (Ferrite fix): `walletpassphrasechange` and the window reported success also if the
  new passphrase could not be saved, and after the next start only the old one worked. Now this is an error, and the old
  passphrase stays valid. If `encryptwallet` could not save its changes after another wallet had been unloaded, the
  program went on with a wallet that was encrypted in memory only, and could not load its file at the next start. Now
  the program ends, as it does if no other wallet was unloaded, and the next start loads the wallet as it was before.

A wallet that used `send` in these ways with an earlier version can hold a transaction that was never
broadcast. One without inputs changes no balance. One with an output to an MWEB address keeps its inputs
counted as spent until `abandontransaction` is called for it.

A wallet can also hold transactions of these kinds from an earlier version:
* A transaction that was never sent because its peg-in was below the dust threshold, or because it had
  more than 1,000 MWEB inputs, has 0 confirmations and is not in the memory pool. Call `abandontransaction`
  for it; its inputs then count as unspent again. If `bumpfee` made it, the transaction that it was to
  replace stays marked as replaced and cannot be bumped again.
* A transaction that spends an MWEB coin which another transaction spent in a block is marked as
  conflicted by one `rescanblockchain` with this version, also where the rescan of an earlier version had
  marked it as confirmed, which an earlier version also does when it loads a wallet that this version has
  used, as loading rescans the blocks that the wallet has not seen. Nothing else is needed: the wallet then
  shows the coins that are unspent. The conflicted transaction can stay in the wallet or be removed with
  `removeprunedfunds`; `abandontransaction` does not apply to it.

#### Wallet files
A descriptor wallet file must hold the table of a wallet and nothing else. Ferrite Core refuses a file with another
table, an index, a view or a trigger, leaves it as it is and says what it found. No version of Ferrite Core writes such
a file. If you added something to a wallet file with another program, remove it with that program on a copy of the file,
and open the copy.

Open a wallet file only if it is your own or comes from somebody you trust, as you would with a program. The files of
legacy wallets are read by Berkeley DB 4.8, which its maker no longer updates. Ferrite Core keeps this version because
newer ones change the files, so that older releases could not open them.

#### Known limits of wallets with MWEB coins
v3.3.0 has these limits too, and this release removes none of them. No coins are lost in any of these cases, but a
wallet can fail to show them, or lists a payment with a wrong amount.
* A new seed in a wallet that has one: after `sethdseed` the wallet no longer recognises the MWEB addresses that it
  gave out before. It does not show later payments to them, not even after a rescan, nor payments in blocks that it
  has not processed yet, and `listreceivedbyaddress` no longer lists what these addresses received. Its transparent
  addresses and the MWEB coins that it holds already are not affected. To see such payments, make a second wallet that
  is blank, give it the earlier seed with `sethdseed`, and call `rescanblockchain`. `dumpwallet` lists the earlier
  seed with `inactivehdseed=1`.
* `importwallet` takes only the transparent coins of a dumped wallet and gives no warning about its MWEB coins. To
  restore a wallet with MWEB coins from a dump, make a blank wallet, give it the seed of the dump (the line with
  `hdseed=1`) with `sethdseed`, and call `rescanblockchain`.
* A payment to an MWEB address that the wallet first sees in a block, for example because the node was off when the
  payment was sent: `getbalance`, `getbalances` and `listunspent` show it, but `listtransactions` and `listsinceblock`
  do not. `listreceivedbyaddress` and `listreceivedbylabel` show it only if the address is in the wallet's address
  book, as they do for every payment. A wallet restored from its seed starts with an empty address book; `setlabel`
  puts a known address back into it. `getreceivedbyaddress` and `getreceivedbylabel` never count MWEB payments. A
  service that takes deposits at MWEB addresses should look for them with `listunspent`, which lists unspent coins.
* A wallet restored from its seed finds its MWEB coins with one `rescanblockchain` if it gave out fewer MWEB addresses
  than its key pool holds (1,000 by default). A wallet that gave out more: unlock it, call `keypoolrefill` with at
  least the number of MWEB addresses that it gave out, and then call `rescanblockchain` once, still unlocked.
* `importmulti` of a descriptor that names a key of the same wallet with a key origin, as a multisig descriptor can:
  when the wallet is loaded the next time, it comes up with a warning and without its MWEB keys. Import such
  descriptors into a wallet of their own. A wallet that this has happened to can be restored from its seed in the way
  described for `importwallet`.
* A pegout to an address of the wallet, which the wallet made itself or saw before it was in a block:
  `listtransactions`, `listsinceblock` and `gettransaction` of the last transaction of its block (the HogEx) show the
  amount once more, beside the pegout itself, with the category `immature` and later `hogex` instead of `receive`.
  The balance is right.
* A payment from transparent coins into MWEB that the wallet knows only from a block, such as one that another wallet with
  the same seed made: ferrite-qt and `listwallettransactions` show about twice the amount that it took from the
  transparent coins; `listtransactions` and `listsinceblock` do not list it, and `gettransaction` shows the whole amount
  as the fee. The balance is right.
* Coin control in ferrite-qt: a payment from MWEB coins chosen by hand to two or more transparent addresses gets too
  low a fee. Nodes can refuse it although the wallet lists it as sent. Pay one transparent address at a time, or do
  not choose the coins. `abandontransaction` frees the coins of such a payment.

### GUI
#### Address type on the Receive tab
The Receive tab has one selector, "Address type", in place of the two boxes "Generate legacy address" and "Generate MWEB
address". It offers:
* Native SegWit (`fec1q`), recommended and the default as before;
* Compatibility (P2SH-SegWit), for payers whose wallet does not support native SegWit: this is what "Generate legacy
  address" made, although its name said otherwise;
* Legacy (P2PKH), which only the RPC `getnewaddress "" legacy` made before. It cannot be chosen in a wallet without
  private keys. The RPC makes such an address there only if the wallet watches this form of its next key, see "Other RPC
  changes";
* MWEB;
* P2MR (`fec1z`), which can be chosen once the soft fork `p2mr` has been active for 10 blocks. Until then a line under
  the selector says from which block that is possible at the earliest.

The selector begins with the type that `-addresstype` sets. Before, the tab began with P2SH-SegWit for each setting other
than `bech32`, also for `legacy` and `mweb`. Addresses already given out stay valid.
The change is in both ferrite-qt and ferrite-qt-fext.

#### OP_RETURN outputs in the Transactions list
The Transactions list and its tooltips, the recent transactions on the Overview tab and the notification of a sent
transaction show an OP_RETURN output as "OP_RETURN data (N bytes)", N being the size of its script, instead of the hex
of the whole script, which for a large output ran to many thousands of characters. "Copy address", the search box and
the exported CSV file still give the hex. The change is in both ferrite-qt and ferrite-qt-fext.

#### Fixes
v3.3.0 has these faults. The fixes are in both ferrite-qt and ferrite-qt-fext.
* Start on Windows (Ferrite fix): the program did not start when the path of its data directory had a letter outside
  ASCII, for example because of a user name such as Jürgen. It now does, and so does `ferrited`.
* Amounts in the send confirmation (Ferrite fix): with "Subtract fee from amount", the box that asks to confirm a
  payment could show wrong amounts. With a custom change address it could show the amount of the change in place of a
  recipient's, and a wrong total; a payment to an address of the wallet that is not in its address book was shown
  without the fee taken off, or with another recipient's amount. The transaction itself was right. The box now shows
  what each recipient gets.
* "Load PSBT" (Ferrite fix): a PSBT with an input whose coin is not in the PSBT, as one that another participant of a
  joint payment has still to fill in, stopped the program. The window now opens and says that the fee cannot be
  calculated.
* The end of the program (Ferrite fix): the program did not end on Exit, the `stop` RPC or SIGTERM while "Sign
  message", "Verify message" or "Create Wallet" was open, until the user closed that window. If it was stopped while
  "Reset Options" asked for confirmation, it reset the options, and if it was stopped while the box was open that
  offers to save the PSBT of an unsigned payment, it aborted. If it was stopped while a wallet was being loaded, opened
  or created, or a moment later, it could crash, or wait until the user closed a box. It now ends in order in all these
  cases, and a question that was not answered changes nothing. A file chooser of the system that is open, as on
  Windows and, with the system's Qt, on Linux desktops such as GNOME, still keeps the program from ending until it is
  closed.
* Unloading a wallet (Ferrite fix): `unloadwallet` could crash ferrite-qt when it came right after the start of the
  program, or right after `createwallet` or `loadwallet`, because the program removed the wallet while it was still
  making its page. It now completes the page first.
* Rows of the Transactions list (Ferrite fix): while another part of the program was using the wallet, for example
  during a rescan, a row whose status had not been read yet could show arbitrary values. It now shows "Unconfirmed"
  until then.
* The message after a wallet was encrypted (Ferrite fix) said that earlier backups of the wallet become useless. They do
  not, as `encryptwallet` under "Other RPC changes" explains, and the message now says so.
* "Increase transaction fee" now asks for the passphrase before it makes the new transaction, because that can take MWEB
  coins to pay the fee.
* Payment links: the address, the label and the message of a `ferrite:` link are cut after 1,000 characters each and then
  end in "…". A character in them keeps its first eight accents or other marks. Marks that change the direction of the
  text and control characters are left out, and a line break becomes a space.
* Fonts on Windows: the program stopped when a text, for example the list of languages in the options, needed a font for
  which Windows gives no outline metrics, such as a font of colour bitmaps only. It now uses the general metrics of such
  a font.

### Network
* Listener for inbound Tor connections (Ferrite fix): a node listens on 127.0.0.1 at a port of its own for connections
  that come through Tor, so that it can tell them from local connections, and the onion service that `-listenonion`
  creates forwards to that port. That port was the P2P port, which the node binds first, so, on Linux at least, this
  listener was never bound: every start with the default settings logged "Unable to bind to 127.0.0.1:9574 on this
  computer. Ferrite Core is probably already running.", and connections through Tor arrived at the ordinary listener,
  where the node could not tell them from local connections. The port is now the P2P port plus one: 127.0.0.1:9575 on
  the main network, 19575 on testnet and 19445 on regtest (signet keeps 39574). The node logs "Bound to
  127.0.0.1:9575" in place of that line, and `getpeerinfo` shows peers that come through Tor with the network "onion".
  If another program uses that port, choose another with `-bind=127.0.0.1:<port>=onion`. Not changed: the P2P and RPC
  ports, and the port that Tor peers connect to (the P2P port). `doc/tor.md` of v2.0.0 to v3.3.0 gave port 9333, on
  which a Ferrite node does not listen by default, so a torrc written from it did not reach the node: both numbers of
  its line change, to `HiddenServicePort 9574 127.0.0.1:9575` (testnet: `HiddenServicePort 19574 127.0.0.1:19575`), as
  `doc/tor.md` now says. A torrc that forwards to 127.0.0.1:9574 keeps working through the ordinary listener where the
  node listens there (the default `-port`, and no `-bind` or `-whitebind` to other addresses only), but the node does
  not know these peers as Tor peers; otherwise change it to 9575.
* `peers.dat` (Bitcoin Core #26909): the file is now written from one serialization for its data and its checksum.
  Before, a change between the two could leave a file that the node discarded at its next start after a crash, so that
  it started without known peers.
* **Faster synchronisation** (Ferrite): a node that starts for the first time, or that was off for a while, catches up
  faster. The proof of work of a block is computed once instead of up to four times. While more than 2048 blocks are
  missing, a peer that sends its blocks within half a second is asked for up to 128 at a time; before, every peer was
  asked for 16. In a test with small blocks and peers 200 ms away, a node got 630 blocks per second from one peer instead
  of 78, and 1,850 from three instead of 235. `-reindex`, `-loadblock` and building the transaction index take less than
  half the time.
* Bans (Bitcoin Core #24168): a ban added while the ban list was being written could be lost at the next restart. It
  is now kept, and one thread at a time writes `banlist.dat`.
* Headers (Bitcoin Core #24178): the node answers `getheaders` from every peer once its chain has the minimum chain
  work, also during initial block download, which a node is in after each start until its tip is less than a day old.
* Work of a header chain (Bitcoin Core): the node checks how much work a chain of headers holds before it stores the
  headers. It downloads the headers of such a chain once to add up their work, and once more to store them when there is
  enough of it: at least the minimum chain work of the release, and about the work of the node's own chain once it is
  synced. A first sync therefore downloads the headers twice and takes some minutes longer, more on a slow computer. The
  first pass shows in the log as `Pre-synchronizing blockheaders` and in the window as `Pre-syncing Headers`.
  During the initial headers sync, a node disconnects an outbound peer whose chain of headers turns out to have too
  little work, and asks another peer. Peers with the `noban` permission are trusted to send a useful chain, and their
  headers are stored at once. A node asks a peer for headers once at a time and waits up to two minutes for the answer.
  It asks a peer to announce blocks by their headers (`sendheaders`, BIP 130) only once that peer has shown a chain with
  the minimum chain work. `getpeerinfo` has a new field `presynced_headers`, see "Other RPC changes".
* Address fetching (Bitcoin Core #22096): a connection made to ask a peer for addresses (for `-seednode`, and to a DNS
  seed whose lookup fails or goes through a proxy) stays open until the peer sends more than one address, at most five
  minutes. Before, it closed at the peer's first address message, usually its announcement of itself.
* Self-announcement (Bitcoin Core #20561): a listening node again announces its address about once a day to the peers
  it stays connected to. Before, only the first announcement on a connection was sent.
* Block requests (Ferrite fix): a peer that answers a block request with a compact block after the block arrived from
  another peer is no longer disconnected for a timeout.

### RPC
The RPC and command-line changes of the soft forks are under "RPC and command-line changes of the soft forks" above.

#### Six new calls for the OP_RETURN index (experimental)
`getopreturninfo`, `listopreturns`, `searchopreturns`, `getblockopreturns`, `gettxopreturns` and
`getmempoolopreturns` read the OP_RETURN index; they are in the `blockchain` category and exist only while the node
keeps the index. They are marked EXPERIMENTAL in this release: their shapes may change once their first users have
tried them. They change nothing, return every byte written by others in hex only, and bound what each call reads,
returns and waits for.

* `getopreturninfo` returns the state of the index, its gaps and the counters of the list of unconfirmed outputs.
* `listopreturns` returns the outputs a page at a time, newest first for people or oldest first for following the
  chain with a cursor: a follower gets every output once, and a reorganisation is reported by an error, never passed
  over.
* `searchopreturns` returns the outputs whose data, payer, size or flags match a filter. It compares bytes exactly:
  there is no case folding and no pattern language over RPC in this release.
* `getblockopreturns` returns the outputs of one block, with a proof in the format of `gettxoutproof`.
* `gettxopreturns` returns one transaction with OP_RETURN outputs, the coins it spends and its hex, also from a pruned
  block and without `-txindex`.
* `getmempoolopreturns` returns the unconfirmed outputs as a list of changes that a client can copy exactly: a read
  from 0 returns the whole list in one answer, and later reads return what changed.

No user restricted by `-rpcwhitelist` may call them until an operator adds them to the user's list.

#### Updated RPCs
* Every RPC call (Ferrite fix): a character beyond U+FFFF that a JSON string escapes as a UTF-16 surrogate
  pair (`\uXXXX\uXXXX`), for example in a label or a comment, is now read as that character; for half of
  these characters the server read the character 0x10000 lower, such as U+14B62 for U+24B62.
* `sendtoaddress`, `sendmany`: new error -6 "The transparent (non-MWEB) inputs are worth less than their share
  of the fee. ..." (was: the node stopped). `bumpfee`: the same text after "Unable to create transaction. ",
  code -4.
* `fundrawtransaction`, `walletcreatefundedpsbt`, `send`: new error -4 "This call cannot spend MWEB coins, and
  the wallet's available transparent (non-MWEB) coins are not enough. ..." (was: a result without inputs or
  with a wrong amount, or the node stopped). `psbtbumpfee`: the same text after "Unable to create
  transaction. ", code -4 (was: a PSBT without the payment, or the node stopped).
* `createrawtransaction`, `createpsbt`, `walletcreatefundedpsbt`, `send`: new error -5 "This call cannot pay
  an MWEB address. Use sendtoaddress or sendmany to pay one." (was: an output with an empty script).
* `ferrite-tx`: `outaddr` with an MWEB address now fails with "error: cannot pay an MWEB address in a raw
  transaction; a wallet pays one with sendtoaddress or sendmany" and exit code 1.
* `bumpfee`, `psbtbumpfee`: new errors -4 "Transaction has an MWEB part, so its fee cannot be bumped" and
  -5 "Transaction has an output whose address the wallet cannot determine, such as an OP_RETURN output"
  (was: the node stopped). The help of both says that a transaction with an MWEB part cannot be bumped.
* `sendtoaddress`, `sendmany`: new error -6 "The transparent (non-MWEB) inputs leave less than the dust
  threshold to move into MWEB, so nodes would not relay the transaction. ..." (was: the txid of a
  transaction that was never sent). `bumpfee`: the same text after "Unable to create transaction. ", code
  -4.
* `rescanblockchain`, every other rescan and every block that arrives: a wallet transaction that conflicts
  with a block's spend of an MWEB coin now has negative `confirmations`, no `blockhash` and `trusted` false
  in `gettransaction`, `listtransactions` and `listsinceblock`, and its `walletconflicts` name the wallet's
  record of that spend (was: positive confirmations in that block after a rescan, and 0 confirmations while
  the wallet followed the chain). `getbalances` and `listunspent` no longer count its outputs and count its
  other inputs again. The record adds one to `txcount` in `getwalletinfo`. `abandontransaction` of such a
  transaction fails with -5 "Transaction not eligible for abandonment" (was: accepted while the wallet
  followed the chain, after which the coin that the block spent was shown as unspent).
* `removeprunedfunds`: coins that another transaction of the wallet spends stay spent in `listunspent` and
  `getbalances` (was: unspent until the wallet was loaded again). After the removal of the transaction
  that created an MWEB coin, `sendtoaddress` and `sendmany` spend that coin (was: the node could stop).
* A block with MWEB data, when it is disconnected: the wallet's transactions that it confirmed or marked as
  conflicted, over an MWEB coin or a transparent one, have 0 `confirmations` until another block confirms or marks
  them again (was: of several transactions on one MWEB coin only the first; one that conflicted over a transparent
  coin showed negative `confirmations` again as soon as other blocks followed). The record of a spend that
  the wallet knew only from that block is gone from `gettransaction` and the lists if the wallet was loaded at
  that moment (was: it stayed, usually with 0 `confirmations`, and went on hiding the coin). After another block
  with the same spend takes its place and a restart, the wallet's transactions that conflict with that spend
  keep negative `confirmations`, and `getbalances` and `listunspent` count their other inputs (was: such a
  transaction could show 0 confirmations and hide its other inputs until `rescanblockchain`).
* `gettransaction`, `listtransactions`, `listsinceblock`, `getbalances`, `listunspent`: the second wallet
  transaction on an output of a transaction that is conflicted or abandoned now has negative `confirmations`,
  or `abandoned` true, and its inputs count as unspent again (was: 0 confirmations, not abandoned, its inputs
  counted as spent).
* `sendtoaddress`, `sendmany`: new error -6 "Transaction would have more than 1000 MWEB inputs, the most that
  nodes relay. Send a smaller amount, or first combine coins by sending part of the balance to an MWEB
  address of this wallet." (was: the txid of a transaction that was never sent). `bumpfee`: the same text
  after "Unable to create transaction. ", code -4.
* `getbalance`, `getbalances`, `listunspent` of a wallet that knows an MWEB coin and its spend only from
  blocks, such as a wallet restored from its seed: the coin no longer counts and is not listed (was: shown
  as unspent). `listwallettransactions` and `gettransaction` show the spend as an entry with an ID of its
  own, and `txcount` in `getwalletinfo` counts it.
* `gettransaction`, `listtransactions`, `getbalances` and every other call that shows `confirmations`, `trusted` or
  a balance: a transaction with an MWEB part counts as confirmed only when a block holds all of it (was: when a
  block held one of its kernels or outputs). If a block holds all of two such transactions because they have a payment
  in common, both count as confirmed, and the lists of received payments show that payment once, with the transaction
  that the wallet had first. If a block holds a pegout of such a transaction but not all of it, these calls show that
  pegout with the last transaction of the block (the HogEx), and the transaction, still unconfirmed, without it.
* `listreceivedbyaddress`, `listreceivedbylabel`: for the addresses of the wallet's address book, also count MWEB coins
  that the wallet knows only from a block, as when the node was off when the payment was sent (was: not counted).
  These calls and `listwallettransactions` show a pegout once, also in a wallet that knew the payment and was not
  loaded when its block came (was: twice).
* `sendrawtransaction`, `testmempoolaccept`: new reject reasons for transactions with MWEB data.
  `mweb-pegout-pegin-script`: the transaction pegs out to a script of the pegin form. `mweb-kernel-conflict`: a
  transaction in the mempool has one of its kernels. `mweb-output-already-in-mempool`: a transaction in the mempool
  creates one of its outputs. `mweb-output-already-known`: one of its outputs is unspent in the chain already. Only
  where non-standard transactions are accepted: `bad-mweb-empty-pegout` and `bad-mweb-empty-extradata`.
* `submitblock` and block proposals of `getblocktemplate`: a block whose MWEB data cannot be applied to the MWEB
  state is refused with `mweb-connect-failed-` and the cause, for example `mweb-connect-failed-utxo-missing` (was:
  `mweb-connect-failed` for every cause). The bare `mweb-connect-failed` remains where the node can name no cause,
  for example for MWEB data that it cannot decode.
* `sendtoaddress`, `sendmany`, `send`: a payment to a witness version 9 address with a program of 32 bytes gives
  "Witness version 9 addresses are reserved for pegins and cannot be paid", with error -6, or -4 from `send`.
  `fundrawtransaction`, `walletcreatefundedpsbt`, and `send` with `psbt`
  true or `add_to_wallet` false take such a recipient as before, and refuse the address only for the change (-4).
* `getmempoolinfo`: `usage` counts the MWEB data of transactions, and so does the limit `-maxmempool` (was: not
  counted). A mempool full of MWEB transactions therefore holds fewer of them than before.
* `fundrawtransaction`, `walletcreatefundedpsbt`, `send`: `change_type` "mweb" now gives error -5 "This call
  cannot send change to an MWEB address. Use the change type "legacy", "p2sh-segwit", "bech32" or "p2mr"." (was:
  error -1, "Internal bug detected"). The help of `change_type` says so.
* `generatetoaddress`, `generatetodescriptor`, `generateblock`: an MWEB address, an `addr()` descriptor of one
  or an `mweb()` descriptor now gives error -5 "The block reward cannot be paid to an MWEB address. Use a
  transparent (non-MWEB) address." (was: -5 "Error: Invalid address" from `generatetoaddress`; error -1 from
  the other two, or from `generateblock` before MWEB was active a block that paid the reward to an empty
  script). The help of each says so.
* The help of every RPC call: the `curl` example now uses `http://127.0.0.1:9573/`, the RPC port of
  Ferrite's main network (was: port 8332, which is Bitcoin's). The help of `-rpcwallet` in `ferrite-cli`
  names the same port in its example (was: 0573).
* `getpeerinfo`: `network` is "onion" for a peer that comes through the listener for inbound Tor connections
  (was: "unroutable", as such peers came through the ordinary listener), and `ferrite-cli -netinfo` counts
  such peers in its "onion" column (was: not counted).
* `rescanblockchain`, `importprivkey`, `importaddress`, `importpubkey`, `importwallet`, `importmulti`,
  `importdescriptors`, `importprunedfunds`: each first waits until the wallet has caught up with the blocks
  that the node had when it was called, as most wallet calls do (was: the node stopped when one of them was
  called in the first moments after the first start of a data directory or after a start with `-reindex` or
  `-reindex-chainstate`; see "A wallet in the first moments after a start" above).
* `getindexinfo`, `getblockfilter`, and with `-txindex` `getrawtransaction`, `gettxoutproof` and the REST
  request for a transaction: in the first moments after the first start of a data directory or after a start
  with `-reindex` or `-reindex-chainstate`, before an index has been given the first block, `getindexinfo`
  gives `best_block_height` 0 for that index and the other calls wait for the index (was: the node stopped
  with a segmentation fault).

#### Other RPC changes
* `getpeerinfo` has a new field `presynced_headers`: the height that the first pass of a headers sync has reached with
  this peer, or -1 when none runs.
* In a legacy watch-only wallet with keys imported into the key pool, `getnewaddress` and `getrawchangeaddress`
  return error -12 if the wallet does not track the requested form of the next key. Retry with the imported address
  type. The original key remains available. The Receive tab makes the same check.
  When a payment needs generated change, `fundrawtransaction`, `walletcreatefundedpsbt` and `send` return error -4
  for an unwatched change script. Set `change_type` to the type imported for the next internal key. An explicit
  change address remains the caller's choice.
  For an earlier payment missing from a watch-only wallet, check `iswatchonly` in `getaddressinfo`. If necessary,
  import the matching public script and rescan from before the payment. A rescan alone cannot add a missing script.
* `sethdseed` with `newkeypool` false now fails with error -4 for a wallet with MWEB keys that has a seed, as
  "Security Updates" explains.
* `backupwallet` (Ferrite fix) now fails if the last changes to the wallet could not be moved into its file, for
  example because the disk is full. Before, it made an incomplete copy.
* `encryptwallet` (Ferrite fix): the text that it returns no longer says that a new HD seed was generated. The wallet
  keeps its seed and its keys, in earlier versions too, so a backup from before still gives access to all of its coins
  without the passphrase, also to coins that it receives later. The text now says so. If the keys from before could not
  be removed from the wallet file (see "Encrypted wallets" under Security Updates), the text also has a warning, which
  `loadwallet` then gives too, until they are removed.
* `walletpassphrasechange` (Ferrite fix) now fails with error -1 "The passphrase was not changed, because the new one
  could not be saved. The disk may be full." if the wallet file did not get the new passphrase. The old one stays valid.
  Before, the call reported success.
* `decodescript` no longer returns `p2sh` for a witness program of version 1 or higher (Taproot, P2MR, MWEB and unknown
  versions). The rules of these versions hold only for native outputs: coins sent to a P2SH address of such a script
  are not protected by them. Do not use an address that an earlier version returned there. Coins that were sent to
  one are not safe: whoever knows the script, for example from its native address, can take them. Nodes do not relay a
  spend of them, so to move them to an ordinary address of your wallet (not to a `fec1z` address before `p2mr` is
  active), give the spend only to a miner that you trust, to put into a block.
* Every PSBT RPC (`decodepsbt`, `analyzepsbt`, `combinepsbt`, `finalizepsbt`, `joinpsbts`, `utxoupdatepsbt`,
  `walletprocesspsbt`) now returns error -22 "TX decode failed Input specifies output index that does not exist:
  iostream error" for a PSBT input that refers to an output its non-witness UTXO does not have.
* For a block or transaction that holds one of the unusual MWEB kernels described under Security Updates, the hex now
  includes the kernel's empty field and `size` grows by one byte per such field; block hashes, txids, kernel IDs,
  `strippedsize`, `vsize` and `weight` do not change.
* `getrawtransaction`, `decoderawtransaction` and `gettransaction` with `verbose`: the `hash` of a transaction with
  MWEB data that is not in a block now covers its MWEB data, so it differs from the value that earlier versions give
  (Litecoin Core). The `wtxid` of `getrawmempool` and `getmempoolentry` leaves the MWEB data out, as before, so it is
  not the same as that `hash`. The txid does not change, nor does the hash of a transaction in a block. The wallet
  keeps the MWEB part of a transaction that it knew before its block, so `gettransaction` shows the new `hash` for it
  also after the block. Nodes of
  different versions announce such a transaction under different hashes, so a node can download it once from every
  peer of the other version that announces it.
* Legacy wallets: `keypoolrefill`, `walletpassphrase` and every key-pool top-up also derive keys of inactive HD chains;
  these keys are not counted in `getwalletinfo` "keypoolsize".
* `getblocktemplate` (Ferrite): when the chain has stood still for more than a day, a node that is started again now
  gives miners a block template, one minute after its start, if it has a peer, has finished importing and reindexing,
  holds at least the minimum chain work and knows of no chain with more work than its own. Before, it answered "is in
  initial sync and waiting for blocks..." until somebody else found a block.
* The RPC server (Bitcoin Core #30675 for the first part): replies above about 20 KB no longer wait about 40 ms on a
  connection that a client keeps open, and each reply is written without copying it, which makes large replies faster
  and lighter on memory. Every reply is the same, byte for byte.

### Checkpoints
Added checkpoints at heights 1,089,000 and 1,149,000; the last checkpoint of v3.3.0 was block 1,000,000. Once a node
has a checkpoint block, it rejects any chain that forks from the known chain below that block's height.
Assumed-valid block and minimum chain work updated to block 1,149,000 (v3.3.0: block 1,046,922). To check these values
on a synced node, run `ferrite-cli getblockhash 1149000`, which should print
`e069fd135be62e4ea0d6108b15608ea6a160f54628c08ebeffa08c38a9313216`, and `ferrite-cli getblockheader` with that hash,
whose `chainwork` should be `0000000000000000000000000000000000000000000000006b235e7d3a3bdd58`.

### Building
ferrite-qt-fext is built by default wherever the GUI and the wallet are built; `--disable-fext-gui` builds without it.
The other programs are built the same way with or without it, and the Windows installer of a build without it holds
them alone, as before. The installer of a build with it is compressed with a dictionary of 64 MiB instead of 8 MiB:
the second GUI program shares most of its code with the first, and so adds only a part of its size. Making that
installer takes about ten times as much memory as the dictionary.

`depends` and `contrib/install_db4.sh` build Berkeley DB with the option `--enable-umrw`, so that a wallet file does not
get data of another wallet file from the same directory. If you build with a Berkeley DB from elsewhere, such as a
package of your system, keep each wallet in a directory of its own (see `doc/build-unix.md`).

`depends` builds Qt 5.9.8 for Windows with newer mingw-w64 headers too, such as those of Ubuntu 24.04. The release is
built on Ubuntu 22.04, as `doc/build-windows.md` describes. The Windows installer of a release needs NSIS 3.12 or later;
the packages of Ubuntu 22.04 and 24.04 are older, and `configure` warns about that.

`depends`, which builds the libraries of the release programs, has these changes:
* ZeroMQ 4.3.4. The `-zmqpub...` options and their messages are the same.
* libevent 2.1.13. Its HTTP server, which answers RPC and REST requests, reads requests more strictly: it refuses a
  request that gives both a `Content-Length` and a `Transfer-Encoding` or more than one `Content-Length`, and it drops
  headers that come after a chunked body.
* SQLite is built without its modules for full-text search, JSON and R-trees. A wallet uses none of them, and wallet
  files stay as they are.
* miniupnpc stops at the end of a router's answer. UPnP stays off by default.

### Documentation
`doc/p2mr.md` is a guide to P2MR outputs for developers: what they protect and what they do not, the rules of a
spend, and how to build and spend P2MR outputs with the RPCs and programs of this release, with a worked example on
regtest.

`doc/opreturn-index.md` describes the index, its options, states and gaps, each call, cursors and reorganisations, a
complete client that follows the chain and the mempool, the safe handling of the bytes, service accounts and what an
operator does when the index fails. `doc/fec-20.md` tells the authors of indexers of FEC-20 tokens how to read the
operations through the node, and sets out the FEC-20 rules, a draft in the convention's repository at the time of this
release, point by point: what the draft decides, what it leaves open, and what the reference reader does.
`contrib/opreturn/fec20_reader.py` is that reader, an example to read and to test against: it follows the rules that
the draft decides and names its own choice for each point that the draft leaves open.

`doc/fext.md` describes ferrite-qt-fext for the people who use it and for those who run it for others: the program and
its data directory, why messages are shown as they are, the index and its switches, pruned nodes and gaps, each banner,
the unconfirmed messages, the list, the count of new messages, search, hiding and muting with their files, the details
window and the transaction view, copying, the CSV export, the keyboard and screen readers, and the known limits.

### Miscellaneous
Version increment
New unit and functional tests for the changes above; GitHub Actions CI runs them, except the test against v3.3.0,
which needs a v3.3.0 program
P2P: with `-debug=net` the node logs `send buffer full for <n>s, disconnecting peer=<id>` when it disconnects a peer
for that reason, and `HEADER ERROR - SIZE` also for messages over 4 MB that may not be that large

P2P: with `-debug=net` the node logs `LARGE MESSAGES TOTAL (<type>, <length> bytes, <received> received), peer=<id>`
when it disconnects a peer because of the total, and
`large message unfinished for <n>s, disconnecting peer=<id>` when it disconnects a peer because of the time limit.

## Future changes
Post-quantum signature schemes, which according to BIP 360 may be needed to protect a spend against short-exposure
attacks, are not part of v4.0.0, and none is scheduled. Each would need a separate soft fork; P2MR leaves room for
such rules in new leaf versions and in the `OP_SUCCESSx` opcodes of tapscript.
Litecoin Core updates

## Mining
[**List of pools and settings**](https://github.com/koh-gt/ferrite-core/wiki/Mining-Pools-List)
Ferrite runs on Scrypt algorithm -compatible with Litecoin/Dogecoin miners
**Scrypt is not an ASIC-resistant algorithm.**
Scrypt ASIC mining is recommended. You can opt to [rent an Scrypt ASIC](https://github.com/koh-gt/ferrite-core/wiki/Rent-an-ASIC-miner).
**Pools should run v4.0.0 now, and before block 1,250,000 at the latest**: its security updates apply at once, without
signalling. Mine with the block version from `getblocktemplate`, so that blocks signal for `coinbasematurity` and
`timewarp` from block 1,250,000 and for `p2mr` from block 1,300,000. Once `coinbasematurity` is active, pay-out
software must let a new coinbase reach 100 confirmations before it spends it. `getblocktemplate` still accepts
`{"rules": ["segwit"]}`; as before, the template always carries the MWEB block, and pools must include it in the
blocks they mine.

## Other notes (on v1, v2 wallets before _13 Apr 2022_).
### All versions of Ferrite Core **wallets** will maintain backwards compatibility
> At height 250,000 all Ferrite will be split into 1 Ferrite (FEC) and 1 Ferrite Classic (FECC). v1.x.x and v2.x.x will only be able to spend the FECC portion, while v3+ will only be able to spend the FEC portion.
Do not be alarmed if coins sent through v1.x.x and v2.x.x (Ferrite Classic) do not appear in your v3+ (Ferrite) balance - your Ferrite balance is unchanged.
Coins sent to Ferrite Classic through Ferrite will not show up, but are not lost. Ferrite Classic users need to copy their wallet to a v3+ Ferrite Core client to be able to access the coins.
One can attempt to run both Ferrite Classic and Ferrite after Ferrite Classic is launched. Ferrite Classic may encounter hashrate instability.


* Windows and Linux builds compiled on Ubuntu Linux by kohgt
Uploaded on <date>.

## What's Changed
* security and stability fixes for v3.3.0 in https://github.com/koh-gt/ferrite-core/pull/67
* v4.0.0 in https://github.com/koh-gt/ferrite-core/pull/68
* soft forks in https://github.com/koh-gt/ferrite-core/pull/69
* network changes in https://github.com/koh-gt/ferrite-core/pull/70
* wallet, RPC and network fixes in https://github.com/koh-gt/ferrite-core/pull/71
* the OP_RETURN index and ferrite-qt-fext in https://github.com/koh-gt/ferrite-core/pull/72
* security fixes with Litecoin Core's fixes of December 2026, a faster first synchronisation and many smaller fixes
  (#81 to #97) in https://github.com/koh-gt/ferrite-core/pull/98
* the block time rule on mainnet in https://github.com/koh-gt/ferrite-core/pull/99
* the last corrections (#100 and #101) in https://github.com/koh-gt/ferrite-core/pull/101
* constant-time corrections of the signing library in https://github.com/koh-gt/ferrite-core/pull/106
* corrections of the wallet files (#102 and #107) in https://github.com/koh-gt/ferrite-core/pull/102
* the address types of the Receive tab and the P2MR addresses of the wallet (#103, #104, #109 and #111) in
  https://github.com/koh-gt/ferrite-core/pull/104
* checks of the addresses that a watch-only wallet gives out (#108 and #112) in
  https://github.com/koh-gt/ferrite-core/pull/112
* sending messages from the FEXT tab (#105 and #110) in https://github.com/koh-gt/ferrite-core/pull/105
* faster drawing of messages in the FEXT tab in https://github.com/koh-gt/ferrite-core/pull/113
* the fee and the coins of a FEXT message, the order of the FEXT list and public notes of payments (#115 and #116) in
  https://github.com/koh-gt/ferrite-core/pull/116
* permissions of Tor peers in https://github.com/koh-gt/ferrite-core/pull/118
* limits of `-maxmempool` (#119 and #127) and positions in the block files in
  https://github.com/koh-gt/ferrite-core/pull/119
* the size of debug.log in https://github.com/koh-gt/ferrite-core/pull/120
* orphan transactions in https://github.com/koh-gt/ferrite-core/pull/121
* compact blocks from up to three peers in https://github.com/koh-gt/ferrite-core/pull/122
* the work of a header chain in https://github.com/koh-gt/ferrite-core/pull/123
* signature and script checks in https://github.com/koh-gt/ferrite-core/pull/124
* the libraries of the release programs in https://github.com/koh-gt/ferrite-core/pull/125
* wallet files, payment links and waiting for connections in https://github.com/koh-gt/ferrite-core/pull/126

**Full Changelog**: https://github.com/koh-gt/ferrite-core/compare/v3.3.0...v4.0.0
