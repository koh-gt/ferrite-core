<!-- The soft-fork sections of the v4.0.0 release notes: they go under "Changes in v4.0.0", and the last two parts
     under "Future changes" and "Mining", of doc/ferrite-release-notes/release-notes-4.0.0.md.
     To complete at the release candidate; a comment marks each place:
     - the estimated dates of blocks 1,250,000, 1,270,200, 1,300,000 and 1,320,200 ("Soft forks");
     - the count and the height of the census of witness version 2 outputs on mainnet ("P2MR outputs");
     - the testnet sentence ("Testnet and regtest"), if testnet gets start heights;
     - the call to pools ("Mining");
     - in doc/p2mr.md, the three testnet sentences (if testnet gets start heights) and the two links to this file,
       which must point to the joined release notes. -->

### Soft forks
v4.0.0 contains three soft forks. Miners switch each of them on by signalling with a version bit, as for the
`mwebkernel` soft fork of v3.3.0. Until a soft fork is active, none of its rules apply. Once it is active, its rules
only refuse what was valid before.

| Soft fork | What it does | Version bit | Signalling from block (mainnet) | First block under the rules, at the earliest |
|-|-|-|-|-|
| `coinbasematurity` | a coinbase output created under the rule can be spent only 100 blocks after its block, instead of 10 | 7 | 1,250,000 | 1,270,200 |
| `p2mr` | Pay to Merkle Root outputs (BIP 360): witness version 2 outputs that commit to a tree of scripts and have no key path | 6 | 1,300,000 | 1,320,200 |
| `timewarp` | a block time rule, not scheduled in this release (see below) | 8 | not scheduled | |

<!-- Release candidate: the four dates, from the block spacing observed then. -->
At the block spacing observed when this release was made, block 1,250,000 is expected around `<date>`, block
1,270,200 around `<date>`, block 1,300,000 around `<date>` and block 1,320,200 around `<date>`.

How activation works on mainnet:
* Blocks signal in windows of 40 blocks. A window in which 39 or more blocks set the bit locks the soft fork in; a
  window with two or more blocks that do not set it does not.
* A soft fork that is locked in stays locked in for 504 windows (20,160 blocks, two weeks of 60-second blocks)
  before its rules apply, so that nodes and miners have time to upgrade between lock-in and the first block under
  the new rules. If all 40 blocks from block 1,250,000 to 1,250,039 signal for `coinbasematurity`, it is locked in
  from block 1,250,040 and its rule applies from block 1,270,200; the same for `p2mr` gives block 1,320,200.
* Signalling has no deadline in practice: without signalling, a soft fork would lock in only at its timeout height,
  about two centuries away, as for the earlier soft forks.
* `getblockchaininfo` lists `coinbasematurity` and `p2mr` under `softforks`. While a soft fork is locked in, it shows
  `activation_height`, the height of the first block under its rules.

v4.0.0 keeps signalling for the `mwebkernel` soft fork of v3.3.0 (bit 5, from block 1,250,000, one locked-in
window), unchanged.

#### Miners and pools
The coinbase maturity rule is the one most likely to cost a pool that has not upgraded its blocks. Check these
points before block 1,250,000:
* **Upgrade before block 1,250,000.** From that block templates signal for `coinbasematurity`, next to
  `mwebkernel`.
* **Take `version` from `getblocktemplate`.** From block 1,250,000 templates set bit 7, from block 1,300,000 also
  bit 6, while the soft fork is started or locked in, also for clients that do not name the new rules; the names are
  listed under `vbavailable` meanwhile and under `rules` once active. A pool that sets its own block version does not
  signal, and a window locks in only if at most one of its 40 blocks does not signal. Bits 5 to 8 lie outside bits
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
  cannot check either new rule.
* **Warnings of older versions.** An older node logs `Warning: unknown new rules activated (versionbit 7)` (bit 6
  for `p2mr`) from the block that completes the window that locks the soft fork in, and shows the warning in the
  `warnings` field of `getblockchaininfo` and `getnetworkinfo` and in ferrite-qt one window (40 blocks) later.
  Older versions do not know about the 504 locked-in windows: the warning appears about two weeks before the rule
  applies, while v4.0.0 shows the soft fork as `locked_in` with its `activation_height`. Upgrade when you see it.
* **Monitoring.** `ferrite-cli getblockchaininfo` shows, under `softforks`, `coinbasematurity` and `p2mr` with the
  status `defined`, then `started` with `statistics` (the number of signalling blocks of the current window in
  `count`, and `possible`), then `locked_in` with `activation_height`, then `active` with `height`.
* **Block times.** Nothing to do in this release: the block time rule is not scheduled (see below).

#### Exchanges and services
* Do not pay to, and do not accept deposits to, `fec1z` addresses (witness version 2) before `p2mr` is active
  (`"active": true` under `softforks`, `p2mr` of `getblockchaininfo`): anyone can spend such outputs until then. The
  wallet of v4.0.0 refuses to pay to them; wallets of earlier versions and other software pay to them without a
  warning.
* Once `p2mr` is active, a P2MR output can be spent only by a valid P2MR spend, which runs the leaf script it
  reveals, also when the tree has a single leaf: such a tree is as safe as its leaf. Use a new P2MR address for every
  payment you receive (see "P2MR outputs"). The wallet of this release does not create P2MR addresses.
  `doc/p2mr.md` explains how to build and spend P2MR outputs and what they do and do not protect.
* If your service credits or forwards coinbase outputs, for example pay-outs made straight from coinbases: once
  `coinbasematurity` is active, a coinbase created under the rule cannot be spent before it is 100 blocks deep, and
  a payment that spends it earlier is refused.
* Upgrade the nodes that check deposits before block 1,250,000. An older node cannot check the new rules and can,
  for a few blocks, follow a block that upgraded nodes refuse.

#### Wallet users
* Until `p2mr` is active, the wallet refuses to pay to a `fec1z` address (witness version 2), to use one as the
  change address, or to peg out to one from MWEB, with the message "Witness version 2 outputs can be spent by anyone
  until the p2mr soft fork is active". The send dialog of ferrite-qt shows it. Once `p2mr` is active, the wallet
  pays to such addresses; it does not create them.
* Once `coinbasematurity` is active, coinbase rewards created under the rule show as immature until they have 101
  confirmations (11 before), in the balances, the transaction list, `listunspent` and coin selection.
* Nothing else changes for wallets. The wallet creates the same address types as before, none of them a P2MR
  address, so the coins in your wallet are exactly as exposed as they were. This release does not make them safe
  against computers that could derive a private key from a public key.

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
Ferrite Core 4.0.0 checks every block it connects against the new rules. It does not go back over blocks
that an earlier version connected. If an earlier version was still running on your data directory after
the p2mr or the coinbasematurity soft fork became active, the blocks it connected from then on were never
checked against the new rules. Ferrite Core 4.0.0 notices this each time it starts, and says:

    Warning: an older version was used on this data directory after a soft fork became active (p2mr).
    The blocks it accepted were not checked against the new rules, so this node may be on a chain that
    other nodes reject, and blocks mined on such a chain are lost. Restart once with -reindex.

The warning is written to debug.log, appears in the "warnings" field of getnetworkinfo, getblockchaininfo
and getmininginfo, and is shown in the alert label at the top of the Overview page of ferrite-qt and in its
node window; while no wallet is loaded, the main window of ferrite-qt has no Overview page and shows nothing.
The "warnings" field shows one warning at a time: while this warning stands, it is the one shown, unless a
warning about a fork of the chain is set. debug.log also names the heights of the blocks concerned.

What to do: restart once with -reindex:

    ferrited -reindex        (or: ferrite-qt -reindex)

-reindex rebuilds the block index and the chain state from the block files on disk and checks every block
again. It takes about as long as a first synchronisation without the download. Wallets and settings are
not changed; until it has finished, balances and confirmations reflect only the part of the chain
processed so far. On a pruned node -reindex deletes the block files and downloads the whole chain again.
A -reindex that is stopped continues at the next start; after a crash or a power loss it may have to be
started again. For these two soft forks -reindex-chainstate is enough as well and is faster, but a pruned
node must use -reindex: a node in prune mode refuses to start with -reindex-chainstate.

If Ferrite Core 4.0.0 shows no such warning, there is nothing to do. A node that was upgraded before the
soft fork became active never shows it.

What the warning does not do:
- It does not check the blocks again and it does not change the chain. Until you restart with `-reindex`, the
  node keeps the chain it has.
- It does not say that a block is invalid. It says that some blocks were never checked against the new rules by
  this node. Usually they are all valid, and `-reindex` ends on the same chain.
- It does not stop the node, the wallet or mining. A miner should not mine on a node that shows it.
- It is worked out when the node starts. It does not go away while the node runs, and it comes back at every
  start until the blocks have been checked.
- It covers the soft forks that are new in 4.0.0, `p2mr` and `coinbasematurity`. It does not cover the
  `mwebkernel` soft fork of 3.3.0: a data directory that a version older than 3.3.0 used after that soft fork
  became active gets no warning.
- If an older version is started on the data directory again later, the blocks it connects are not checked
  either, and 4.0.0 warns again.

#### P2MR outputs (BIP 360)
`p2mr` implements
[BIP 360](https://github.com/bitcoin/bips/blob/c1adae92e056679a24d0849d46a9909e5f3cbf93/bip-0360.mediawiki),
version 0.13.0. A P2MR output is a native SegWit output of witness version 2 whose 32-byte program is the Merkle root
of a tree of scripts, built as in Taproot but with no key path: every spend reveals one leaf script and its Merkle
path, and the leaf script is run. The leaves are tapscript (leaf version 0xc0), unchanged from Taproot. Addresses
start with `fec1z` (testnet `tfec1z`, regtest `rfec1z`), and RPC results show such outputs with the new type
`witness_v2_p2mr`. Versions 0.12.0 and 0.12.1 of the BIP let a spend of a tree whose only leaf is its root (depth
zero) succeed without running that leaf; version 0.13.0, and this release, run it like any other.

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
  * Coins in other outputs are not changed. v4.0.0 moves no coins, and the wallet creates the same address types as
    before. An address of those types that has never been spent from (`fec1q`, P2PKH, P2SH) also shows only a hash
    of its key or script; an address that has been spent from, and every Taproot output, shows the key.
  * Further script rules, such as new signature schemes, would be separate soft forks, and none is scheduled. The
    leaves of a P2MR output are fixed when it is created: coins in a P2MR output made today would have to be moved
    again to use such a rule.

  `doc/p2mr.md` has the details and a worked example.
* **Which outputs.** Once `p2mr` is active, its rules apply to every output `OP_2 <32 bytes>` (witness version 2 with
  a 32-byte program), also to outputs created before activation: such an output can then be spent only by a valid
  P2MR spend. Until then anyone can spend these outputs.
  <!-- Release candidate: the result of the census, or "found none". -->
  On mainnet, `contrib/devtools/p2mr_census.py` found `<number>` such unspent outputs at block `<height>`.
* **Relay.** Until `p2mr` is active for the next block, spends of P2MR outputs are not relayed
  (`bad-txns-nonstandard-inputs`), as before; payments to P2MR outputs are. Once it is active, nodes relay and mine
  valid spends through a leaf of version 0xc0 at depth 1 or more. They do not relay, though blocks may contain,
  spends at depth zero (a tree whose only leaf is its root, whatever the leaf version), spends with an annex or with
  an initial stack element of more than 80 bytes in a leaf of version 0xc0, spends through a leaf of another version
  at any depth, and spends that run an `OP_SUCCESSx` opcode or use a public key of unknown type. Nodes that do not
  require standard transactions (testnet) relay valid spends through a leaf of version 0xc0 before activation too,
  and refuse invalid ones.
* **libbitcoinconsensus does not verify P2MR spends.** `bitcoinconsensus_verify_script` has no flag for the P2MR rules
  and treats a spend of a P2MR output as valid whatever its witness, as before.
* **Older versions** show P2MR outputs as `witness_unknown`, do not relay or mine spends of them, and accept such
  spends in blocks without checking them.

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

#### Block time rule (not scheduled)
v4.0.0 also contains a block time rule, the deployment `timewarp` (bit 8): once it is active for a block at height 24
or more, the block's time must be at least 480 seconds after the time of the block 23 below it. The rule tightens the
block timestamps the difficulty calculation uses; the limit of two hours into the future is unchanged. It is built
and tested, but it is scheduled on no network in this release: it is never active on mainnet or testnet, templates
do not set its bit and `getblockchaininfo` does not list it. Regtest can switch it on with `-vbparams`. Scheduling
it would need a later release; in this release there is nothing to do for it.

#### Testnet and regtest
<!-- Release candidate: replace by the testnet start heights if they are set. -->
The soft forks are not scheduled on testnet yet.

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
* `getblockchaininfo` (and REST `/rest/chaininfo.json`): `softforks` lists `p2mr` and `coinbasematurity` after
  `mwebkernel`; `timewarp` appears only where it is scheduled (on regtest with `-vbparams`). Every soft fork that is
  locked in, `mwebkernel` included, shows `activation_height`; the help text describes it: "height of the first
  block at which the rules are enforced (only for "locked_in" status)".
* `getblocktemplate`: while `coinbasematurity` or `p2mr` is started or locked in, `version` has bit 7 (0x80) or bit 6
  (0x40) set and `vbavailable` lists `"coinbasematurity": 7` or `"p2mr": 6`, also for clients that request only
  `segwit`; once active, the name is listed under `rules`, without `!`, so clients need not know the rules. The help
  texts of `mintime` and `curtime` gain a sentence: "Once the timewarp rules are active, also at least 480 seconds
  after the time of the block 23 below the next block." and "Once the timewarp rules are active, at least mintime, so
  it can be ahead of the node's clock."
* Output type `witness_v2_p2mr` for `OP_2 <32 bytes>`, in place of `witness_unknown`, in every result that describes
  a script: `decodescript`, `decoderawtransaction`, `getrawtransaction`, `getblock`, `gettxout`, `gettransaction`,
  `decodepsbt`, the REST interface and `ferrite-tx -json`; and in the `script` field of `getaddressinfo` for a P2SH or
  P2WSH address whose known script is such an output. Other witness version 2 programs keep `witness_unknown`. The
  help of `decodescript` lists the new type after `witness_v1_taproot`.
* `testmempoolaccept`, `sendrawtransaction`: spends of P2MR outputs are refused with `bad-txns-nonstandard-inputs`
  until `p2mr` is active for the next block. Once it is, valid spends are accepted within the relay limits above;
  spends at depth zero, with an annex or with an initial stack element of more than 80 bytes are refused with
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
* Wallet: until `p2mr` is active, the wallet refuses to create an output of witness version 2, with "Witness version
  2 outputs can be spent by anyone until the p2mr soft fork is active": `sendtoaddress` and `sendmany` with error -6;
  `send`, `fundrawtransaction` and `walletcreatefundedpsbt` with error -4, also when such an address is given as
  `change_address` (or `changeAddress` for the last two) and no change output is needed; `bumpfee` and `psbtbumpfee`
  with error -4, after "Unable to create transaction. ". `createrawtransaction`, `createpsbt`,
  `sendrawtransaction`, the signing RPCs, `generatetoaddress` and `ferrite-tx` are not affected.
* Wallet: once `coinbasematurity` is active, a coinbase created under the rule is immature until 101 confirmations in
  `getbalance`, `getbalances` (`immature`), `getwalletinfo` (`immature_balance`), `listunspent`, coin selection and
  the categories of `listtransactions`, `listwallettransactions`, `listsinceblock` and `gettransaction`, whose help
  now reads: "generate" means "Coinbase transactions received with more than 10 confirmations, or more than 100 for a
  coinbase at or above the activation height of the coinbasematurity deployment." and "immature" "Coinbase
  transactions received with fewer confirmations." (before: more than 100, and 100 or fewer).
* Signing (Bitcoin Core #21365): `signrawtransactionwithkey`, `signrawtransactionwithwallet` and `ferrite-tx sign` keep
  the witness of a native Taproot or P2MR input, which they cannot sign, byte for byte, and check it: the input is
  complete when the witness is valid. A signature can be checked only when every output the transaction spends is known
  with its amount: when another output that the transaction spends is not known, the input reports "unknown error". When
  such an input with a witness has no amount, the call fails with error -3 "Missing amount for CTxOut(...)", as for any
  input with a witness. `combinerawtransaction` keeps, for a native Taproot or P2MR input, the first witness that one of
  the given transactions has. `walletprocesspsbt` and `finalizepsbt` add the `witness_utxo` of a native Taproot or P2MR
  input that comes with its previous transaction only.
* With `timewarp` active, which in this release is possible only on regtest: the miner, the `curtime` of
  `getblocktemplate` and the generate RPCs use the later of the earliest valid time and the node's clock, and
  `mintime` is the earliest valid time; `submitblock`, `submitheader` (error -25) and block proposals refuse an
  earlier block with `time-timewarp-span`, without penalty for the peer that sends it; while no time is valid yet,
  templates and the generate RPCs fail with error -1 "CreateNewBlock: TestBlockValidity failed: time-too-new, block
  timestamp too far in the future".
* `-vbparams` (regtest only): the sixth field and the default heights described under "Testnet and regtest"; its help
  text now reads "Use given start/end times, start/end block heights and number of locked-in periods (default: 1) for
  specified version bits deployment (regtest-only)".
* `-reindex-chainstate` together with `-prune` (Bitcoin Core #24626): refused at start, as described under "Node
  operators"; the option's help text is unchanged.
* `warnings` of `getblockchaininfo`, `getnetworkinfo` and `getmininginfo`: can show the warning described under
  "Upgrading after a soft fork has become active".
* Older versions (not v4.0.0) show "Warning: unknown new rules activated (versionbit N)" for bits 6 and 7, as
  described under "Miners and pools".

## Future changes
The block time rule (`timewarp`) is scheduled on no network in this release; scheduling it would need a later
release.
Post-quantum signature schemes, which according to BIP 360 may be needed to protect a spend against short-exposure
attacks, are not part of v4.0.0, and none is scheduled. Each would need a separate soft fork; P2MR leaves room for
such rules in new leaf versions and in the `OP_SUCCESSx` opcodes of tapscript.

## Mining
<!-- Release candidate: this replaces the call to pools in bold of the previous release notes' "Mining" part. -->
**Pools should run v4.0.0 before block 1,250,000.** Mine with the block version from `getblocktemplate`, so that
blocks signal for `coinbasematurity` from block 1,250,000 and for `p2mr` from block 1,300,000. Once
`coinbasematurity` is active, pay-out software must let a new coinbase reach 100 confirmations before it spends it.
