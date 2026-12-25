# The OP_RETURN index and its RPC calls

The OP_RETURN index keeps every OP_RETURN output of the active chain in a database of its own, so that programs can
read messages, token inscriptions and other data written into OP_RETURN outputs without scanning blocks. Block
explorers, the relay server of a messenger and indexers of layer-2 tokens read it through six RPC calls; the FEXT tab
of ferrite-qt-fext shows it.

This document is the reference for the programs that read the index and for the operators of the nodes that serve
them. It describes the index's options, its states and gaps, what pruned nodes keep, the calls `getopreturninfo`,
`listopreturns`, `searchopreturns`, `getblockopreturns`, `gettxopreturns` and `getmempoolopreturns`, and a complete
client that follows the chain and the mempool. `doc/fec-20.md` shows how an indexer of FEC-20 tokens reads them.

The calls are marked EXPERIMENTAL in this release: their shapes may change once their first users have tried them.
They return bytes and facts about the transactions that carry them, never a meaning: the node interprets no
convention written into OP_RETURN outputs, so a new convention needs no change of the node.

Every example answer below comes from a node on regtest, where addresses begin with `rfec1`.

Contents:

- [Switching it on](#switching-it-on)
- [What the index holds](#what-the-index-holds)
- [States](#states) and [gaps](#gaps)
- [Pruned nodes and the size limit](#pruned-nodes-and-the-size-limit)
- The calls: [getopreturninfo](#getopreturninfo), [listopreturns](#listopreturns),
  [searchopreturns](#searchopreturns), [getblockopreturns](#getblockopreturns), [gettxopreturns](#gettxopreturns),
  [getmempoolopreturns](#getmempoolopreturns)
- [Following the chain and the mempool: a complete client](#following-the-chain-and-the-mempool-a-complete-client)
- [Rules for clients](#rules-for-clients)
- [Bytes written by others](#bytes-written-by-others)
- [Service accounts and -rpcwhitelist](#service-accounts-and--rpcwhitelist)
- [When the index fails](#when-the-index-fails)
- [Why the search compares bytes only](#why-the-search-compares-bytes-only)

## Switching it on

| Option | Meaning |
|---|---|
| `-opreturnindex` | keep the index (default: 0 in ferrited and ferrite-qt; 1 in ferrite-qt-fext, 0 there with `-disablewallet`) |
| `-opreturnmaxsize=<n>` | keep the index under `<n>` MiB by removing its oldest outputs: 0 for no limit, or 100 to 4194304 (default: on a pruned node the larger of the prune target and 1024, and 1024 with manual pruning; otherwise 0) |
| `-opreturnmempool` | keep the unconfirmed OP_RETURN outputs of the node's mempool in a list in memory, which `getmempoolopreturns` reads (default: 1). In ferrited and ferrite-qt it has an effect only while the index is kept |
| `-opreturnreindex` | delete the index at start and build it again from the blocks on disk; on a pruned node the outputs of deleted blocks are lost |

Each option also works under a second name (`-fextindex`, `-fextmaxsize`, `-fextmempool`, `-fextreindex`), which
`-help` names in the text of each option. In `ferrite.conf` the options are written without the dash, for example
`opreturnindex=1`. The index lives in `indexes/opreturn` in the network's data directory. Its lines in `debug.log`
begin with `OP_RETURN index:`.

```sh
ferrited -opreturnindex
ferrite-cli getopreturninfo
```

The RPC calls exist only while the node keeps the index. Without it, each answers error -32601 "Method not found", and
`help` does not list them. They are in the `blockchain` category of `help`, and `ferrite-cli help <call>` gives each
call's arguments and fields.

A node that runs without the index leaves the index's files alone. Switched on again, the index takes up what it held
and reads the blocks the node connected meanwhile; on a pruned node the blocks deleted meanwhile become gaps.

## What the index holds

One row for every output of a block of the active chain whose script begins with `OP_RETURN`: also an empty one, a
non-standard one, one that burns coins, and one of the block's MWEB integrating transaction (the HogEx), which holds
the OP_RETURN outputs that MWEB transactions send out of MWEB (peg-outs). The witness commitment of each block's
coinbase is never a row. Each row holds the output's place (`txid`, `vout`, `height`, `blockhash`, `blockindex`),
its `value`, the sizes of its script and of its data, flags, the data itself, and facts about its transaction: its
numbers of inputs, outputs and OP_RETURN outputs, its virtual size, its fee, and `paid_by`, the coin its first input
spends.

The data of an output is the bytes of every data push after `OP_RETURN`, joined; for a script that is not push-only,
every byte after `OP_RETURN`. The flags state facts about the script:

| Flag | Meaning |
|---|---|
| `push_only` | everything after `OP_RETURN` is pushes |
| `parse_error` | a push runs past the end of the script |
| `empty` | the data has no bytes |
| `utf8` | the data is well-formed UTF-8: no overlong forms, no surrogates, nothing above U+10FFFF. Data without bytes is well-formed |
| `multi_push` | a push-only script with more than one data push |
| `number_push` | a push-only script in which `OP_1NEGATE` or one of `OP_1` to `OP_16` appears; those values are not in the data |
| `over_83` | the script is longer than 83 bytes, the built-in relay limit of v3.3.0 and earlier releases |

In a push-only script, `OP_0` and `OP_RESERVED` add nothing to the data and set no flag of their own:
`OP_RETURN OP_0 <data>` has the flags of `OP_RETURN <data>`, but for `over_83`, which follows the script's size. A push
of no bytes written with `OP_PUSHDATA1`, `OP_PUSHDATA2` or `OP_PUSHDATA4` is a data push, and counts for `multi_push`.
So the flags alone do not say that the data is one push with nothing beside it. A client
that wants exactly that compares the sizes too: the script is `OP_RETURN` followed by one push of its data in the
shortest form, and nothing else, when its flags include `push_only` and neither `multi_push` nor `number_push`, and
its `script_size` is

| `data_size` | `script_size` | The script |
|---|---|---|
| 1 to 75 | `data_size` + 2 | `OP_RETURN`, one byte that gives the length, the data |
| 76 to 255 | `data_size` + 3 | `OP_RETURN`, `OP_PUSHDATA1` and one byte of length, the data |
| 256 to 65535 | `data_size` + 4 | `OP_RETURN`, `OP_PUSHDATA2` and two bytes of length, the data |
| above 65535 | `data_size` + 6 | `OP_RETURN`, `OP_PUSHDATA4` and four bytes of length, the data |

The test also refuses one push written in a longer form than needed, such as 72 bytes after `OP_PUSHDATA1`
(`script_size` 75, where the shortest form has 74).

`paid_by` says which coins paid for the transaction, not who wrote its data: anyone can spend a coin into a
transaction that someone else built. Its `type` is "script" (with the coin's `script` in hex and its `address` when
the script has one), "coinbase" (new coins), "hogex" (the HogEx, whose first input spends the HogEx output of the
block before), "unavailable" (the node's undo data of the block was deleted by pruning or could not be read, so the
coin is not known) or "pending" (not looked up yet), which an answer of order "asc" never holds. The address is the
node's own encoding of the script: for a pay-to-public-key script it is the address of that key's hash; a bare
multisig script (also one of a single key), a script of MWEB or a script that is not standard has none.

## States

When it is switched on, the index writes each block the node connects, and reads the blocks connected before it ran,
newest first, while it has nothing newer to write. `getopreturninfo` says which state it is in:

| State | Meaning |
|---|---|
| `running` | nothing is left to read: every height from its floor up to its tip is covered, or is a gap that will not fill by itself |
| `backfilling` | older blocks are still being read; `backfill_height` is the next height it reads. On a node that does not prune, the index reads no older block while the node is in its initial block download (`initialblockdownload` true): the node keeps every block, so they can wait, and `backfill_height` stands still until the download is over. A node is in that state from its start at least until its best block is less than a day old (`-maxtipage`), so also after a long pause, and for as long as it has no peers to catch up from |
| `paused_low_disk` | the disk has too little free space (less than the node needs plus 1 GiB); the index writes nothing, its tip stays behind the node's, and it looks again every ten seconds. What it wrote stays readable, with one exception: when the newest block the index has recorded leaves the active chain while it is paused, the index cannot follow that reorganisation, and `listopreturns`, `searchopreturns`, `getblockopreturns` and `gettxopreturns` fail with -1 "The chain changed while reading, try again", for every block and transaction, until there is space again |
| `failed` | it stopped because of an error, which `error` names. The calls that read outputs fail with -1 until it runs again (see [When the index fails](#when-the-index-fails)). The node goes on without it, and ferrited and ferrite-qt set the node's warning ("The OP_RETURN index has failed and is no longer updated. See getopreturninfo.") |
| `opening`, `off`, `stopping`, `stopped` | seen in ferrite-qt-fext, whose tab can switch the index off and on while the program runs |

### Gaps

A height from 0 up to the index's tip whose outputs the index does not hold is in a gap, with a reason. A gap means
"not known", never "no outputs": a client must not read the heights of a gap as empty.

| Reason | Meaning | Can it be covered later |
|---|---|---|
| `pending` | not read yet | yes: the index reads it in this run; on a node that does not prune, once the node's initial block download is over (see the state `backfilling`) |
| `pruned` | the block was deleted before the index read it | only after `-reindex`, which downloads the blocks again |
| `unreadable` | the block could not be read from disk, or failed its check | at the next start, if the read then succeeds |
| `skipped` | left unread because the index tracks too many separate ranges (10,000; only odd patterns of pruning get there) | after a restart |
| `trimmed` | below the index's floor: removed to stay under `-opreturnmaxsize` | only by rebuilding the index with `-opreturnreindex` while the blocks are on disk |

`getopreturninfo` lists the newest 100 gaps. Every answer of `listopreturns` and `searchopreturns` names the gaps
inside the heights it covers, and `getblockopreturns` says why a block is not recorded.

## Pruned nodes and the size limit

The index works on pruned nodes (`-prune`), and keeps the outputs it has recorded after the node deleted their
blocks. Whether it has the whole history depends on how it got its rows:

- **On from the node's first start.** The index records each block as the node connects it, so no gap arises,
  although the blocks are deleted later. There are two exceptions. A block that the index could not take in time,
  because the node connected blocks faster than the index wrote them or stopped before the index had written it, is
  read again from disk later; if the node deleted it first, its height becomes a "pruned" gap. And `paid_by` is
  "unavailable" for a transaction whose block's undo data was deleted before the index looked up the coin it spends.
- **Switched on later, or rebuilt with `-opreturnreindex`.** The index reads only the blocks still on disk. The heights
  of the blocks deleted before it read them are a "pruned" gap, until `-reindex` downloads every block again; the
  index then records each block as it connects.
- **Manual pruning** (`-prune=1` and `pruneblockchain`). The index holds no lock on blocks: a block pruned before the
  index read it becomes a "pruned" gap.

The size limit, `-opreturnmaxsize`, is on by default on a pruned node. When the index's files grow above it, the index
removes the outputs of its oldest heights: the outputs below `floor` in `getopreturninfo` were removed, and those
heights are a "trimmed" gap. Only `-opreturnreindex` brings them back, and only while the node still has the
blocks.

**A service that needs the whole history**, such as an indexer of tokens, runs a node that does not prune, with no
size limit (`-opreturnmaxsize=0`, the default there), and checks before it trusts its result that `getopreturninfo`
shows:

- `state` "running" and `synced` true;
- `pruned` false;
- `lowest_height` 0 (or at most the first height the service needs), no `floor`, `gaps` empty and `gaps_truncated`
  false;

and that no row it read has `paid_by` "unavailable". An answer that lists a gap inside the heights the service needs
tells it the same at the moment it passes them.

## getopreturninfo

Returns the state of the index. It takes no argument, reads no file, takes none of the node's locks and never waits:
it copies the index's status, its newest 100 gaps and the counters of the list of unconfirmed outputs. A poller can
call it about once a second and compare `sequence` with the value it saw last; the answer stays under 100 KB.

| Field | Present | Meaning |
|---|---|---|
| `state` | always | as above |
| `error` | when `state` is `failed` | the failure reason |
| `synced` | always | true only while the state is "running" and the index has recorded the node's best block, with nothing older left to read; false in any other state, also when the index is paused at the node's best block. It says nothing about the node's own download |
| `initialblockdownload` | always | whether the node is in its initial block download, as in `getblockchaininfo`. For a moment after a start it can still be true where `getblockchaininfo` already says false: the index asks the node only once the node has loaded its mempool, so that its question cannot end the download before the blocks of that start are connected |
| `pruned` | always | whether the node prunes blocks |
| `tip` | while the index holds a block | `{"height", "hash"}` of the newest block it has recorded |
| `node_tip` | once the node has a best block | the node's best block as the index last saw it. `tip` below `node_tip` means the index is catching up |
| `lowest_height` | when the index covers a height | the lowest height it covers |
| `floor` | when outputs were removed for the size limit | outputs below this height were removed |
| `backfill_height` | while older blocks are left to read | the next height it reads |
| `gaps` | always | the newest 100 gaps, in height order, as `{"from", "to", "reason"}` (both ends included) |
| `gaps_truncated` | always | true when there are more than 100 gaps |
| `rows`, `transactions`, `blocks` | always | how many OP_RETURN outputs the index holds, and of how many transactions and blocks |
| `size_on_disk` | always | the size of its files in bytes, as last measured (once a minute and after every 64 MiB written) |
| `max_size` | always | the size limit in bytes; 0 for none |
| `read_errors` | always | reads of its files that failed since the node started |
| `sequence` | always | grows whenever the index or its tip changes; starts again when the node restarts |
| `mempool` | always | `{"enabled": false}` while the list of unconfirmed outputs is not kept; otherwise also its `epoch` (16 hex digits, chosen anew whenever the list starts again), its numbers of `transactions` and `rows`, the transactions `dropped` because it was full, and the `sequence` number of its newest change |

```sh
$ ferrite-cli getopreturninfo
{
  "state": "running",
  "synced": true,
  "initialblockdownload": false,
  "pruned": false,
  "tip": {
    "height": 103,
    "hash": "24c05c38f04a83123f13f04d2d24525d459d7a807b48a8c57f1bb882c71fc5ea"
  },
  "node_tip": {
    "height": 103,
    "hash": "24c05c38f04a83123f13f04d2d24525d459d7a807b48a8c57f1bb882c71fc5ea"
  },
  "lowest_height": 0,
  "gaps": [
  ],
  "gaps_truncated": false,
  "rows": 3,
  "transactions": 3,
  "blocks": 2,
  "size_on_disk": 62343,
  "max_size": 0,
  "read_errors": 0,
  "sequence": 111,
  "mempool": {
    "enabled": true,
    "epoch": "22ea24c1fc6c6e61",
    "transactions": 0,
    "rows": 0,
    "dropped": 0,
    "sequence": 19
  }
}
```

Its only errors are those every call can get before it runs: -28 while the node starts, and -1 with the call's help
when an argument is passed.

## listopreturns

```
listopreturns "order" ( "cursor" count from_height to_height verbosity )
```

Returns the OP_RETURN outputs of the active chain from the index, a page at a time: order `"desc"` newest first, for
pages that people read, and order `"asc"` oldest first, for following the chain.

| # | Argument | Default | Accepted |
|---|---|---|---|
| 1 | `order` | required | `"asc"` or `"desc"`. There is no default, so that a client cannot turn round by mistake |
| 2 | `cursor` | `""` | `""` or null for none; the `next` of an earlier answer of the same order; or a block hash: after that block (order "asc") or below it (order "desc") |
| 3 | `count` | 100 | 1 to 1000 outputs |
| 4 | `from_height` | 0 | 0 to 2147483647: the lowest height to include |
| 5 | `to_height` | the index's tip | 0 to 2147483647, not below `from_height`: the highest height to include; above the tip it is the tip |
| 6 | `verbosity` | 1 | 0: neither data nor output script; 1: `data`; 2: `data` and `script` |

`from_height` and `to_height` are not part of a cursor: they apply to each call. Numbers are JSON numbers without a
fraction or an exponent; ferrite-cli sends them as such. A cursor is a string of hex digits that the client keeps as
it is and never takes apart.

### The answer

```
{
  "tip": {"height": n, "hash": "hex"},        the newest block the index has recorded; omitted while it holds none
  "range": {"from": n, "to": n},              the heights this answer dealt with; omitted when it dealt with none
  "rows": [ ... ],                            the outputs, in the order asked for
  "gaps": [ {"from": n, "to": n, "reason": "str"} ],   heights inside "range" whose outputs are not in the index
  "waiting": {"reason": "str", "height": n},  present when the answer stopped before its heights were done
  "more": true|false,                         true when it stopped at count, at the answer's size or at 100 gaps
  "next": "hex"                               the cursor for the next call
}
```

Each row holds `txid`, `vout`, `height`, `blockhash`, `blocktime` (as the miner set it), `blockindex` (the
transaction's position in its block), `value` (the coins the output burns, normally 0), `script_size`, `data_size`,
`flags`, the transaction's `inputs`, `outputs`, `opreturns` and `vsize`, its `fee` (omitted when it is not known, and
for a transaction that moves coins into MWEB, part of whose fee is paid there), `paid_by` (see
[What the index holds](#what-the-index-holds)), and at verbosity 1 and 2 `data`, at verbosity 2 `script`.

`range` names the heights the answer dealt with, both ends included. It may have dealt with the last of them in its
direction (`to` in order "asc", `from` in order "desc") only in part: an answer can end inside a block, at `count`,
at the byte limit or, in order "asc", before an output whose coins are still being looked up, and the next answer
goes on in the same block. Only `next` says where an answer ended. A client that goes on at `range.to` + 1 instead
loses the rest of that block.

The first output of a chain on regtest, oldest first:

```sh
$ ferrite-cli listopreturns asc "" 1
{
  "tip": {
    "height": 111,
    "hash": "3b0cc412d8956890b357bd14602a48ac14f9ef3a16efdb965b7cddadbe6c0b26"
  },
  "range": {
    "from": 0,
    "to": 102
  },
  "rows": [
    {
      "txid": "7c9e2865869a664b49323c65ec353a3db9173e5ba45c2120893df99dc7aa8467",
      "vout": 0,
      "height": 102,
      "blockhash": "9b4f44a337323f73bf2fceaf94b27233a81a5609fb4849821462dcfd2a1230f3",
      "blocktime": 1797549880,
      "blockindex": 1,
      "value": 0.00000000,
      "script_size": 74,
      "data_size": 72,
      "flags": [
        "push_only",
        "utf8"
      ],
      "inputs": 1,
      "outputs": 2,
      "opreturns": 1,
      "vsize": 193,
      "fee": 0.00003860,
      "paid_by": {
        "type": "script",
        "address": "rfec1q0thp2qufxm524eqgrnrf0dt03mv60vkdrs5aec",
        "script": "00147aee15038936e8aae4081cc697b56f8ed9a7b2cd"
      },
      "data": "7b2270223a226665632d3230222c226f70223a226465706c6f79222c227469636b223a2246455854222c226d6178223a223630323231343030222c226c696d223a2233343631227d"
    }
  ],
  "gaps": [
  ],
  "more": true,
  "next": "010000000066000000009b4f44a337323f73bf2fceaf94b27233a81a5609fb4849821462dcfd2a1230f3"
}
```

Every answer is true of the active chain at one moment, up to `tip`: the call reads with one snapshot of the index,
and checks at its end that the index's tip block is on the active chain, and the block of a cursor that it hands
back as it was given. If the chain changed while it read and the index has not followed yet, it waits for the index
and reads once more, and then fails with -1 "The chain changed while reading, try again".

### Pages for people: newest first

Call with order `"desc"` and no cursor for the newest outputs, and with the `next` of an answer for the page below
it. `next` is given while `more` is true; at the bottom of the heights it is omitted. A gap of any reason is listed
in `gaps` and passed; below the index's floor the answer lists one `trimmed` gap and ends. A newest-first page does
not learn of a reorganisation above its cursor: each row carries `blockhash`, and the answer carries `tip`.

### Following the chain: oldest first

A follower calls with order `"asc"`, no cursor and the `from_height` it wants, and then again and again with the same
order and `from_height` and with the `next` of the answer before. When an answer of order "asc" has no `next`, the
follower makes the same call again later. [The complete client](#following-the-chain-and-the-mempool-a-complete-client)
below shows the whole loop.

An oldest-first answer never passes a height the index will still read, and never returns an output whose
transaction's coins are still being looked up: it stops before either, with `waiting` `{"reason": "pending",
"height": ...}` and a `next` before it. So every row it returns is final, and nothing is skipped. It also says
`waiting` pending when it reached the index's tip while the node already has the next block. Heights with the other
reasons are listed in `gaps` and passed each time an answer passes them; some can be covered later (see
[Gaps](#gaps)), and a follower that wants their outputs reads them again (below).

When the node has not connected the cursor's block yet (it is starting, syncing or reindexing, or lost its newest
blocks in a crash), the answer is an empty page with `waiting` `{"reason": "node_behind", "height": ...}` and the same
cursor as `next`: the follower keeps its data and asks again later. The node's best block is then at `height` minus 1.

### Cursors and reorganisations

A cursor names a block. When that block has left the active chain, the call fails with -5 "Cursor block is not in the
active chain", and never goes on silently on another branch:

```sh
$ ferrite-cli listopreturns asc 010000000067ffffffff24c05c38f04a83123f13f04d2d24525d459d7a807b48a8c57f1bb882c71fc5ea
error code: -5
error message:
Cursor block is not in the active chain
```

The follower then goes back to a block that it holds whole, by passing that block's hash as the cursor: a block
hash means "after all of that block". An answer can end inside a block (at `count`, at the byte limit, or before an
output whose coins are still being looked up; an answer of `searchopreturns` also at `maxscan` and at its time
limit), so the newest block the follower has stored outputs of may be stored only in part. The follower never passes
that block's hash: the block can be on the active chain again by the time of the call, and the call would then
succeed and pass over the rest of the block's outputs for good. Every block it stored below its newest one is whole.
So it calls with the hash of the newest block it stored below its newest one and, while that also gives -5, with the
hash of the next older block it stored; a call that fails with -1, -20 or -28 (or, for `searchopreturns`, -9) is
made again later. Here the follower's newest stored outputs were in blocks 103 and 102, and block 103 had left the
chain, so it called with the hash of block 102:

```sh
$ ferrite-cli listopreturns asc 9b4f44a337323f73bf2fceaf94b27233a81a5609fb4849821462dcfd2a1230f3 1000 0 null 0
{
  "tip": {
    "height": 102,
    "hash": "9b4f44a337323f73bf2fceaf94b27233a81a5609fb4849821462dcfd2a1230f3"
  },
  "rows": [
  ],
  "gaps": [
  ],
  "more": false,
  "next": "010000000066ffffffff9b4f44a337323f73bf2fceaf94b27233a81a5609fb4849821462dcfd2a1230f3"
}
```

When a call succeeds, the follower deletes what it stored above that block, the outputs of its newest block among
them, and stores the answer, in one transaction. If no block is accepted, or it has stored outputs of one block only,
it deletes everything and starts again without a cursor. It never compares hashes itself between calls: a second
reorganisation in between would go unnoticed. What it deleted is returned again while it is on the active chain: the
outputs of a block that stayed, under the same block hash, and a transaction mined again in another block after a
reorganisation, under the new block's hash. A service that must not act twice on a message compares txid and vout.

**The guarantee.** A follower that calls with order "asc", the same `from_height` on every call and the `next` of the
answer before, that recovers from error -5 as just described, and that stores each answer's rows together with its
`next` in one transaction, under the key (block hash, txid, vout), holds after every answer it has stored, with C the
block its cursor names:

1. only rows of C and of the ancestors of C: its rows are of one chain;
2. for every height from `from_height` up to the one below C's, every OP_RETURN output of that chain's block at that
   height (witness commitments excepted), each once, or else the answer that passed the height listed it in `gaps`;
   and of C itself every such output up to the place where its newest answer ended, which can lie inside C;
3. nothing else; and no row it holds changes later.

So the newest block a follower holds outputs of can lack its last outputs until a later answer brings them. A
service that acts on whole blocks, for example one that closes a block's balance, waits until an answer's `range.to`
is above that block's height, or is that height in an answer with `more` false and no `waiting`: such an answer ends
at the end of the block at its `range.to`. The follower then holds the whole block, for as long as it does not
delete it after error -5. An answer without `range` dealt with no height: its `next` stands where the cursor it was
given stood. For a follower that never passes `to_height`, that is the end of a block whenever the answer has `more`
false and no `waiting`; with a `to_height` below the cursor's block it can be inside that block.

This holds across new blocks, restarts of the node, `-reindex`, `-reindex-chainstate`, `-opreturnreindex`, an index
still reading older blocks, and reorganisations, which are reported by error -5 and never passed over silently. No
time is promised: an answer that cannot go on says why, in `waiting`.

**Reading gaps again.** A height passed as a gap can be covered later, and the follower is not told: an "unreadable"
height when a later start of the node reads its block, a "skipped" height after a restart, a "pruned" height after
`-reindex`, a "trimmed" height after `-opreturnreindex` while its block is still on disk. A follower that wants those
outputs keeps the gap ranges it was told of and reads them again now and then, for example hourly and after the node
restarted. For a range from a to b it calls `listopreturns "desc" U 1000 a b`, with U the block hash of its newest
stored row above b, and goes on with `next` while `more` is true; while it has stored no row above b, it leaves the
range for later. It stores the rows and replaces the range by the `gaps` of those answers, in one transaction. A row
of order "desc" is not always final: its `paid_by` can be "pending" while the coins of its transaction are being
looked up. The follower stores no row of the height of such a row and keeps that height in its list of ranges, so
that it reads the height again a little later. U ties the answers to the follower's own chain: the call fails with -5
when U has left the active chain, and the range is then tried again after the follower has recovered.

### Errors

| Code | Message |
|---|---|
| -8 | order must be "asc" or "desc" |
| -8 | cursor is not valid |
| -8 | order does not match the cursor |
| -8 | count must be a whole number from 1 to 1000 |
| -8 | from_height and to_height must be whole numbers from 0 to 2147483647, and from_height must not be above to_height |
| -8 | verbosity must be 0, 1 or 2 |
| -5 | Cursor block is not in the active chain |
| -1 | The OP_RETURN index is off (ferrite-qt-fext, whose tab can switch it off) |
| -1 | The OP_RETURN index is starting, try again (ferrite-qt-fext) |
| -1 | The OP_RETURN index has failed, see getopreturninfo |
| -1 | The chain changed while reading, try again |
| -20 | The OP_RETURN index could not be read |

The index's state is checked first, then the arguments in their order. Error -20 comes from a read of the index's
files that failed; the call can succeed when it is made again, and `read_errors` in `getopreturninfo` counts such
reads.

### Limits and costs

For a client:

- An answer stops after `count` outputs or after 1048576 bytes of scripts, whichever comes first, and then has
  `more` true. The bytes are counted before hex: the paying script of each output (`paid_by.script`), at verbosity 1
  and 2 its whole output script, which is read to find the data (a script can be much longer than its data), and at
  verbosity 2 its data once more.
- The byte limit never leaves an answer empty: its first output is returned whole however large, so one output near
  the block size adds about 2 MB of hex.
- An answer lists at most 100 gaps, and stops there with `more` true.

For an operator:

- A call waits at most 2 seconds in all for the index; reading from disk is bounded in bytes, not in time.
- A call reads at most 63 outputs more than it returns (it reads in ranges of 64), and for a range that begins
  inside a transaction that transaction's first output too; it reads the scripts only of the outputs it returns.
- A call takes the node's main lock only for short lookups in the block index, never while it reads the index.

## searchopreturns

```
searchopreturns filter "order" ( "cursor" count from_height to_height verbosity maxscan )
```

Searches the outputs that `listopreturns` returns for those whose data, payer, size or flags match a filter, a page
at a time, so that a service can follow only the outputs it needs (for example the inscriptions of one token
protocol) without an index of its own. The search compares bytes exactly: there is no case folding, no handling of
invisible characters and no pattern language (see
[Why the search compares bytes only](#why-the-search-compares-bytes-only)).

| # | Argument | Default | Accepted |
|---|---|---|---|
| 1 | `filter` | required | an object with at least one of the keys below, each given once; an output must match every key given |
| 2 to 7 | `order`, `cursor`, `count`, `from_height`, `to_height`, `verbosity` | | as for `listopreturns`; `count` counts matching outputs, and a cursor goes on with the search that gave it |
| 8 | `maxscan` | 100000 | 1 to 1000000: the most outputs a call examines |

| Key | Accepted | An output matches when |
|---|---|---|
| `contains` | hex, 1 to 256 bytes | its data contains these bytes |
| `prefix` | hex, 1 to 256 bytes | its data starts with these bytes |
| `text` | a string of 1 to 256 bytes of UTF-8 | its data contains exactly these bytes |
| `paid_by` | an address of this chain, or a script in hex of 1 to 10000 bytes; not an MWEB address | the coin its transaction's first input spends has this script; an output whose payer is "pending", "unavailable", "coinbase" or "hogex" never matches. An address stands for the script it names: a pay-to-public-key coin, whose `paid_by.address` is the same address, is found by its script only |
| `min_data_size`, `max_data_size` | 0 to 1000000, the first not above the second | its `data_size` is in the range |
| `flags` | a non-empty array of flag names | it has all of them |
| `not_flags` | a non-empty array of flag names | it has none of them |

The answer is that of `listopreturns`, with only the matching outputs in `rows`, and two more fields: `scanned`, the
number of outputs the call examined, and `partial`, the number of those it could not test whole. `prefix`,
`contains` and `text` are tested on the data within the first 65536 bytes of an output's script: an output whose
data goes on after them and does not match there is counted in `partial` and not returned. `next` names the last
output examined, matching or not, and `more` is true when the call ended at `count`, at `maxscan`, at the byte budget
of `listopreturns`, at 100 gaps or at its time limit: call again at once with `next`, and a search runs to its end in
bounded pieces. A call that ends with `more` true has always examined an output or passed a gap, so its `next` is
past the cursor it was given, also when it found no match. An answer that does not move past its cursor has `more`
false: the search has reached the end of its heights, or `waiting` says what it waits for. A gap inside the searched
heights means "not known", not "no match".

```sh
$ ferrite-cli searchopreturns '{"text":"Hello"}' asc "" 10 0 null 0
{
  "tip": {
    "height": 111,
    "hash": "3b0cc412d8956890b357bd14602a48ac14f9ef3a16efdb965b7cddadbe6c0b26"
  },
  "range": {
    "from": 0,
    "to": 111
  },
  "rows": [
    {
      "txid": "3530bbb716d340d8d560b14ce3bddae990172f104c4d464455803becce4d55da",
      "vout": 0,
      "height": 103,
      "blockhash": "24c05c38f04a83123f13f04d2d24525d459d7a807b48a8c57f1bb882c71fc5ea",
      "blocktime": 1797550069,
      "blockindex": 2,
      "value": 0.00000000,
      "script_size": 17,
      "data_size": 15,
      "flags": [
        "push_only",
        "utf8"
      ],
      "inputs": 1,
      "outputs": 2,
      "opreturns": 1,
      "vsize": 136,
      "fee": 0.00002720,
      "paid_by": {
        "type": "script",
        "address": "rfec1q0thp2qufxm524eqgrnrf0dt03mv60vkdrs5aec",
        "script": "00147aee15038936e8aae4081cc697b56f8ed9a7b2cd"
      }
    }
  ],
  "gaps": [
  ],
  "scanned": 11,
  "partial": 0,
  "more": false,
  "next": "01000000006fffffffff3b0cc412d8956890b357bd14602a48ac14f9ef3a16efdb965b7cddadbe6c0b26"
}
```

To follow in order `"asc"`, keep the same filter and `from_height` and pass back `next` as in
[the complete client](#following-the-chain-and-the-mempool-a-complete-client). A page ends before a block the
index has yet to read or an output whose transaction still has a coin to look up, even if it would fail the filter.

**Check `partial` on every page**, including an empty one. Suppose the only occurrence of `hello` is near the end
of a 70,000-byte message. A search for `{"text":"hello"}` can return no rows and `partial: 1`. The cursor advances
past that output. A later page with `partial: 0` tells you only about that page.

If you need to check every byte, start a separate `listopreturns` scan at the beginning of the range with
verbosity 1. Follow its own cursors, decode each row's `data` from hex and apply the filter locally. Keep track
of gaps and `waiting` as above. Increasing the verbosity of `searchopreturns` only changes what it returns
for matches. It does not extend the search.

Its errors are those of `listopreturns`, and:

| Code | Message |
|---|---|
| -8 | filter must be an object with at least one key |
| -8 | filter has an unknown or repeated key |
| -8 | contains and prefix must be hex strings of 1 to 256 bytes, and text a string of 1 to 256 bytes |
| -8 | min_data_size and max_data_size must be whole numbers from 0 to 1000000, and min_data_size must not be above max_data_size |
| -8 | flags and not_flags must be non-empty arrays holding only: push_only, parse_error, empty, utf8, multi_push, number_push, over_83 |
| -8 | maxscan must be a whole number from 1 to 1000000 |
| -5 | paid_by is not a valid address or hex script |
| -5 | paid_by is an MWEB address, which no transparent input spends |
| -1 | Too many slow OP_RETURN calls are running, try again |
| -9 | Shutting down (the node began to stop during the search) |

An empty `flags` or `not_flags` array is refused with error -8, as a wrong flag name is. The index's state is checked
first, then the arguments in their order, the filter's keys before its values.

Limits and costs: a call examines at most `maxscan` outputs and searches for at most 2 seconds, after waiting at most
2 seconds for the index; when the chain changes while it reads, it builds its answer once more, with what is left of
the 2 seconds and at least one output. An output costs at most one read of the first 65536 bytes of its script and a
test linear in them: the search for `contains` and `text` (Knuth-Morris-Pratt) makes at most two byte comparisons per
byte of data, whatever the bytes. The outputs it returns are read as `listopreturns` reads them, under the same byte
budget. A search holds one of two slots that it shares with `gettxopreturns` calls that wait for the mempool: a third
such call at that moment gets -1 at once, so that these calls never hold more than two of the RPC server's threads.
An operator who wants no searches leaves `searchopreturns` out of a user's `-rpcwhitelist`; `getrpcinfo` shows a
running search and how long it has run.

## getblockopreturns

`getblockopreturns "blockhash" ( verbosity )` returns the OP_RETURN outputs of one block on the active chain. It works
for a block this node has pruned, when the index recorded the block first. The witness commitment of the block's
coinbase is not included. `blockhash` is 64 hex digits; `verbosity` is as for `listopreturns`, and at 2 the answer
also holds a proof.

The answer gives the block's `hash`, `height`, `time` (as the miner set it), `confirmations` and `nTx`, and
`recorded`: whether the index holds the block. When it does not, `reason` says why, with the reasons of the gaps
above, and `rows` is empty and says nothing about the block. When it does, `opreturns` is the number of the block's
OP_RETURN outputs and `rows` lists them in block order, each as `listopreturns` gives it; the call does not wait for
the coins of a transaction to be looked up, so a row's `paid_by` can be "pending". `more` is true when the block has
more outputs than `rows` holds, and `next` is then a cursor for `listopreturns` order "asc" that goes on inside the
block. At verbosity 2, `proof` (only for a block with outputs in the index) proves, in the format of `gettxoutproof`,
that the transactions of the block's OP_RETURN outputs are in the block; `verifytxoutproof` accepts it.

```sh
$ ferrite-cli getblockopreturns 9b4f44a337323f73bf2fceaf94b27233a81a5609fb4849821462dcfd2a1230f3 0
{
  "hash": "9b4f44a337323f73bf2fceaf94b27233a81a5609fb4849821462dcfd2a1230f3",
  "height": 102,
  "time": 1797549880,
  "confirmations": 10,
  "nTx": 2,
  "recorded": true,
  "opreturns": 1,
  "rows": [
    {
      "txid": "7c9e2865869a664b49323c65ec353a3db9173e5ba45c2120893df99dc7aa8467",
      "vout": 0,
      "height": 102,
      "blockhash": "9b4f44a337323f73bf2fceaf94b27233a81a5609fb4849821462dcfd2a1230f3",
      "blocktime": 1797549880,
      "blockindex": 1,
      "value": 0.00000000,
      "script_size": 74,
      "data_size": 72,
      "flags": [
        "push_only",
        "utf8"
      ],
      "inputs": 1,
      "outputs": 2,
      "opreturns": 1,
      "vsize": 193,
      "fee": 0.00003860,
      "paid_by": {
        "type": "script",
        "address": "rfec1q0thp2qufxm524eqgrnrf0dt03mv60vkdrs5aec",
        "script": "00147aee15038936e8aae4081cc697b56f8ed9a7b2cd"
      }
    }
  ],
  "more": false
}
```

Its errors are those of `listopreturns` for an index that cannot answer (-1, -20) and for `verbosity`, and:

| Code | Message |
|---|---|
| -8 | blockhash must be 64 hex digits |
| -5 | Block not found |
| -5 | Block is not in the active chain |

Limits and costs: those of one page of `listopreturns` over one height (at most 1000 rows and the same byte budget),
and at verbosity 2 the proof, at most about 0.6 MB.

## gettxopreturns

`gettxopreturns "txid" ( verbosity )` returns one transaction that has OP_RETURN outputs, with those outputs, from the
index or, while it is unconfirmed, from the node's mempool. It needs no `-txindex` and works for a transaction in a
block this node has pruned. Only transactions with an OP_RETURN output are served: it is not a general
`getrawtransaction`. The witness commitment of a coinbase is not included and not counted; a coinbase without other
OP_RETURN outputs is not found. `txid` is 64 hex digits; `verbosity` is as for `listopreturns`, and at 2 the answer
also holds the transaction in hex and the coins it spends.

The answer gives `txid`, `confirmations` (0 while unconfirmed), and for a confirmed transaction `height`,
`blockhash`, `blocktime` and `blockindex`; then `version`, `locktime`, `size`, `weight`, `vsize`, `coinbase`, `hogex`,
`pegin`, `inputs`, `outputs`, `opreturns`, `fee` (when known; never for a transaction with a peg-in, which pays part
of its fee in MWEB) and `paid_by`, as in a row; `rows`, the OP_RETURN outputs in output order; and `more`, true when
`rows` does not hold all of them (`listopreturns` with `from_height` and `to_height` equal to `height` returns the
whole block). At verbosity 2, `hex` is the transaction without witness and MWEB data, whose hash is the txid
(`decoderawtransaction` decodes it, with every output and its address), and `prevouts` lists the coins the first
1000 inputs spend, in input order, each with its `state` ("known", "pending", "unavailable" or "none" for a coinbase
input) and, when known, its `value`, `address`, `script`, `script_size`, `height` and `coinbase`. `height` is absent
for a coin that an unconfirmed transaction made.

```sh
$ ferrite-cli gettxopreturns 6412bd4862ef313b9080b5564cf05e2a793250c8bf14b6b260588a4ad3946f23 2
{
  "txid": "6412bd4862ef313b9080b5564cf05e2a793250c8bf14b6b260588a4ad3946f23",
  "confirmations": 1,
  "height": 103,
  "blockhash": "24c05c38f04a83123f13f04d2d24525d459d7a807b48a8c57f1bb882c71fc5ea",
  "blocktime": 1797550069,
  "blockindex": 1,
  "version": 2,
  "locktime": 0,
  "size": 255,
  "weight": 693,
  "coinbase": false,
  "hogex": false,
  "pegin": false,
  "inputs": 1,
  "outputs": 2,
  "opreturns": 1,
  "vsize": 174,
  "fee": 0.00003480,
  "paid_by": {
    "type": "script",
    "address": "rfec1q4w42yhk6hyhhwcudhy43c5cg77hujf8kz8zauq",
    "script": "0014abaaa25edab92f77638db92b1c5308f7afc924f6"
  },
  "rows": [
    {
      "vout": 0,
      "value": 0.00000000,
      "script_size": 55,
      "data_size": 53,
      "flags": [
        "push_only",
        "utf8"
      ],
      "data": "7b2270223a226665632d3230222c226f70223a226d696e74222c227469636b223a2246455854222c22616d74223a2233343631227d",
      "script": "6a357b2270223a226665632d3230222c226f70223a226d696e74222c227469636b223a2246455854222c22616d74223a2233343631227d"
    }
  ],
  "more": false,
  "hex": "02000000016784aac79df93d8920215ca45b3e17b93d3a35ec653c32494b669a8665289e7c0100000000feffffff020000000000000000376a357b2270223a226665632d3230222c226f70223a226d696e74222c227469636b223a2246455854222c22616d74223a2233343631227d54c70b5402000000160014060244c99976a5201d9fd9da1667cd591264053a00000000",
  "prevouts": [
    {
      "state": "known",
      "value": 99.99996140,
      "address": "rfec1q4w42yhk6hyhhwcudhy43c5cg77hujf8kz8zauq",
      "script": "0014abaaa25edab92f77638db92b1c5308f7afc924f6",
      "script_size": 22,
      "height": 102,
      "coinbase": false
    }
  ]
}
```

A transaction found nowhere gets error -5 with one of two messages. The second adds that the index has not read
every block yet: it is given while the gaps of `getopreturninfo` hold a "pending", "unreadable" or "skipped" range
(blocks the index reads on its own, now or at its next start) or the index is not at the node's best block, since
the transaction can be in a block the index has not read. A "pruned" or "trimmed" range does not count: the index
does not read those blocks again on its own. The mempool is asked only while the list of unconfirmed outputs
(`-opreturnmempool`) is on.

| Code | Message |
|---|---|
| -8 | txid must be 64 hex digits |
| -5 | No such transaction with OP_RETURN outputs in the OP_RETURN index or the mempool |
| -5 | No such transaction with OP_RETURN outputs in the OP_RETURN index or the mempool; the OP_RETURN index has not read every block yet, see getopreturninfo |
| -1 | Too many slow OP_RETURN calls are running, try again |
| -1 | Timed out reading the transaction from the mempool, try again |
| -32603 | Transaction does not hash to its txid. This error is unexpected and indicates that the OP_RETURN index is damaged. |

and those of `listopreturns` for an index that cannot answer (-1, -20) and for `verbosity`.

Limits and costs: the whole transaction is read, which consensus bounds to 1,000,000 bytes without witnesses. The
rows end at 1000 outputs and before the bytes they count would pass 1048576: the paying script once, at verbosity 1
and 2 the whole output script of each output, at verbosity 2 its data once more; the first output is returned
whatever its size. Coin scripts longer than 67 bytes are given, in input order, while they come to at most 1048576
bytes in all (below verbosity 2 the read takes only enough of them for the paying coin); after that they are left out
and `script_size` still gives their size. A call waits at most 2 seconds for the index and, for an unconfirmed
transaction, at most 2 seconds for the mempool, in one of the two slots it shares with `searchopreturns`: a third
such call at that moment gets -1 at once. A client that goes away does not end its call sooner: the call ends when
the mempool answers or the 2 seconds run out. It takes the node's main lock only for short lookups in the block
index, never while it reads the index.

## getmempoolopreturns

`getmempoolopreturns ( since count verbosity )` returns the unconfirmed OP_RETURN outputs that the node keeps in
memory (`-opreturnmempool`) as a list of changes, so that a client, such as a messenger's relay server, can keep an
exact copy and show messages before a block holds them. It reads one snapshot of the list, which the node publishes
at most every 250 milliseconds: it reads no file, takes none of the node's locks and never waits. It answers whatever
the index's state is, also while the index has failed, and in ferrite-qt-fext, whose tab switches the two apart,
while the index is off.

| # | Argument | Default | Accepted |
|---|---|---|---|
| 1 | `since` | 0 | 0 to 9007199254740991: the changes with a sequence number above this are returned. Pass the `next` of the answer before, of the same epoch. 0 returns the whole list in one answer (every transaction, all its outputs, no removals): `more` is false and `next` is the list's last change, whatever `count` says |
| 2 | `count` | 100 | 1 to 1000 outputs, for a `since` above 0; the outputs of one transaction are never split |
| 3 | `verbosity` | 1 | 0: neither data nor output script; 1: `data`; 2: `data` and `script`; both from the first 4096 bytes of the script (see `truncated` below) |

Every change of the list has a sequence number: a transaction joins it, changes, or leaves it. A transaction changes
when its paying coin and fee become known (they are looked up soon after it arrives; until then `paid_by` is
"pending" and `fee` is absent), when a block of the active chain holds it (`state` "confirming", with that block's
`height` and `blockhash`), and when that block leaves the chain again (`state` "unconfirmed"). After each change all
its outputs are returned again with the new `sequence`: keep one entry per txid and vout.

The coins are looked up once. A transaction that a block held before its look-up has no coin to find then, and if
that block leaves the chain while the transaction is still "confirming", the transaction is "unconfirmed" again and
keeps `paid_by` "pending" and no `fee` for as long as it stays in the list. `gettxopreturns` gives its payer and its
fee.

Apply the removals of an answer before its rows: a transaction that left the list and came back (for example when
its block left the chain) is in both, its row with the higher sequence number; the same txid can be removed more
than once.

| Field | Meaning |
|---|---|
| `epoch` | 16 hex digits, chosen anew whenever the list starts again (at node start, or when it is switched off and on). Sequence numbers of different epochs cannot be compared |
| `resync` | true when `since` is older than the removals the list remembers (the last 4096) or above its last change; the answer then holds no change, `next` is 0, and `more` is true when the list has changed since it started, so whenever it holds anything |
| `transactions` | the number of transactions in the list |
| `dropped` | the transactions that left the list (reason "full") or that it did not take because it was full, since it started |
| `rows` | the outputs of the transactions added or changed after `since`, oldest change first. Each has `txid`, `vout`, `sequence`, `time` (when the node's mempool took the transaction), `state`, `height` and `blockhash` (while confirming), `pegin`, `truncated` (the script is longer than 4096 bytes: `data` and `script` hold what its first 4096 bytes give, so a text can end inside a character, while the flags describe the whole script; `gettxopreturns` returns all of it), and the fields of a row of `listopreturns` that do not name a block: `value`, `script_size`, `data_size`, `flags`, `inputs`, `outputs`, `opreturns`, `vsize`, `fee`, `paid_by` ("unavailable" when the node does not have the coin), `data` and `script` |
| `removed` | the transactions that left the list after `since`, oldest first, each with `txid`, `sequence`, `reason` and, for "confirmed" and "mined", the `blockhash` of the block that holds it. Always empty for `since` 0 |
| `more` | true when changes after `next` remain: call again at once. Always false for `since` 0 |
| `next` | the `since` of the next call; every change up to it is in this answer |

The reasons of a removal: "confirmed" (the index has recorded the block `blockhash`, and `listopreturns` has the
outputs, with the same txid and vout, under that block), "mined" (the block `blockhash` holds the transaction, but
the index had not recorded that block 30 seconds later: it is off, failed, paused or behind; the outputs reach
`listopreturns` if and when it records the block), "replaced" (a transaction that spends the same coins and pays
more replaced it, on a node that allows that with `-mempoolreplacement=1`), "conflict" (a confirmed transaction
spends the same coins), "expired" (it was in the mempool for too long), "sizelimit" (the mempool was full), "reorg"
(no longer valid after a reorganisation), "full" (this list was full) and "gone" (no longer in the mempool, and no
event said why: two checks a minute apart did not find it).

Two messages wait in the list; the coin that pays for the second has not been looked up yet:

```sh
$ ferrite-cli getmempoolopreturns 0 100 1
{
  "epoch": "ca20f110b3f62cbf",
  "resync": false,
  "transactions": 2,
  "dropped": 0,
  "rows": [
    {
      "txid": "02647e7d46919a68a280e9563d2811c4e7bb7e6ee9d3d6e93c4e3eae2fada3da",
      "vout": 1,
      "sequence": 2,
      "time": 1797550502,
      "state": "unconfirmed",
      "pegin": false,
      "truncated": false,
      "value": 0.00000000,
      "script_size": 14,
      "data_size": 12,
      "flags": [
        "push_only",
        "utf8"
      ],
      "inputs": 1,
      "outputs": 2,
      "opreturns": 1,
      "vsize": 133,
      "fee": 0.00002660,
      "paid_by": {
        "type": "script",
        "address": "rfec1qzft4hsx4c6ql8j9jhz93wvrle9weu4576n9lzw",
        "script": "001412575bc0d5c681f3c8b2b88b17307fc95d9e569e"
      },
      "data": "6d65737361676520666f7572"
    },
    {
      "txid": "5a4581ee62c8300ab040237965ea47f31a440a28a42a3277589a7c1ee3a5c439",
      "vout": 0,
      "sequence": 3,
      "time": 1797550521,
      "state": "unconfirmed",
      "pegin": false,
      "truncated": false,
      "value": 0.00000000,
      "script_size": 13,
      "data_size": 11,
      "flags": [
        "push_only",
        "utf8"
      ],
      "inputs": 1,
      "outputs": 2,
      "opreturns": 1,
      "vsize": 132,
      "paid_by": {
        "type": "pending"
      },
      "data": "48656c6c6f20616761696e"
    }
  ],
  "removed": [
  ],
  "more": false,
  "next": 3
}
```

A moment later the second message's payer and fee are known, and the change is returned with a new sequence number
(at verbosity 0, without data):

```sh
$ ferrite-cli getmempoolopreturns 3 100 0
{
  "epoch": "ca20f110b3f62cbf",
  "resync": false,
  "transactions": 2,
  "dropped": 0,
  "rows": [
    {
      "txid": "5a4581ee62c8300ab040237965ea47f31a440a28a42a3277589a7c1ee3a5c439",
      "vout": 0,
      "sequence": 4,
      "time": 1797550521,
      "state": "unconfirmed",
      "pegin": false,
      "truncated": false,
      "value": 0.00000000,
      "script_size": 13,
      "data_size": 11,
      "flags": [
        "push_only",
        "utf8"
      ],
      "inputs": 1,
      "outputs": 2,
      "opreturns": 1,
      "vsize": 132,
      "fee": 0.00002640,
      "paid_by": {
        "type": "script",
        "address": "rfec1qzrmuzvyuezrmp76rvndp4a5yj5eunnj5km9lwz",
        "script": "001410f7c1309cc887b0fb4364da1af6849533c9ce54"
      }
    }
  ],
  "removed": [
  ],
  "more": false,
  "next": 4
}
```

A block holds both, and the index has recorded it. Each transaction changed to "confirming" (sequence numbers 5 and 6)
and then left the list. The rows of an answer show a transaction only in its latest state; here it has left, so only
its removal is returned:

```sh
$ ferrite-cli getmempoolopreturns 4 100 0
{
  "epoch": "ca20f110b3f62cbf",
  "resync": false,
  "transactions": 0,
  "dropped": 0,
  "rows": [
  ],
  "removed": [
    {
      "txid": "02647e7d46919a68a280e9563d2811c4e7bb7e6ee9d3d6e93c4e3eae2fada3da",
      "sequence": 7,
      "reason": "confirmed",
      "blockhash": "443dde943f6ab8f7109faf79af106fedfe06bb9b0ea0d3efde938c99e7138b43"
    },
    {
      "txid": "5a4581ee62c8300ab040237965ea47f31a440a28a42a3277589a7c1ee3a5c439",
      "sequence": 8,
      "reason": "confirmed",
      "blockhash": "443dde943f6ab8f7109faf79af106fedfe06bb9b0ea0d3efde938c99e7138b43"
    }
  ],
  "more": false,
  "next": 8
}
```

| Code | Message |
|---|---|
| -8 | since must be a whole number from 0 to 9007199254740991 |
| -1 | The list of unconfirmed OP_RETURN outputs is off |

and those of `listopreturns` for `count` and `verbosity`. The list's state is checked first, then the arguments in
their order. The list is off with `-opreturnmempool=0`, until it has started, and in ferrite-qt-fext while its tab
has switched it off.

The list keeps up to 1000 transactions, 4000 OP_RETURN outputs and 8 MiB of scripts, and up to 356 transactions,
1024 outputs and 4 MiB more while new ones wait for their coins to be looked up. After each look-up the transactions
that were looked up are brought back under the first three limits: those that pay the lowest fee rates leave the
list ("full"), one whose fee is not known before the others, and one that a block already holds ("confirming") only
when no other is left to leave. The fee of a transaction with more than 64 inputs is never known: the list looks up
only the coin of its first input, so its rows have `paid_by` and no `fee`. A new transaction is not chosen to
leave, and what a new one pays plays no part in whether the list takes it. While 256 wait for their look-up, the
list keeps only the txid of a further arrival, of up to 1000 of them, and takes those when there is room and the
mempool still holds them. An arrival beyond those 1000, and one with which the list would hold more than 5024 outputs
or 12 MiB of scripts, is not taken, whatever it pays. `dropped` counts the transactions that left as "full" and those
that were not taken; their outputs reach `listopreturns` once they are mined.

Limits and costs: an answer to a `since` above 0 holds at most `count` outputs and 1000 removals, and ends before a
transaction whose outputs would take it above 1048576 bytes of scripts, counted before hex: the paying script of each
output, at verbosity 1 and 2 its kept script (the data is taken from it), and at verbosity 2 its data once more. Its
first transaction is returned whole, whatever its number of outputs and its size. The answer to `since` 0 is never
cut, so that a client that starts again after `resync` is up to date after one call: it holds the whole list, up to
5024 outputs and 12 MiB of kept scripts, which verbosity 1 writes once in hex and verbosity 2 twice. Each row also
holds its transaction's paying script, which can have up to 10000 bytes and which the list's limit on scripts
counts once for a transaction. Where transactions are standard, as on the main network, read from 0 at verbosity 0
for a small first answer, and use `gettxopreturns` for the data of a transaction. Besides the answer, the call
sorts the list's changed entries (at most 1356) by sequence number and searches the removals it remembers once.

A client follows the list as [the complete client](#following-the-chain-and-the-mempool-a-complete-client) does: it
calls with 0, which returns the whole list; then with the `next` of the answer before, at once while `more` is true,
otherwise after a second. An answer to `since` 0 is always complete and starts the client's copy, whatever its
`epoch`. Only an answer to a `since` above 0 that has `resync` true or another `epoch` than the answer before makes
the client forget its copy and call with 0, which brings it up to date in that one call. A notification of
`-zmqpubsequence` may bring the next call forward but does not replace the one-second timer: the list shows a change
up to 250 milliseconds after the event, and a fee or payer that becomes known, "full", "confirmed", "mined" and
"gone" come without a notification.

## Following the chain and the mempool: a complete client

The program below follows both feeds of a node on the same computer: the confirmed outputs, with `listopreturns` in
order "asc", into a SQLite file, and the unconfirmed ones, with `getmempoolopreturns`, into a copy in memory. It
prints a line for every change. It needs Python 3.8 or later and nothing beyond its standard library. Run it as

```sh
python3 follow.py 9573 ~/.ferrite/.cookie outputs.sqlite 0
```

with the node's RPC port (9573 on the main network, 19573 on testnet, 19443 on regtest), its `.cookie` file (in the
network's data directory), the SQLite file to keep and the first block height to follow. For a service account (see
[Service accounts and -rpcwhitelist](#service-accounts-and--rpcwhitelist)), pass instead a file that holds
`user:password` on one line, as the cookie file does. Stop it with Ctrl-C, which loses nothing, and run it again with
the same arguments: it goes on where it stopped.

```python
#!/usr/bin/env python3
"""Follows the OP_RETURN outputs of a Ferrite Core node: the confirmed ones into a SQLite file, each exactly once,
and the unconfirmed ones into a copy in memory. It prints a line for every change.

    python3 follow.py PORT COOKIE_FILE DATABASE FROM_HEIGHT

PORT is the node's RPC port on this computer (9573 on the main network), COOKIE_FILE the node's .cookie file,
DATABASE the SQLite file to keep, FROM_HEIGHT the first block height to follow. Python 3.8 or later.
"""
import base64
import http.client
import json
import sqlite3
import sys
import time

PORT, COOKIE_FILE, DATABASE, FROM_HEIGHT = int(sys.argv[1]), sys.argv[2], sys.argv[3], int(sys.argv[4])
COUNT = 1000                 # outputs per call: the most a call returns
TRY_LATER = {-1, -9, -20, -28}   # the index or the node cannot answer now: call again a second later


class RpcError(Exception):
    def __init__(self, code, message):
        super().__init__("error %d: %s" % (code, message))
        self.code = code


def call(method, *params):
    """Calls the node. While it is down or starting, writes a new cookie or is busy, tries again every second."""
    told = False
    while True:
        try:
            with open(COOKIE_FILE, encoding="ascii") as f:   # read each time: a node writes a new one at every start
                auth = "Basic " + base64.b64encode(f.read().strip().encode()).decode()
            connection = http.client.HTTPConnection("127.0.0.1", PORT, timeout=60)
            connection.request("POST", "/", json.dumps({"id": 0, "method": method, "params": params}),
                               {"Authorization": auth, "Content-Type": "application/json"})
            response = connection.getresponse()
            status, body = response.status, response.read()
            connection.close()
        except (OSError, http.client.HTTPException):         # not running, no cookie yet, or a reply cut short
            status, body = None, b""
        if status in (200, 404, 500) and body.startswith(b"{"):
            reply = json.loads(body)
            if reply["error"] is None:
                return reply["result"]
            raise RpcError(reply["error"]["code"], reply["error"]["message"])
        if status == 403:
            sys.exit("-rpcwhitelist does not allow " + method)
        if not told:
            print("no answer from the node (HTTP status %s), trying again" % status, file=sys.stderr)
            told = True
        time.sleep(1)


def preview(row, limit=60):
    """The data as text for a terminal, only when the node says it is UTF-8: every control, format and separator
    character but the space is replaced, and the text is cut short. It is still only text from a stranger."""
    if "utf8" not in row["flags"]:
        return "(%d bytes, not text)" % row["data_size"]
    # Lenient: the data of a truncated row of the unconfirmed list can end inside a character.
    text = bytes.fromhex(row["data"]).decode("utf-8", "replace")
    return "".join(c if c.isprintable() else "\ufffd" for c in text[:limit])


class Confirmed:
    """Follows listopreturns in order "asc" and stores every answer with its cursor in one transaction."""

    def __init__(self, path):
        self.db = sqlite3.connect(path)
        with self.db:
            self.db.execute("CREATE TABLE IF NOT EXISTS output (blockhash TEXT, txid TEXT, vout INTEGER, "
                            "height INTEGER, row TEXT, PRIMARY KEY (blockhash, txid, vout))")
            self.db.execute("CREATE TABLE IF NOT EXISTS gap (first INTEGER, last INTEGER, reason TEXT)")
            self.db.execute("CREATE TABLE IF NOT EXISTS position (cursor TEXT, from_height INTEGER)")
            if self.db.execute("SELECT COUNT(*) FROM position").fetchone()[0] == 0:
                self.db.execute("INSERT INTO position VALUES ('', ?)", (FROM_HEIGHT,))
        if self.db.execute("SELECT from_height FROM position").fetchone()[0] != FROM_HEIGHT:
            sys.exit("this database follows from another height")

    def page(self, cursor):
        return call("listopreturns", "asc", cursor, COUNT, FROM_HEIGHT)

    def recover(self):
        """The cursor's block left the active chain: go on after the newest stored block that is whole and still on
        it. An answer can end inside a block, so the newest stored block may be stored in part: it is never tried."""
        stored = self.db.execute("SELECT DISTINCT height, blockhash FROM output ORDER BY height DESC").fetchall()
        for height, blockhash in stored[1:]:
            try:
                return self.page(blockhash), blockhash, height
            except RpcError as e:
                if e.code != -5:
                    raise
        return self.page(""), "", -1          # none is: start again

    def step(self):
        """Reads and stores one answer; returns whether more is waiting."""
        cursor = self.db.execute("SELECT cursor FROM position").fetchone()[0]
        keep = None
        try:
            answer = self.page(cursor)
        except RpcError as e:
            if e.code != -5:
                raise
            answer, cursor, keep = self.recover()
        with self.db:                         # one transaction: a crash stores all of it or nothing
            if keep is not None:
                self.db.execute("DELETE FROM output WHERE height > ?", (keep,))
                self.db.execute("DELETE FROM gap WHERE first > ?", (keep,))
                print("reorganisation: dropped what was stored above height %d" % keep)
            for row in answer["rows"]:
                self.db.execute("INSERT INTO output VALUES (?, ?, ?, ?, ?)",
                                (row["blockhash"], row["txid"], row["vout"], row["height"], json.dumps(row)))
                print("confirmed   %d %s:%d %s" % (row["height"], row["txid"], row["vout"], preview(row)))
            for gap in answer["gaps"]:
                self.db.execute("INSERT INTO gap VALUES (?, ?, ?)", (gap["from"], gap["to"], gap["reason"]))
                print("gap         heights %d to %d: %s" % (gap["from"], gap["to"], gap["reason"]))
            self.db.execute("UPDATE position SET cursor = ?", (answer.get("next", cursor),))
        return answer["more"]


class Unconfirmed:
    """Keeps a copy of the node's list of unconfirmed OP_RETURN outputs, one entry per (txid, vout)."""

    def __init__(self):
        self.copy, self.epoch, self.since = {}, None, 0

    def step(self):
        """Applies one answer; returns whether more is waiting."""
        answer = call("getmempoolopreturns", self.since, COUNT, 1)
        if self.since > 0 and (answer["resync"] or answer["epoch"] != self.epoch):
            self.copy, self.since = {}, 0     # the list started again, or the copy is too old: read it whole
            return True
        self.epoch = answer["epoch"]          # an answer to since 0 is the whole list, whatever its epoch
        for removal in answer["removed"]:     # removals first: a transaction that came back has a later row
            for key in [key for key in self.copy if key[0] == removal["txid"]]:
                del self.copy[key]
            print("left list   %s: %s %s" % (removal["txid"], removal["reason"], removal.get("blockhash", "")))
        for row in answer["rows"]:
            self.copy[(row["txid"], row["vout"])] = row
            print("%-11s %s:%d %s" % (row["state"], row["txid"], row["vout"], preview(row)))
        self.since = answer["next"]
        return answer["more"]


confirmed, unconfirmed, waiting = Confirmed(DATABASE), Unconfirmed(), None
try:
    while True:
        try:
            more = confirmed.step()
            more = unconfirmed.step() or more
            waiting = None
        except RpcError as e:
            if e.code == -32601:
                sys.exit("the node does not keep the OP_RETURN index: start it with -opreturnindex")
            if e.code not in TRY_LATER:
                raise
            if str(e) != waiting:             # the messages are constants: safe to print
                print("waiting: %s" % e, file=sys.stderr)
            waiting, more = str(e), False
        if not more:
            time.sleep(1)                     # a ZMQ notification may end the wait sooner, never replace it
except KeyboardInterrupt:                     # Ctrl-C: what was stored, was stored whole
    pass
```

**What it stores.** The table `output` holds each confirmed output under (block hash, txid, vout), with its height;
`gap` holds the ranges the answers listed as gaps; `position` holds the cursor and the `from_height`, which never
changes. Each answer is stored together with its cursor in one transaction, so that after a crash the program asks
for the same page again and stores nothing twice. The copy of the unconfirmed list lives in memory only: after a
restart the program reads the whole list again in one call, as it does after `resync` or a new `epoch`.

**What it does when:**

| Event | What the program does |
|---|---|
| an answer has `more` true | calls again at once |
| an answer has `waiting`, or `more` false | calls again a second later. A notification of `-zmqpubhashblock` or `-zmqpubsequence`, or a new `sequence` in `getopreturninfo`, may bring the call forward, but does not replace the one-second timer: the list of unconfirmed outputs shows a change up to 250 milliseconds after the event, and a fee or payer that becomes known, "full", "confirmed", "mined" and "gone" come without a notification |
| an answer of order "asc" has no `next` | makes the same call again: it keeps its cursor |
| error -5 | the cursor's block left the active chain: it calls with the block hashes of its stored outputs, newest first, until one is accepted, but never with that of its newest stored block, which it may hold in part; then it deletes what it stored above the accepted block in the same transaction as the new answer; if none is accepted, it deletes everything and starts again |
| error -1, -9, -20 or -28 | the index or the node cannot answer now (it is failed, starting, stopping, or busy with slow calls, or a read failed, or the chain changed while it read): it prints the message once and calls again a second later. -9 "Shutting down" comes only from `searchopreturns`, when the node begins to stop during a search: a client of that call needs it in this list. A failed index needs the operator: see [When the index fails](#when-the-index-fails) |
| error -32601 | the node runs without the index: it stops |
| any other error | it stops: the call was wrong (error -8 means a fault in the client) |
| no connection, a reply that ends before it is complete, HTTP 401, or the node's work queue is full | the node is down, stopping, starting or busy, or wrote a new cookie: it tries again every second |
| HTTP 403 | `-rpcwhitelist` refuses the call: it stops |
| a gap | stores the range and goes on: the outputs of those heights are not known. A client that needs them reads them again as [Reading gaps again](#cursors-and-reorganisations) says; one that needs a complete history stops instead |
| the program restarts | goes on from its stored cursor; reads the unconfirmed list from 0 |
| the node restarts, `-reindex`, `-reindex-chainstate` | the calls fail with -28 or wait with `waiting` "node_behind" until the node has connected the cursor's block again, then go on |
| the index is rebuilt (`-opreturnreindex`) | the answers wait with `waiting` "pending" until the index has read the heights after the cursor again, then go on |
| an answer to a `since` above 0 with `resync` true or another `epoch` than the answer before | forgets the copy of the unconfirmed list and calls with 0, which returns the whole list in one answer. An answer to `since` 0, the program's first among them, is always complete and starts the copy, whatever its `epoch` |

`test/functional/tool_opreturn_follow.py` takes the program out of this document and runs it as printed against a
node on regtest: through new blocks, a reorganisation that moves a message into another block, a block that leaves
the chain and is back before the program's next call while the program holds a part of it, a restart of the program,
a restart of the node and a reply of which the program gets only a part. After each of them its table `output` holds
exactly the OP_RETURN outputs of the active chain.

### From unconfirmed to confirmed

An output reaches a client twice: first from the list of unconfirmed outputs, then from `listopreturns` once a block
holds it. To show each output once and count it once:

- **Count, credit or act only on the confirmed feed.** `listopreturns` in order "asc" returns every confirmed output
  exactly once per block that holds it, and only final rows; the list of unconfirmed outputs can lose entries (a
  full list, a restart of the node) and holds outputs that may never confirm. So nothing is missed and nothing is
  counted twice when the unconfirmed list is only shown, never counted.
- **Show the union, by (txid, vout).** An output that the confirmed feed holds is shown as confirmed; one that only
  the copy of the list holds is shown as unconfirmed. The two feeds are not in step: the list's snapshot is published
  at most every 250 milliseconds, so an output can be in `listopreturns` while the list still shows it as
  "unconfirmed" or "confirming", and the other way round.
- **A removal "confirmed"** means that `listopreturns` has the output under `blockhash`: the follower stores it at
  its next call, unless it is far behind or its answers wait (`waiting`). A display that must not let the message
  disappear for that moment keeps the removed entry until the follower has stored the same txid and vout.
- **A removal "mined"** means the index had not recorded the block 30 seconds later; the output reaches the
  follower if and when it does.
- **After a reorganisation** the follower deletes what it stored above the block it goes back to, which lies at or
  below the fork, and the list takes the transactions of the old blocks back as new "unconfirmed" entries if the
  mempool takes them back. The outputs of the blocks that stayed come again through the follower as they were, and a
  transaction that a block of the new branch holds comes again under that block's hash: a service that must not act
  twice compares txid and vout before it acts.

## Rules for clients

- **Later releases may add fields and values.** Ignore result fields you do not know, and read a value you do not
  know as the cautious case: an unknown `waiting` reason as "ask again later", an unknown gap reason as "these outputs
  are not in the index", an unknown `paid_by` type as "no script known", an unknown flag as absent, an unknown state
  as one in which the index does not answer, an unknown reason of a removal from the list of unconfirmed outputs as
  "gone" (the transaction left the list, and nothing more is known).
- **Error messages are constants.** The calls check their own arguments, and no answer or error of theirs repeats
  what the caller sent. Match on the code and the exact message.
- **Cursors are opaque.** Keep a cursor as the string it is; do not build or change one. A block hash is accepted as
  a cursor where this document says so.
- **What a client must never take from a visitor.** The node's RPC server repeats an unknown parameter name in its
  error message, returns the request's `id` in its answer and writes method names to its log. Use positional
  parameters and ids of your own, and never let a visitor choose a method or a parameter name. Check a visitor's
  input yourself before it becomes an argument (a txid or block hash is 64 hex digits, a height a whole number), and
  pass a visitor's search to the node only through a call whose budget you set: `count` and `maxscan`.

## Bytes written by others

Anyone can write anything into an OP_RETURN output: text, markup, links, control characters, invalid UTF-8, or
megabytes of data made to look like something else. The calls return every such byte in hex only, so that no answer
holds a byte of the chain as text: everything the six calls produce, results and errors alike, is 7-bit ASCII. A
client that turns the bytes into something people see takes over that care:

- **Decode only what the node marks as text.** Decode `data` as UTF-8 only when its flags include `utf8`, and then
  with a strict decoder. Any other data is bytes: show its size or its hex, never a guess at its text. The flags
  describe the whole script. The `data` of a row with `truncated` true is cut and can end inside a character: decode
  it leniently or drop its unfinished last character, or read the whole with `gettxopreturns`.
- **Show it as text, nothing more.** Never insert it into HTML, a terminal, a log or a command without escaping it
  for that place; never make a link, an address, a payment request or a command from it; never execute it, open it
  as a file or pass it to a program that guesses a format.
- **Make what is invisible visible.** Replace control characters, direction controls (they can make text read in
  another order), invisible and zero-width characters with a visible mark, and bound the length you show. The
  function `preview` of [the complete client](#following-the-chain-and-the-mempool-a-complete-client) does most of
  this for a terminal: it replaces control, format and separator characters. It does not catch blank letters such as
  U+3164, stacked combining marks or letters that look like others.
- **Addresses are facts about coins.** `paid_by.address` and the addresses of `prevouts` are made by the node from a
  script, so they hold only base58 or bech32 characters. They say which coin paid, not who wrote the data or who the
  writer claims to be; show them as such, and never take a name, a ticker or an address written in the data as proof
  of anything.
- **Bound what you keep.** A transaction can carry close to the block's size in OP_RETURN data. Store sizes and
  hashes before contents, and set your own limits on what you keep and show.

## Service accounts and -rpcwhitelist

The six calls are ordinary JSON-RPC calls behind the RPC server's authentication: the cookie file, `-rpcauth`, or
`-rpcuser` and `-rpcpassword`. The RPC server listens on the local computer unless `-rpcbind` and `-rpcallowip` say
otherwise, and serves no TLS: do not expose it to untrusted networks such as the public internet. A service on
another computer reaches the node through a private network or a tunnel, and its users' browsers never talk to the
node.

Give each service that reads the index a user of its own, with a password made by `share/rpcauth/rpcauth.py`, and a
whitelist that names exactly the calls it needs:

```
rpcauth=explorer:<salt>$<hash>
rpcwhitelist=explorer:getopreturninfo,listopreturns,getblockopreturns,gettxopreturns,getmempoolopreturns,getblockcount,getbestblockhash,getblockhash,getblockheader
rpcwhitelistdefault=0
```

- A user with a whitelist may call only the methods its list names; a call outside it is answered with HTTP 403. New
  calls are on nobody's list until an operator adds them, so a user restricted before the upgrade gains nothing.
- As soon as any `-rpcwhitelist` is set, every user without one, the cookie's user among them, may call nothing,
  unless `-rpcwhitelistdefault=0` is set as above.
- A whitelist cannot limit arguments: the limits of each call are in the call itself.
- `searchopreturns` is left out of that example on purpose: a service that passes its visitors' searches to the node
  hands them the node's two slots for slow calls. Add it for a service that needs it.
- A data directory set up by v3.3.0 or an earlier release can hold a `ferrite.conf` that the node wrote itself, with
  an `rpcuser` and an `rpcpassword` line that have the same values on every such installation. Remove both lines, or
  replace them with an `rpcauth` line of your own, before the node serves anything: while they are there, every
  program on the computer that knows those values can use the node's RPC, and the node writes no cookie file.

## When the index fails

The index fails alone: the node, its wallet and its peers go on. `getopreturninfo` then shows `state` "failed" and an
`error`, ferrited and ferrite-qt set the node's warning ("The OP_RETURN index has failed and is no longer updated.
See getopreturninfo."), and `debug.log` has a line `OP_RETURN index: state FAILED (<REASON>)`. `listopreturns`,
`searchopreturns`, `getblockopreturns` and `gettxopreturns` fail with -1 "The OP_RETURN index has failed, see
getopreturninfo", so that no service reads a frozen index as current; `getopreturninfo` and `getmempoolopreturns`
go on answering.

| `error` | What happened | What the operator does |
|---|---|---|
| `open_failed` | its database could not be opened | look in `debug.log` for the cause (permissions, a file in the way, a damaged database), remove it, and restart the node |
| `newer_format` | a newer release of the node wrote it | run that release again, or rebuild the index with `-opreturnreindex` |
| `other_chain` | it belongs to another chain, for example after files were copied between data directories | rebuild it with `-opreturnreindex` |
| `write_failed` | a write failed | check the disk and its free space, then restart the node |
| `read_failed` | a read of its files failed twice, the second time by the index's own thread | check the disk, then restart the node |
| `internal` | an unexpected error | restart the node, and report it with the lines of `debug.log` that begin with `OP_RETURN index:` |

After a restart the index opens again and goes on from what it holds. If it fails again, the operator rebuilds it with
`-opreturnreindex` (once: remove the option after that start). A rebuild reads the blocks on disk again, newest
first: on a pruned node the outputs of blocks that are no longer on disk are lost. The clients' cursors stay valid
across a restart and a rebuild: a follower waits until the index has read the heights after its cursor, and goes on.

A disk that is nearly full does not make the index fail: it pauses (state `paused_low_disk`), writes nothing, keeps
answering from what it holds, and goes on when there is space again. If the newest block it has recorded leaves the
active chain meanwhile, `listopreturns`, `searchopreturns`, `getblockopreturns` and `gettxopreturns` fail with -1
"The chain changed while reading, try again" until then, while `getopreturninfo` and `getmempoolopreturns` go on
answering: a paused index does not follow a reorganisation. An error -20 "The OP_RETURN index could not be
read" in a call, with `read_errors` growing, is a read that failed once; the call can succeed when it is made again,
and only if the index's own thread fails to read the same data does the index fail.

## Why the search compares bytes only

`searchopreturns` compares bytes exactly: no case folding, no handling of invisible characters and no pattern
language. The text and pattern searches of the FEXT tab need the GUI's Unicode tables and its pattern language. Over
RPC that language would become an interface that other programs depend on and that would have to stay stable, with
every rule about which characters count as equal, so this release offers byte-exact keys only. A client that needs
more searches with byte-exact keys that cover every form it wants, or reads the outputs with `listopreturns` and
tests them itself. Further keys can be added later without changing the call.
