# P2MR outputs (BIP 360): a guide for developers

Ferrite Core v4.0.0 implements Pay to Merkle Root (P2MR) outputs, as specified by
[BIP 360](https://github.com/bitcoin/bips/blob/0920e60638546bbb982dd5f2b7ad21a9f4617ea6/bip-0360.mediawiki)
version 0.13.0, through the soft fork `p2mr`. This guide is for developers who know how Bitcoin transactions,
SegWit and Taproot script paths work and who have not read BIP 360. It explains what a P2MR output is, what it
protects and what it does not, from when it is safe to use, which rules a spend must follow, and how to build and
spend P2MR outputs with the RPCs and programs of this release. A worked example on regtest shows every step with
real values.

What the soft fork means for miners, pools, exchanges and node operators is in the release notes:
[release-notes-4.0.0.md](ferrite-release-notes/release-notes-4.0.0.md).

## In short

- A P2MR output is `OP_2 <32 bytes>`: a native SegWit output of witness version 2 whose 32-byte program is the
  Merkle root of a tree of scripts, built as in Taproot (BIP 341). There is no key path. Addresses start with
  `fec1z` (testnet `tfec1z`, regtest `rfec1z`).
- The output contains no public key. A public key in a leaf script is published only when that leaf is spent. In
  the terms of BIP 360, P2MR outputs resist long-exposure attacks, not short-exposure attacks (see below).
- The leaf scripts of this release are tapscript (BIP 342), with the same Schnorr signatures as Taproot. There is
  no post-quantum signature scheme in v4.0.0.
- Use each P2MR address for one payment only.
- On mainnet the rules apply from block 1,320,200 at the earliest. Until they apply, anyone can spend a P2MR
  output. Do not pay to a P2MR address before `getblockchaininfo` shows `p2mr` as active.
- Every spend runs the leaf it reveals, also in a tree with a single leaf: such a tree is as safe as its leaf. (BIP 360
  versions 0.12.0 and 0.12.1 let anyone spend a tree with a single leaf; version 0.13.0 and this release do not.)
- Once the rules have applied to 10 blocks, the wallet gives out P2MR addresses of its own, with `getnewaddress "" p2mr`
  or on the Receive tab, and spends what they receive (see [P2MR addresses of the
  wallet](#p2mr-addresses-of-the-wallet)). Each has a tree with one leaf, which holds a key of the wallet. The wallet
  cannot sign for other trees: build and spend those as the worked example below does.

## What a P2MR output is

### The output and its address

The scriptPubKey has 34 bytes: `OP_2` (0x52), a push of 32 bytes (0x20) and the 32-byte Merkle root of a script
tree.

```
52 20 <32-byte Merkle root>
```

Only this exact form is a P2MR output: a native output (not wrapped in P2SH) of witness version 2 with a program of
exactly 32 bytes. Witness version 2 programs of other lengths, and `OP_2 <32 bytes>` used as a P2SH redeem script,
are not P2MR outputs, and the soft fork does not change them.

Addresses are Bech32m (BIP 350), like Taproot addresses; witness version 2 is the letter `z` after the `1`:

| Network | Address prefix |
|---|---|
| mainnet | `fec1z` |
| testnet | `tfec1z` |
| regtest | `rfec1z` |

RPC results give such an output the type `witness_v2_p2mr`, for example in `decodescript`,
`decoderawtransaction`, `getrawtransaction`, `getblock` and `gettxout`. Other witness version 2 programs keep the
type `witness_unknown`, and versions before v4.0.0 show `witness_unknown` for P2MR outputs too.

### The script tree

The tree is built exactly as a Taproot script tree (BIP 341). Write `hash_T(x)` for the tagged hash of BIP 340,
`SHA256(SHA256(T) || SHA256(T) || x)`.

- Every leaf is a script with a leaf version. Its leaf hash is
  `hash_TapLeaf(leaf_version || compact_size(length of script) || script)`.
- Two nodes are joined into their parent with `hash_TapBranch(a || b)`, where `a` is the smaller of the two 32-byte
  hashes, compared byte by byte.
- The hash at the top of the tree is the Merkle root, and the Merkle root is the witness program.

Unlike Taproot, the root is not combined with an internal public key: there is no internal key, no tweak and
therefore no key path. Every spend of a P2MR output goes through one of its leaves.

Leaf version 0xc0 is tapscript (BIP 342), the script language of Taproot script paths: `OP_CHECKSIG` and
`OP_CHECKSIGADD` with 32-byte x-only public keys and Schnorr signatures (BIP 340), no `OP_CHECKMULTISIG`, and the
opcodes `OP_SUCCESSx` that BIP 342 keeps for later upgrades. P2MR in v4.0.0 adds no leaf version and no opcode.

### The witness of a spend

A spend reveals one leaf. Its witness holds, from first to last element:

1. the initial stack of the leaf script, for example a signature;
2. the leaf script;
3. the control block: one byte, the leaf version with its lowest bit set (`0xc1` for tapscript), then the Merkle
   path, which is the 32-byte hash of every sibling on the way from the leaf up to the root: `32 * m` bytes for a
   leaf at depth `m`, where `m` is 0 to 128;
4. optionally an annex, a last element that starts with the byte 0x50, as in Taproot. Annexes are not relayed.

The control block is 32 bytes shorter than Taproot's, because there is no internal key to carry, and its lowest
bit is always 1.

## What P2MR protects, and what it does not

BIP 360 is about someone who can derive a private key from its public key: the BIP has in mind large quantum
computers, which may or may not ever exist, and future attacks on the elliptic curve cryptography of Bitcoin's
signatures. It names two attacks:

- A *long-exposure attack* works on a public key that is on the chain, for as long as coins can still be spent with it.
  A Taproot output, for example, contains a public key from the moment it is created until it is spent, and someone able
  to derive private keys has all that time to do it.
- A *short-exposure attack* works on a public key while the spend that published it waits for confirmation: someone
  has to derive the private key and get a competing transaction confirmed within that short time.

P2MR outputs resist long-exposure attacks. They do not resist short-exposure attacks.

**What it protects.** A P2MR output contains only a hash of its scripts. While it is unspent, neither the output nor
its address reveals a public key. When it is spent, only the leaf that is used is published; the other leaves stay
hidden behind their hashes. The BIP itself says that P2MR outputs are only resistant to "long exposure attacks" on
elliptic curve cryptography.

This is not a new property. An output that holds only the hash of a key or of a script (P2PKH, P2SH, and the `fec1q`
outputs P2WPKH and P2WSH) shows no public key either until it is spent, and BIP 360 lists these types beside P2MR.
What P2MR adds is this property for script trees and tapscript, which so far only Taproot outputs offer, and a
Taproot output shows a public key.

**What it does not protect.**

- *The spend.* The leaves of this release check signatures with the existing opcodes: Schnorr signatures over the
  secp256k1 curve, the same as in Taproot. There is no post-quantum signature scheme in v4.0.0. Spending a leaf
  such as `<public key> OP_CHECKSIG` publishes that key, and from then on it is as exposed as any key that has
  signed a transaction. The key is public from the moment the spend is sent to the network, whether or not it
  confirms: a spend that is dropped and never confirms leaves the coins in an output whose key is known. P2MR does
  not protect a spend while it waits for confirmation; that is the short-exposure attack.
- *Keys and addresses used more than once.* The protection holds only for keys that have not been published
  anywhere else: not used in another output, not used for another signature, not part of an extended public key
  (xpub) or a descriptor that others have seen. Use each key in one output only, and each P2MR address for one
  payment only: once any output of an address has been spent, the key of the leaf that was used is public, and
  every other output paid to that address, earlier or later, is exposed while it stays unspent.
- *Coins in other outputs.* The soft fork changes nothing for outputs of other types. Coins stay where they are until
  their owners move them; the wallet of this release does not move them on its own.
- *Outputs before activation.* Anyone can spend them until the rules apply; see
  [Activation](#activation-and-why-outputs-are-unsafe-before-it).
- *Privacy.* The Merkle root is a hash, not encryption. Amounts and addresses are public as for any output, and a
  spend publishes its leaf, the hashes on its Merkle path and with them the depth of the leaf.

**What this means for a holder.** Coins in a P2MR output whose leaves are `<public key> OP_CHECKSIG` keep those keys
off the chain until they are spent. Spending them is protected exactly as a Taproot script path spend is: by a
Schnorr signature. If computers that derive private keys from public keys ever become fast enough to do it while a
transaction waits for confirmation, P2MR as it is in this release does not stop them.

**What is not in this release.** Signature schemes meant to resist quantum computers ("post-quantum" signatures) would
need further script rules, for example a new opcode in place of one of the `OP_SUCCESSx` opcodes, or a new leaf
version. Each would be a separate soft fork. None is part of v4.0.0, and none is scheduled. The leaves of an output
are fixed when the output is created, so coins in a P2MR output made today would have to be moved to a new output to
use such a rule.

## Activation, and why outputs are unsafe before it

<!-- Release candidate: if testnet gets start heights, change the testnet row of this table, the testnet paragraph
     at the end of this section and the testnet line under "Limits and pitfalls". -->
| Network | Signalling | First block under the rules |
|---|---|---|
| mainnet | version bit 6, from block 1,300,000; a window of 40 blocks locks the rules in when 39 of them signal | 1,320,200 at the earliest: after lock-in the rules wait 504 windows (20,160 blocks, two weeks of 60-second blocks) |
| testnet | not scheduled in this release | none |
| regtest | only with `-vbparams`, see the [worked example](#worked-example-on-regtest) | as given |

`getblockchaininfo` shows the state under `softforks`, `p2mr`: `defined` until signalling starts, `started` with
the signalling statistics, `locked_in` with `activation_height`, the first block under the rules, and `active` with
`height`. `"active": true` means that the rules apply to the mempool and to the next block.

On regtest, `-vbparams=p2mr:0:0:144:99999999:3` lets blocks signal from block 144 and keeps the deployment locked in for
three windows of 144 blocks, as on mainnet with smaller numbers: it is locked in from block 288 when at least 108 of the
blocks 144 to 287 signal, and its rules apply from block 720. To mine past block 431 with the generate RPCs, also give
`-vbparams=mweb:-2:0`, which switches MWEB off: the block that starts MWEB on regtest needs a peg-in, which these RPCs
do not make.

**Before the rules apply, a P2MR output has no protection at all.** Nodes do not check how it is spent, so a spend
with any witness is valid in a block and any miner can take the coins. Nodes that require standard transactions,
the default on mainnet, do not relay such spends, but that is relay policy, not a rule: a miner can include one
in a block. Once the rules apply, they apply to every P2MR output, whenever it was created: an output created
before activation is protected from then on, provided nobody spent it first.

So, until `p2mr` is active, and for the first 10 blocks after that, because a short reorganisation can still replace the
last block without the rules:

- do not pay to P2MR addresses, and do not publish one;
- the wallet of v4.0.0 gives out no P2MR address, neither for receiving nor for change (see
  [P2MR addresses of the wallet](#p2mr-addresses-of-the-wallet));
- the wallet of v4.0.0 refuses to pay to any witness version 2 address, or to use one as a change address. On a
  regtest node without `-vbparams`, with a wallet loaded (an empty one is enough):

  ```
  $ ferrited -regtest -daemon
  $ ferrite-cli -regtest createwallet example
  {
    "name": "example",
    "warning": ""
  }
  $ ferrite-cli -regtest sendtoaddress rfec1zushptphcvfuge47v04assyry9q7wy5kryztffr6f8dxkl8pl07fqta4rvk 1
  error code: -6
  error message:
  Witness version 2 outputs can be spent by anyone until the p2mr soft fork is active. The wallet pays to them once it has been active for 10 blocks
  $ ferrite-cli -regtest stop
  Ferrite Core stopping
  ```

  The worked example below needs an empty regtest data directory: afterwards, delete the `regtest` directory that
  this node made, or give this node and its commands `-datadir=` with a directory of their own;

- wallets of earlier versions, and other software, accept `fec1z` addresses and pay to them;
- `createrawtransaction`, `sendrawtransaction` and `generatetoaddress` do not check: they pay such addresses.

After 10 active blocks the wallet accepts witness version 2 destinations only with a 32-byte program.
This applies to payments, change, MWEB peg-outs and fee bumps. A valid `fec1z` prefix alone does not
establish that the destination has P2MR protection.

<!-- Release candidate: change if testnet gets start heights. -->
On testnet the soft fork is not scheduled, so the rules never apply there and anyone can spend a P2MR output.
Testnet nodes do not require standard transactions and relay valid P2MR spends anyway (see
[Relay policy](#relay-policy)). Try P2MR on regtest.

## The rules of a spend

Once the rules apply, a spend of a P2MR output is valid only if, in the order of BIP 360:

1. The witness has at least two elements. With exactly two, the last one must not start with 0x50.
2. With three or more elements, a last element that starts with 0x50 is the annex: it is removed, and the
   signature message covers it.
3. The last remaining element is the control block, the one before it the leaf script; the elements before the
   script are the initial stack.
4. The control block has `1 + 32 * m` bytes for an `m` from 0 to 128.
5. The lowest bit of its first byte is 1. The leaf version is the first byte with that bit cleared.
6. The leaf hash of the script and leaf version, joined with each hash of the Merkle path in turn, gives the
   witness program.
7. With leaf version 0xc0 the script runs as tapscript on the initial stack, with the signature message of BIP 341
   and BIP 342, exactly as in a Taproot script path spend; its result is the result of the spend. This holds at
   every depth, also at depth zero (see [Depth zero](#depth-zero)).
8. With any other leaf version the spend succeeds without running the script.

The script errors for the steps that fail:

| Failure | Script error |
|---|---|
| no witness | `Witness program was passed an empty witness` |
| one element, or two of which the last starts with 0x50 | `P2MR witness must contain a script and a control block` |
| a control block of the wrong length | `Invalid P2MR control block size` |
| the lowest bit of the control byte is 0 | `P2MR control block must have its lowest bit set` |
| the root is not the witness program | `Witness program hash mismatch` |
| the tapscript fails | the tapscript error, as for Taproot, for example `Invalid Schnorr signature` |

`testmempoolaccept` and `sendrawtransaction` report a script error as `non-mandatory-script-verify-flag (<error>)`,
or report `bad-witness-nonstandard` when the relay checks of the witness find the problem first. A block with such a
spend is invalid; `submitblock` reports `block-validation-failed` when the node checks scripts in its script check
threads (the default with more than one core), and `non-mandatory-script-verify-flag (<error>)` with `-par=1`.

### The signature message

A signature in a 0xc0 leaf signs the message of BIP 342, unchanged: the BIP 341 signature message with `ext_flag` 1,
followed by the leaf hash of the leaf being spent, the key version 0x00 and the position of the last executed
`OP_CODESEPARATOR` (0xffffffff when there is none). It commits to the amount and the scriptPubKey of every output that
the transaction spends, so whoever signs needs all of them, and a signature made for a P2MR output (scriptPubKey
`OP_2 <root>`) is not valid for a Taproot output with the same leaf. With `SIGHASH_DEFAULT` the signature has 64 bytes;
with another sighash type its byte follows.

### Depth zero

A tree whose only leaf is the root has depth zero: the leaf hash is the witness program, and the control block is
the single control byte. Its leaf is run like a leaf at any other depth, with the same signature message (whose leaf
hash is here the witness program), the same limits and the same treatment of an annex. **A tree with a single leaf is
as safe as that leaf**: a leaf `<public key> OP_CHECKSIG` can be spent only with a signature of that key, as tree 2
of the [worked example](#worked-example-on-regtest) shows.

Versions 0.12.0 and 0.12.1 of BIP 360 let a spend at depth zero succeed without running its leaf, so that anyone who
knew the leaf could spend such an output. Version 0.13.0 removed that exception. Ferrite Core follows version 0.13.0,
and no release of Ferrite Core has the earlier rule.

A spend through the only leaf of a tree shows that the tree has no other leaf, while a tree of two or more leaves
keeps the leaves that are not used hidden. For this reason BIP 360 allows wallet and relay policy to discourage trees
with a single leaf, without changing what is valid. Ferrite Core v4.0.0 relays spends at depth zero within the
same limits as any other spend (see [Relay policy](#relay-policy)).

### Leaf versions other than 0xc0, and OP_SUCCESSx

A leaf whose leaf version is not 0xc0 is not run, at any depth: its spend succeeds once the Merkle path matches. A
0xc0 leaf that contains one of the `OP_SUCCESSx` opcodes succeeds when it runs (BIP 342). Both are kept for later
soft forks, are valid in blocks today, and are not relayed. Anyone who knows such a leaf can spend the output through
it, so do not put such leaves in a tree.

## Relay policy

These are the relay rules of nodes that require standard transactions, the default on mainnet and regtest. They
are not consensus rules: a block may contain a spend that they refuse.

- Paying to a P2MR output is standard, before and after activation.
- Until the rules apply to the next block, every spend of a P2MR output is refused with
  `bad-txns-nonstandard-inputs`, as in earlier versions.
- Once they apply, a valid spend is relayed, at every depth, unless:
  - it has an annex, or an initial stack element of more than 80 bytes in a 0xc0 leaf: `bad-witness-nonstandard`;
  - its leaf version is not 0xc0: `non-mandatory-script-verify-flag (Taproot version reserved for soft-fork
    upgrades)`;
  - its leaf, when it runs, meets an `OP_SUCCESSx` opcode or a public key of unknown type, which the relay rules of
    Taproot refuse: `non-mandatory-script-verify-flag (<error>)`;
  - the transaction breaks another relay rule, as any transaction can.

Nodes that do not require standard transactions (testnet, or `-acceptnonstdtxn` on regtest) skip the checks of the
inputs and of the witness above, but still apply the script rules: before and after activation they relay a valid
spend whose leaf version is 0xc0, at depth zero too, and refuse invalid spends and other leaf versions.

## P2MR addresses of the wallet

The wallet makes P2MR addresses for its own keys. Each has a script tree with a single leaf, `<32-byte public key>
OP_CHECKSIG` with leaf version 0xc0, like tree 2 of the worked example below, so the leaf hash is the witness program.
An input that spends such an output has about 67 virtual bytes, one that spends a `fec1q` address of a key 68.

**What they add for you.** For a single key, a P2MR address protects as much as a `fec1q` address, and no more: both
show only a hash until they are spent, and spending either publishes the key. A `fec1q` address that you use once is
as good. What P2MR adds over it, trees with several leaves and room for later kinds of leaves, is not used by this
wallet.

**When.** Once the rules have applied to 10 blocks. `getblockchaininfo` shows `p2mr` with `"active": true` ten blocks
earlier, when the next block is the first with the rules. At that point a single other block could still replace the
last one without them, and take in the same block what is paid to a new P2MR address; ten blocks later that takes a
reorganisation of more than ten blocks. Being locked in, or a block height, is not enough. The wallet needs no restart
and no setting: it takes the state from the chain with every block, also while the node synchronises. A
reorganisation that takes the chain back below that point takes the addresses back too, and the balance does not count
P2MR outputs until the chain has passed it again. Before that point:

- `getnewaddress` and `getrawchangeaddress` with the type `p2mr`, and the change type `p2mr` of `fundrawtransaction`,
  `walletcreatefundedpsbt` and `send`, fail with error -4 "P2MR addresses are not available until the p2mr soft fork
  has been active for 10 blocks, because anyone can spend coins sent to one before it is active";
- the Receive tab of `ferrite-qt` shows the entry P2MR, which cannot be chosen, and a line with the lowest height at
  which it can become available. That height rises when blocks do not signal;
- an output that pays the P2MR address of one of the wallet's keys does not count as the wallet's own.

**Payments from before.** Somebody who knows a public key of the wallet can pay the P2MR address of that key at any
time, although the wallet has not given it out. Before activation anyone can also take such a payment back. When the
wallet begins to count P2MR outputs, it asks the node which of them still exist, and counts only those. Its list of
transactions shows a payment that was taken, but not the transaction that took it; and a payment to P2MR addresses alone
is not in the wallet at all, because the wallet had no reason to keep it. `rescanblockchain` adds both. A rescan of a
part of the chain and `importprunedfunds` can add the payment alone; the wallet then asks the node again, and does not
count what was taken.

**How to get one.** `getnewaddress "" p2mr`, or P2MR under "Address type" on the Receive tab. With `-addresstype=p2mr`
it is the default type; `getnewaddress` without a type then fails until P2MR addresses are available. Change stays on
`bech32` addresses, unless the change type is `p2mr`, in the call or with `-changetype=p2mr`; with that setting change
is `bech32` until then. `getaddressinfo` shows the public key and the derivation path of the wallet's own
addresses, and the descriptor `addr(...)`, since no descriptor describes a P2MR output.

**Backups.** The keys come from the seed and the key pool, like those of the other addresses. The wallet file has no
new record, and a wallet that is restored from a backup, from a dump or from its seed finds the coins when it rescans.
A version before v4.0.0 opens the same wallet file, but does not show or spend coins on P2MR addresses. It also does not
record payments to them: after such a version has run the wallet, call `rescanblockchain` once in v4.0.0, or payments
that confirmed in the meantime are missing. `dumpprivkey` gives the key of a P2MR address, and `importprivkey` finds
the coins of its P2MR address once P2MR addresses are available.

**Signing.** `signrawtransactionwithwallet`, `signrawtransactionwithkey` and `walletprocesspsbt` sign such inputs. A
signature commits to every output that the transaction spends, so they sign only when all of these are known with
their amounts. For a PSBT that others also sign, `utxoupdatepsbt` adds the outputs of the other inputs if they are
native SegWit. For a legacy or P2SH-SegWit input only the wallet that signs it adds the output: let that wallet process
the PSBT first, then call `walletprocesspsbt`. For P2MR inputs, the wallet uses a 64-byte `SIGHASH_DEFAULT`
signature for ordinary payments. If a PSBT input specifies `SIGHASH_ALL`, the wallet uses that exact type and
includes its byte in the 65-byte signature. Both cover the same fields. The nonce follows BIP 340 with 32 zero bytes of
auxiliary data, so the same transaction always gets the same signature.

**What does not work.** Multi-signature addresses, addresses for several leaves, and wallets without private keys: these
do not give out P2MR addresses. Once P2MR addresses are available, `importpubkey` makes such a wallet watch the P2MR
address of a key, and it can then fund PSBTs that another wallet signs.

## Worked example on regtest

This example builds two P2MR outputs and spends them on a fresh regtest chain on which the P2MR rules apply from
the first block:

- tree 1 has two leaves at depth 1, each a key and `OP_CHECKSIG` (keys A and B); it is spent through leaf A with a
  signature;
- tree 2 has a single leaf, a key and `OP_CHECKSIG` (key C), which is its root; it is spent at depth zero, where its
  leaf runs as at any depth: a spend without a signature is refused, and a spend with the signature of key C is
  valid.

The keys come from fixed strings, and the framework signs with 32 zero bytes as the auxiliary data of BIP 340, so
every value below is the same in every run except block hashes, which depend on the time. Never derive real keys
from a published string, and never pay to the addresses of this example: their keys are public. The test
`test/functional/feature_p2mr_guide.py` runs the commands and the Python code of this guide and compares what they
print with what the guide quotes (see [Reproducing the example](#reproducing-the-example)).

The commands run at the root of a built source tree, with `src` on the `PATH`, on an empty regtest data directory
(the example needs the coinbases of blocks 1 and 2). The Python parts use the functional test framework of the
source tree and run in one Python interpreter, started at the same place with `python3`.

### 1. Start a node with the P2MR rules active

`-vbparams=p2mr:-1:0` makes the deployment active from the first block, as the functional tests do. `-par=1` makes
the node check scripts without its script check threads, so that a refused block names its script error (step 5).
`getblockchaininfo` then shows the deployment under `softforks` (here and below, a line `...` stands for lines left
out):

```
$ ferrited -regtest -vbparams=p2mr:-1:0 -par=1 -daemon
$ ferrite-cli -regtest getblockchaininfo
...
    "p2mr": {
      "type": "bip9",
      "bip9": {
        "status": "active",
        "start_time": -1,
        "timeout": 0,
        "since": 0
      },
      "height": 0,
      "active": true
    }
...
```

### 2. Build the two trees

```python
import sys
sys.path.insert(0, "test/functional")  # the functional test framework of this source tree
from test_framework.key import TaggedHash, compute_xonly_pubkey, sign_schnorr
from test_framework.messages import COIN, CTransaction, CTxInWitness, CTxOut, FromHex, ToHex, ser_string, sha256
from test_framework.script import CScript, OP_2, OP_CHECKSIG, SIGHASH_DEFAULT, TaprootSignatureHash
from test_framework.segwit_addr import encode_segwit_address

# Private keys for this example only: anyone can derive them from these strings.
key_a = sha256(b"doc/p2mr.md key A")
key_b = sha256(b"doc/p2mr.md key B")
key_c = sha256(b"doc/p2mr.md key C")

def leaf(key):
    """A tapscript leaf: <32-byte x-only public key> OP_CHECKSIG."""
    return CScript([compute_xonly_pubkey(key)[0], OP_CHECKSIG])

def leaf_hash(script, version=0xc0):
    return TaggedHash("TapLeaf", bytes([version]) + ser_string(bytes(script)))

def branch_hash(x, y):
    return TaggedHash("TapBranch", x + y if x < y else y + x)  # the smaller hash goes first

# Tree 1: two leaves at depth 1, one for each key.
leaf_a, leaf_b = leaf(key_a), leaf(key_b)
hash_a, hash_b = leaf_hash(leaf_a), leaf_hash(leaf_b)
root1 = branch_hash(hash_a, hash_b)
assert branch_hash(hash_b, hash_a) == root1  # the order of the two children does not matter
spk1 = CScript([OP_2, root1])
control_a = bytes([0xc0 | 1]) + hash_b  # leaf version with its lowest bit set, then the Merkle path

# Tree 2: a single leaf, which is the root (depth zero).
leaf_c = leaf(key_c)
root2 = leaf_hash(leaf_c)
spk2 = CScript([OP_2, root2])
control_c = bytes([0xc0 | 1])  # no Merkle path

for name, value in [("leaf_a", leaf_a), ("hash_a", hash_a), ("leaf_b", leaf_b), ("hash_b", hash_b),
                    ("root1", root1), ("spk1", spk1), ("control_a", control_a),
                    ("leaf_c", leaf_c), ("root2", root2), ("spk2", spk2), ("control_c", control_c)]:
    print(name, bytes(value).hex())
print("address1", encode_segwit_address("rfec", 2, root1))
print("address2", encode_segwit_address("rfec", 2, root2))
```

It prints:

```
leaf_a 20e34fb66675acee970a948e7a57cb2cf0b83e5651d44cbcb98f53d4f64670e6b9ac
hash_a 3e48e42ba844490936bcaff57a87a3d231da9fac01125c5b03b42154106080e9
leaf_b 20813c637f35017db171048e105ab95a45ed68c24965749bfe0bd82383849999b7ac
hash_b d83bad9bf2aa030b3f3524e1c2410e51a1c8e036cbddb4fd32dae4d67df6c4aa
root1 e42e1586f862788cd7cc7d7b081064283ce252c32096948f493b4d6f9c3f7f92
spk1 5220e42e1586f862788cd7cc7d7b081064283ce252c32096948f493b4d6f9c3f7f92
control_a c1d83bad9bf2aa030b3f3524e1c2410e51a1c8e036cbddb4fd32dae4d67df6c4aa
leaf_c 206a1c2d75bc7653399068897d0dd95e9b4aebdd42069eb6e395979edc3ada1e1eac
root2 d390e804439d461da7c7277921ab8a820bf5e18c35237a6bf0b803ef44b4663f
spk2 5220d390e804439d461da7c7277921ab8a820bf5e18c35237a6bf0b803ef44b4663f
control_c c1
address1 rfec1zushptphcvfuge47v04assyry9q7wy5kryztffr6f8dxkl8pl07fqta4rvk
address2 rfec1z6wgwspzrn4rpmf78yaujr2u2sg9ltcvvx53h56lshqp77395vclsk82nxw
```

Read the values against the rules:

- A leaf is `20 <32-byte key> ac`: a push of the x-only key, then `OP_CHECKSIG`.
- `root1` is the TapBranch hash of `hash_a` and `hash_b`; `hash_a` is the smaller, so it goes first.
- The control block for leaf A is `c1` (leaf version 0xc0 with its lowest bit set) followed by `hash_b`, the only
  hash on the Merkle path of leaf A. The control block for leaf B would be `c1` followed by `hash_a`.
- The root of tree 2 is the leaf hash of its only leaf, and its control block is the single byte `c1`.
- `spk1` is `52 20` and the root; its address starts with `rfec1z` on regtest, and the same root gives an address
  that starts with `fec1z` on mainnet.

The framework's `p2mr_construct` in `test/functional/test_framework/script.py` builds the same outputs and control
blocks from a list of leaves.

### 3. Look at the output with decodescript

```
$ ferrite-cli -regtest decodescript 5220e42e1586f862788cd7cc7d7b081064283ce252c32096948f493b4d6f9c3f7f92
{
  "asm": "2 e42e1586f862788cd7cc7d7b081064283ce252c32096948f493b4d6f9c3f7f92",
  "reqSigs": 1,
  "type": "witness_v2_p2mr",
  "addresses": [
    "rfec1zushptphcvfuge47v04assyry9q7wy5kryztffr6f8dxkl8pl07fqta4rvk"
  ]
}
```

(There is no `p2sh` field, as there is for other scripts. Never wrap this script in a P2SH: such an output is not a P2MR
output, so the rules of P2MR do not protect its coins.)

### 4. Fund the two outputs

The quickest way to put coins into an output on regtest is to mine a block to it. Blocks 1 and 2 pay their coinbase
of 100 FEC to the two P2MR addresses; ten more blocks, mined to an address of the functional tests (a P2WSH output
of `OP_TRUE`), make both coinbases spendable. Each command prints the hashes of the new blocks.

```
$ ferrite-cli -regtest generatetoaddress 1 rfec1zushptphcvfuge47v04assyry9q7wy5kryztffr6f8dxkl8pl07fqta4rvk
$ ferrite-cli -regtest generatetoaddress 1 rfec1z6wgwspzrn4rpmf78yaujr2u2sg9ltcvvx53h56lshqp77395vclsk82nxw
$ ferrite-cli -regtest generatetoaddress 10 rfec1qft5p2uhsdcdc3l2ua4ap5qqfg4pjaqlp250x7us7a8qqhrxrxfsqx86gzg
```

`scantxoutset` finds the coins:

```
$ ferrite-cli -regtest scantxoutset start '["addr(rfec1zushptphcvfuge47v04assyry9q7wy5kryztffr6f8dxkl8pl07fqta4rvk)"]'
{
  "success": true,
  "txouts": 12,
  "height": 12,
  "bestblock": "698f4fc81780c9edda8268c31b00867ba100552d505f7f05fb9d3c8808c0a8d7",
  "unspents": [
    {
      "txid": "4b438779089e2208d5b44e0abf5ffec72b2e8a08d55f8a08b2c5ab371bbee1bd",
      "vout": 0,
      "scriptPubKey": "5220e42e1586f862788cd7cc7d7b081064283ce252c32096948f493b4d6f9c3f7f92",
      "desc": "addr(rfec1zushptphcvfuge47v04assyry9q7wy5kryztffr6f8dxkl8pl07fqta4rvk)#vyqffcqc",
      "amount": 100.00000000,
      "height": 1
    }
  ],
  "total_amount": 100.00000000
}
$ ferrite-cli -regtest scantxoutset start '["addr(rfec1z6wgwspzrn4rpmf78yaujr2u2sg9ltcvvx53h56lshqp77395vclsk82nxw)"]'
{
  "success": true,
  "txouts": 12,
  "height": 12,
  "bestblock": "698f4fc81780c9edda8268c31b00867ba100552d505f7f05fb9d3c8808c0a8d7",
  "unspents": [
    {
      "txid": "4639888db045b37ba895b2a23f10e713ea8c3cced0111dda2a8b5bfd9b2aecb8",
      "vout": 0,
      "scriptPubKey": "5220d390e804439d461da7c7277921ab8a820bf5e18c35237a6bf0b803ef44b4663f",
      "desc": "addr(rfec1z6wgwspzrn4rpmf78yaujr2u2sg9ltcvvx53h56lshqp77395vclsk82nxw)#saes0cdg",
      "amount": 100.00000000,
      "height": 2
    }
  ],
  "total_amount": 100.00000000
}
```

### 5. Spend tree 1 through leaf A

Create the transaction without a witness. It spends the coin of tree 1 and pays 99.999 FEC back to the miner's
address, which leaves 0.001 FEC as the fee:

```
$ ferrite-cli -regtest createrawtransaction '[{"txid":"4b438779089e2208d5b44e0abf5ffec72b2e8a08d55f8a08b2c5ab371bbee1bd","vout":0}]' '[{"rfec1qft5p2uhsdcdc3l2ua4ap5qqfg4pjaqlp250x7us7a8qqhrxrxfsqx86gzg":99.999}]'
0200000001bde1be1b37abc5b2088a5fd5088a2e2bc7fe5fbf0a4eb4d508229e087987434b0000000000ffffffff01605d0a54020000002200204ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc3326000000000
```

The signing RPCs know only the trees that the wallet makes, whose single leaf holds the key they sign with. They cannot
sign for tree 1. Given the spent output in `prevtxs`, `signrawtransactionwithkey` only reports that the input has no
witness:

```
$ ferrite-cli -regtest signrawtransactionwithkey 0200000001bde1be1b37abc5b2088a5fd5088a2e2bc7fe5fbf0a4eb4d508229e087987434b0000000000ffffffff01605d0a54020000002200204ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc3326000000000 '[]' '[{"txid":"4b438779089e2208d5b44e0abf5ffec72b2e8a08d55f8a08b2c5ab371bbee1bd","vout":0,"scriptPubKey":"5220e42e1586f862788cd7cc7d7b081064283ce252c32096948f493b4d6f9c3f7f92","amount":100}]'
{
  "hex": "0200000001bde1be1b37abc5b2088a5fd5088a2e2bc7fe5fbf0a4eb4d508229e087987434b0000000000ffffffff01605d0a54020000002200204ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc3326000000000",
  "complete": false,
  "errors": [
    {
      "txid": "4b438779089e2208d5b44e0abf5ffec72b2e8a08d55f8a08b2c5ab371bbee1bd",
      "vout": 0,
      "witness": [
      ],
      "scriptSig": "",
      "sequence": 4294967295,
      "error": "Witness program was passed an empty witness"
    }
  ]
}
```

Sign in the Python interpreter. The signature message needs every output that the transaction spends, here the one
coin of tree 1, with its amount in atoms (1 FEC is 100,000,000 atoms). The witness is the signature, leaf A and its
control block:

```python
unsigned = "0200000001bde1be1b37abc5b2088a5fd5088a2e2bc7fe5fbf0a4eb4d508229e087987434b0000000000ffffffff01605d0a54020000002200204ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc3326000000000"
tx = FromHex(CTransaction(), unsigned)
spent = [CTxOut(100 * COIN, bytes(spk1))]  # the output each input spends: amount in atoms, scriptPubKey
msg = TaprootSignatureHash(tx, spent, SIGHASH_DEFAULT, 0, scriptpath=True, script=leaf_a)
sig = sign_schnorr(key_a, msg)
tx.wit.vtxinwit = [CTxInWitness()]
tx.wit.vtxinwit[0].scriptWitness.stack = [sig, bytes(leaf_a), control_a]
print("message hash", msg.hex())
print("signature", sig.hex())
print("signed", ToHex(tx))
```

It prints:

```
message hash 139f4ac7ce1d716cd4c1e716689b4c58e9361c96a8fc9c24b6f881e35fd16863
signature cee4253afab16c819006e6aab58d19aeb6c5391f4850d350a55ae00613dfe3b0ef58a5d05a493483c4709a93f1fc28761e0e6690c7aab1c1494437751909abcf
signed 02000000000101bde1be1b37abc5b2088a5fd5088a2e2bc7fe5fbf0a4eb4d508229e087987434b0000000000ffffffff01605d0a54020000002200204ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc332600340cee4253afab16c819006e6aab58d19aeb6c5391f4850d350a55ae00613dfe3b0ef58a5d05a493483c4709a93f1fc28761e0e6690c7aab1c1494437751909abcf2220e34fb66675acee970a948e7a57cb2cf0b83e5651d44cbcb98f53d4f64670e6b9ac21c1d83bad9bf2aa030b3f3524e1c2410e51a1c8e036cbddb4fd32dae4d67df6c4aa00000000
```

In the shell, keep the signed transaction in a variable:

```
$ SIGNED=02000000000101bde1be1b37abc5b2088a5fd5088a2e2bc7fe5fbf0a4eb4d508229e087987434b0000000000ffffffff01605d0a54020000002200204ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc332600340cee4253afab16c819006e6aab58d19aeb6c5391f4850d350a55ae00613dfe3b0ef58a5d05a493483c4709a93f1fc28761e0e6690c7aab1c1494437751909abcf2220e34fb66675acee970a948e7a57cb2cf0b83e5651d44cbcb98f53d4f64670e6b9ac21c1d83bad9bf2aa030b3f3524e1c2410e51a1c8e036cbddb4fd32dae4d67df6c4aa00000000
```

Given a transaction that already has the witness, `signrawtransactionwithkey` keeps it unchanged and checks it, and
the input is now complete:

```
$ ferrite-cli -regtest signrawtransactionwithkey $SIGNED '[]' '[{"txid":"4b438779089e2208d5b44e0abf5ffec72b2e8a08d55f8a08b2c5ab371bbee1bd","vout":0,"scriptPubKey":"5220e42e1586f862788cd7cc7d7b081064283ce252c32096948f493b4d6f9c3f7f92","amount":100}]'
{
  "hex": "02000000000101bde1be1b37abc5b2088a5fd5088a2e2bc7fe5fbf0a4eb4d508229e087987434b0000000000ffffffff01605d0a54020000002200204ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc332600340cee4253afab16c819006e6aab58d19aeb6c5391f4850d350a55ae00613dfe3b0ef58a5d05a493483c4709a93f1fc28761e0e6690c7aab1c1494437751909abcf2220e34fb66675acee970a948e7a57cb2cf0b83e5651d44cbcb98f53d4f64670e6b9ac21c1d83bad9bf2aa030b3f3524e1c2410e51a1c8e036cbddb4fd32dae4d67df6c4aa00000000",
  "complete": true
}
```

`decoderawtransaction` shows the witness: the 64-byte signature, leaf A and the control block of 33 bytes. The
witness takes 135 bytes; the whole transaction has a weight of 513:

```
$ ferrite-cli -regtest decoderawtransaction $SIGNED
{
  "txid": "5998a4fc3bd32fdaf7c7e6798a83233bb8a2e9cb43789879810fdcb639a13a80",
  "hash": "e203d3ca9d8fd3bd4ef100b59c2729b55b92a07c67bef26594c9e8dff334905d",
  "version": 2,
  "size": 231,
  "vsize": 129,
  "weight": 513,
  ...
      "txinwitness": [
        "cee4253afab16c819006e6aab58d19aeb6c5391f4850d350a55ae00613dfe3b0ef58a5d05a493483c4709a93f1fc28761e0e6690c7aab1c1494437751909abcf",
        "20e34fb66675acee970a948e7a57cb2cf0b83e5651d44cbcb98f53d4f64670e6b9ac",
        "c1d83bad9bf2aa030b3f3524e1c2410e51a1c8e036cbddb4fd32dae4d67df6c4aa"
      ],
  ...
}
```

The mempool accepts it:

```
$ ferrite-cli -regtest testmempoolaccept "[\"$SIGNED\"]"
[
  {
    "txid": "5998a4fc3bd32fdaf7c7e6798a83233bb8a2e9cb43789879810fdcb639a13a80",
    "allowed": true,
    "vsize": 129,
    "fees": {
      "base": 0.00100000
    }
  }
]
```

A spend whose signature does not match is refused by the mempool and by the consensus rules. Change one bit of the
signature in the Python interpreter:

```python
bad = FromHex(CTransaction(), ToHex(tx))
bad.wit.vtxinwit[0].scriptWitness.stack[0] = bytes([sig[0] ^ 1]) + sig[1:]  # one bit of the signature changed
print("bad signature", ToHex(bad))
```

It prints:

```
bad signature 02000000000101bde1be1b37abc5b2088a5fd5088a2e2bc7fe5fbf0a4eb4d508229e087987434b0000000000ffffffff01605d0a54020000002200204ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc332600340cfe4253afab16c819006e6aab58d19aeb6c5391f4850d350a55ae00613dfe3b0ef58a5d05a493483c4709a93f1fc28761e0e6690c7aab1c1494437751909abcf2220e34fb66675acee970a948e7a57cb2cf0b83e5651d44cbcb98f53d4f64670e6b9ac21c1d83bad9bf2aa030b3f3524e1c2410e51a1c8e036cbddb4fd32dae4d67df6c4aa00000000
```

Neither the mempool nor a block takes it. With `-par=1` the block's error names the script error; with script check
threads it is `block-validation-failed`. "non-mandatory-script-verify-flag" is only the form in which the node reports
a script error: the block is invalid under the consensus rules all the same.

```
$ BAD=02000000000101bde1be1b37abc5b2088a5fd5088a2e2bc7fe5fbf0a4eb4d508229e087987434b0000000000ffffffff01605d0a54020000002200204ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc332600340cfe4253afab16c819006e6aab58d19aeb6c5391f4850d350a55ae00613dfe3b0ef58a5d05a493483c4709a93f1fc28761e0e6690c7aab1c1494437751909abcf2220e34fb66675acee970a948e7a57cb2cf0b83e5651d44cbcb98f53d4f64670e6b9ac21c1d83bad9bf2aa030b3f3524e1c2410e51a1c8e036cbddb4fd32dae4d67df6c4aa00000000
$ ferrite-cli -regtest testmempoolaccept "[\"$BAD\"]"
[
  {
    "txid": "5998a4fc3bd32fdaf7c7e6798a83233bb8a2e9cb43789879810fdcb639a13a80",
    "allowed": false,
    "reject-reason": "non-mandatory-script-verify-flag (Invalid Schnorr signature)"
  }
]
$ ferrite-cli -regtest generateblock rfec1qft5p2uhsdcdc3l2ua4ap5qqfg4pjaqlp250x7us7a8qqhrxrxfsqx86gzg "[\"$BAD\"]"
error code: -25
error message:
TestBlockValidity failed: non-mandatory-script-verify-flag (Invalid Schnorr signature)
```

Send the valid transaction; the next block confirms it:

```
$ ferrite-cli -regtest sendrawtransaction $SIGNED
5998a4fc3bd32fdaf7c7e6798a83233bb8a2e9cb43789879810fdcb639a13a80
$ ferrite-cli -regtest generatetoaddress 1 rfec1qft5p2uhsdcdc3l2ua4ap5qqfg4pjaqlp250x7us7a8qqhrxrxfsqx86gzg
```

What the chain now shows: key A, the leaf that holds it and `hash_b`. Leaf B and key B stay unpublished.

### 6. Spend tree 2 at depth zero, with a signature

```
$ ferrite-cli -regtest createrawtransaction '[{"txid":"4639888db045b37ba895b2a23f10e713ea8c3cced0111dda2a8b5bfd9b2aecb8","vout":0}]' '[{"rfec1qft5p2uhsdcdc3l2ua4ap5qqfg4pjaqlp250x7us7a8qqhrxrxfsqx86gzg":99.999}]'
0200000001b8ec2a9bfd5b8b2ada1d11d0ce3c8cea13e7103fa2b295a87bb345b08d8839460000000000ffffffff01605d0a54020000002200204ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc3326000000000
```

The leaf of tree 2 runs as a leaf at any depth does, so it needs a signature of key C. First a witness without one,
only the leaf and the one-byte control block:

```python
unsigned = "0200000001b8ec2a9bfd5b8b2ada1d11d0ce3c8cea13e7103fa2b295a87bb345b08d8839460000000000ffffffff01605d0a54020000002200204ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc3326000000000"
tx = FromHex(CTransaction(), unsigned)
tx.wit.vtxinwit = [CTxInWitness()]
tx.wit.vtxinwit[0].scriptWitness.stack = [bytes(leaf_c), control_c]  # no signature
print("no signature", ToHex(tx))
```

It prints:

```
no signature 02000000000101b8ec2a9bfd5b8b2ada1d11d0ce3c8cea13e7103fa2b295a87bb345b08d8839460000000000ffffffff01605d0a54020000002200204ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc332600222206a1c2d75bc7653399068897d0dd95e9b4aebdd42069eb6e395979edc3ada1e1eac01c100000000
```

No block may contain it: `OP_CHECKSIG` finds the key of the leaf on the stack, but no signature. `generateblock` mines
a block with the given transactions, checked by the consensus rules only, and refuses this one:

```
$ NO_SIGNATURE=02000000000101b8ec2a9bfd5b8b2ada1d11d0ce3c8cea13e7103fa2b295a87bb345b08d8839460000000000ffffffff01605d0a54020000002200204ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc332600222206a1c2d75bc7653399068897d0dd95e9b4aebdd42069eb6e395979edc3ada1e1eac01c100000000
$ ferrite-cli -regtest generateblock rfec1qft5p2uhsdcdc3l2ua4ap5qqfg4pjaqlp250x7us7a8qqhrxrxfsqx86gzg "[\"$NO_SIGNATURE\"]"
error code: -25
error message:
TestBlockValidity failed: non-mandatory-script-verify-flag (Operation not valid with the current stack size)
```

Sign as for tree 1, with key C and the coin of tree 2. The signature message holds the leaf hash of leaf C, which
here is also the root of tree 2:

```python
spent = [CTxOut(100 * COIN, bytes(spk2))]
msg_c = TaprootSignatureHash(tx, spent, SIGHASH_DEFAULT, 0, scriptpath=True, script=leaf_c)
sig_c = sign_schnorr(key_c, msg_c)
tx.wit.vtxinwit[0].scriptWitness.stack = [sig_c, bytes(leaf_c), control_c]
print("message hash", msg_c.hex())
print("signature", sig_c.hex())
print("signed", ToHex(tx))
```

It prints:

```
message hash 6c0ffa60fa12cfb636272a251e68ba776a08fe6d02fd1ed158b8172d60a04711
signature 1d95f1e9da6e0e59c6501b6bf2114bba93c13b3bd60cfcd55a5d4d2c57829289dffd49461558788c0931f6495456012e4a4e09556ce0494b620c214f1ba68588
signed 02000000000101b8ec2a9bfd5b8b2ada1d11d0ce3c8cea13e7103fa2b295a87bb345b08d8839460000000000ffffffff01605d0a54020000002200204ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc3326003401d95f1e9da6e0e59c6501b6bf2114bba93c13b3bd60cfcd55a5d4d2c57829289dffd49461558788c0931f6495456012e4a4e09556ce0494b620c214f1ba6858822206a1c2d75bc7653399068897d0dd95e9b4aebdd42069eb6e395979edc3ada1e1eac01c100000000
```

The witness takes 103 bytes, 32 fewer than that of tree 1, because the control block has no Merkle path. The
mempool accepts this spend, and a block may contain it:

```
$ SIGNED_C=02000000000101b8ec2a9bfd5b8b2ada1d11d0ce3c8cea13e7103fa2b295a87bb345b08d8839460000000000ffffffff01605d0a54020000002200204ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc3326003401d95f1e9da6e0e59c6501b6bf2114bba93c13b3bd60cfcd55a5d4d2c57829289dffd49461558788c0931f6495456012e4a4e09556ce0494b620c214f1ba6858822206a1c2d75bc7653399068897d0dd95e9b4aebdd42069eb6e395979edc3ada1e1eac01c100000000
$ ferrite-cli -regtest testmempoolaccept "[\"$SIGNED_C\"]"
[
  {
    "txid": "ab99d47f98f569b3e8818ee7b179c9d40d990df5379f866e334936d237dd908b",
    "allowed": true,
    "vsize": 121,
    "fees": {
      "base": 0.00100000
    }
  }
]
$ ferrite-cli -regtest generateblock rfec1qft5p2uhsdcdc3l2ua4ap5qqfg4pjaqlp250x7us7a8qqhrxrxfsqx86gzg "[\"$SIGNED_C\"]"
{
  "hash": "76dc957879863bc2475202dd86c41c2c51868971d8ff15998b82a64652a8dfaf"
}
$ ferrite-cli -regtest gettxout ab99d47f98f569b3e8818ee7b179c9d40d990df5379f866e334936d237dd908b 0
{
  "bestblock": "76dc957879863bc2475202dd86c41c2c51868971d8ff15998b82a64652a8dfaf",
  "confirmations": 1,
  "value": 99.99900000,
  "scriptPubKey": {
    "asm": "0 4ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc33260",
    "hex": "00204ae81572f06e1b88fd5ced7a1a000945432e83e1551e6f721ee9c00b8cc33260",
    "reqSigs": 1,
    "type": "witness_v0_scripthash",
    "addresses": [
      "rfec1qft5p2uhsdcdc3l2ua4ap5qqfg4pjaqlp250x7us7a8qqhrxrxfsqx86gzg"
    ]
  },
  "coinbase": false
}
```

Stop the node:

```
$ ferrite-cli -regtest stop
Ferrite Core stopping
```

### Reproducing the example

The functional test `test/functional/feature_p2mr_guide.py` reads this guide and follows it as a reader would. It
starts, at the beginning, one regtest node for each `ferrited` line, each in a temporary directory and with the options
listed in the test (`NODE_OPTIONS`); each `ferrited` line must name exactly the options of its node, so a change of such
a line needs the same change in the test. It runs the `ferrite-cli` commands of the guide through the `ferrite-cli` of
the build on the node of the `ferrited` line before them, runs the Python blocks in one interpreter, and compares what
each prints with the lines the guide quotes after it. Three kinds of lines are not compared: a line `...`, which stands
for lines left out; block hashes (the `bestblock` lines and the hash that `generateblock` returns), which depend on the
time; and the output of a command after which the guide quotes none, such as `generatetoaddress`, which only has to
succeed. Run it from the root of the source tree after a build:

```
test/functional/feature_p2mr_guide.py
```

To follow the guide by hand, use an empty regtest data directory, for example by starting `ferrited` and every
`ferrite-cli` command with `-datadir=` and a new directory. On a chain that already has blocks, the coinbases have
other transaction IDs, and so the transactions, the message hash and the signature differ from those above.

## Building outputs and spends with this release

- **The wallet** pays to P2MR addresses once `p2mr` has been active for 10 blocks (`sendtoaddress`, `sendmany`, `send`,
  `fundrawtransaction`, `walletcreatefundedpsbt`, `bumpfee`, `psbtbumpfee` and the send dialog of `ferrite-qt`)
  and refuses until then. From then on it also gives out addresses of its own, whose tree has one leaf with a key of
  the wallet (see [P2MR addresses of the wallet](#p2mr-addresses-of-the-wallet)). It does not know other trees: their
  outputs do not count as its own (`getaddressinfo` shows `"ismine": false`), and it cannot sign for them.
- **`createrawtransaction`** and **`createpsbt`** build transactions that pay to or spend P2MR outputs, at any time.
- **`signrawtransactionwithkey`** and **`signrawtransactionwithwallet`** make the witness of a P2MR input whose tree
  has one leaf, `<public key> OP_CHECKSIG` with a key they have, and no other. For the other trees they keep a witness
  that the transaction already has, byte for byte, and check it: the input is complete when the witness is valid. A
  signature can be checked only when every output the transaction spends is known with its amount, from the UTXO set,
  the mempool, the wallet or `prevtxs`: when another output that the transaction spends is not known, the P2MR input
  reports `unknown error`. When `prevtxs` gives the P2MR input without its amount, the call fails with `Missing amount
  for CTxOut(...)`. `ferrite-tx sign` makes no P2MR witness, but keeps one that the transaction has.
- **`combinerawtransaction`** keeps, for a P2MR input, the first witness that one of the given transactions has.
- **PSBT**: `walletprocesspsbt` signs the P2MR inputs of the wallet's own addresses when the PSBT has the spent
  outputs of all inputs, and stores the finished witness, since the PSBT format of this release has no fields for
  Taproot or P2MR leaves and control blocks. For other trees, build the witness outside the PSBT as above.
  `walletprocesspsbt` and `finalizepsbt` add the `witness_utxo` of a P2MR input that comes with its previous
  transaction only.
- **`decodescript`** and **`decoderawtransaction`** show what a script or a transaction holds, and
  **`testmempoolaccept`** checks a transaction against the rules and the relay policy without sending it.
- **The functional test framework** (`test/functional/test_framework/`) has what the example uses: `p2mr_construct`
  and `TaprootSignatureHash` in `script.py`, `sign_schnorr` and `compute_xonly_pubkey` in `key.py`. The tests
  [feature_p2mr.py](../test/functional/feature_p2mr.py) and
  [feature_p2mr_activation.py](../test/functional/feature_p2mr_activation.py) build valid spends of each kind and
  invalid spends for each rule.

## Limits and pitfalls

- **libbitcoinconsensus does not verify P2MR spends.** `bitcoinconsensus_verify_script` accepts no flag for the P2MR
  rules and treats a spend of a P2MR output as valid whatever its witness, as before. Software that verifies
  transactions with the library cannot check P2MR spends; it needs a node of v4.0.0 or later.
- **Older nodes** (v3.3.x and earlier) show P2MR outputs as `witness_unknown`, do not relay or mine spends of them
  (`bad-txns-nonstandard-inputs`), and accept every spend of them in a block, valid or not. After activation they
  follow the chain of the upgraded nodes, but they cannot tell a valid P2MR spend from an invalid one. Check P2MR
  payments with a node of v4.0.0 or later.
- **Earlier wallets pay to `fec1z` addresses** without any warning, also before activation.
- **Pay only to trees whose leaves all have leaf version 0xc0** and no `OP_SUCCESSx` opcodes: anyone who knows another
  leaf can spend the output through it. A tree with a single leaf is as safe as that leaf.
- **Use each key once.** A key that appears in any other output or signature is not protected by P2MR.
- **Witness version 2 outputs that already exist.** Once the rules apply, every output `OP_2 <32 bytes>` can be
  spent only through a valid P2MR spend, also if it was created before activation for another purpose. Such an
  output whose program is not the root of a tree that its owner knows can no longer be spent.
  `contrib/devtools/p2mr_census.py` lists the unspent ones on a node's chain.
- **Sizes.** The witness of a spend through a key leaf at depth `m` has 103 + 32 * `m` bytes (two more from depth 8
  on, where the length of the control block takes three bytes): 103 at depth zero and 135 at depth 1, as in the
  example. A Taproot key path spend needs 66.
- **Testnet** does not enforce the rules in this release; test on regtest.
  <!-- Release candidate: change if testnet gets start heights. -->

## References

- [BIP 360](https://github.com/bitcoin/bips/blob/0920e60638546bbb982dd5f2b7ad21a9f4617ea6/bip-0360.mediawiki),
  version 0.13.0, the specification implemented here; its "Motivation" and "Security" sections explain what P2MR
  protects.
- [BIP 340](https://github.com/bitcoin/bips/blob/master/bip-0340.mediawiki) (Schnorr signatures),
  [BIP 341](https://github.com/bitcoin/bips/blob/master/bip-0341.mediawiki) (Taproot: script trees and the
  signature message), [BIP 342](https://github.com/bitcoin/bips/blob/master/bip-0342.mediawiki) (tapscript),
  [BIP 350](https://github.com/bitcoin/bips/blob/master/bip-0350.mediawiki) (Bech32m addresses).
- The release notes of v4.0.0, whose "Soft forks" section is about the soft forks:
  [release-notes-4.0.0.md](ferrite-release-notes/release-notes-4.0.0.md).
- [BIPs implemented by Ferrite Core](bips.md).
- Tests: [feature_p2mr_guide.py](../test/functional/feature_p2mr_guide.py) (this example),
  [feature_p2mr.py](../test/functional/feature_p2mr.py), [wallet_p2mr.py](../test/functional/wallet_p2mr.py),
  [wallet_p2mr_receive.py](../test/functional/wallet_p2mr_receive.py) (the wallet's own addresses) and the
  unit tests in [p2mr_tests.cpp](../src/test/p2mr_tests.cpp), which include the test vectors of BIP 360.
