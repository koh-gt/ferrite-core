# The OP_RETURN index and its RPC calls

The OP_RETURN index keeps every OP_RETURN output of the active chain in a database of its own, so that programs can
read messages, token inscriptions and other data written into OP_RETURN outputs without scanning blocks. Block
explorers, the relay server of a messenger and indexers of layer-2 tokens read it through RPC calls. The FEXT tab of
ferrite-qt-fext shows it.

This document describes the index's options, its states, and its RPC calls `getopreturninfo`, `listopreturns`,
`searchopreturns`, `getblockopreturns`, `gettxopreturns` and `getmempoolopreturns`. The calls are marked EXPERIMENTAL in this release:
their shapes may change once their first users have tried them.

## Switching it on

| Option | Meaning |
|---|---|
| `-opreturnindex` | keep the index (default: 0 in ferrited and ferrite-qt; 1 in ferrite-qt-fext, 0 there with `-disablewallet`) |
| `-opreturnmaxsize=<n>` | keep the index under `<n>` MiB by removing its oldest outputs: 0 for no limit, or 100 to 4194304 (default: on a pruned node the larger of the prune target and 1024, and 1024 with manual pruning; otherwise 0) |
| `-opreturnmempool` | keep the unconfirmed OP_RETURN outputs of the node's mempool in a list in memory (default: 1). In ferrited and ferrite-qt it has an effect only while the index is kept |
| `-opreturnreindex` | delete the index at start and build it again from the blocks on disk; on a pruned node the outputs of deleted blocks are lost |

Each option also works under a second name (`-fextindex`, `-fextmaxsize`, `-fextmempool`, `-fextreindex`), which `-help`
does not list. The index lives in `indexes/opreturn` in the network's data directory. Its lines in `debug.log` begin
with `OP_RETURN index:`.

The index works on pruned nodes, and keeps the outputs it has recorded after their blocks are deleted. Blocks that
were deleted before it read them stay gaps (see below), until `-reindex` downloads them again.

The RPC calls exist only while the node keeps the index. Without it, each answers error -32601 "Method not found", and
`help` does not list them. They are in the `blockchain` category of `help`.

## States

When it is switched on, the index writes each block the node connects, and reads the blocks connected before it ran,
newest first, while it has nothing newer to write. `getopreturninfo` says which state it is in:

| State | Meaning |
|---|---|
| `running` | nothing is left to read: every height from its floor up to its tip is covered, or is a gap that will not fill by itself |
| `backfilling` | older blocks are still being read; `backfill_height` is the next height it reads |
| `paused_low_disk` | the disk has too little free space; the index writes nothing, its tip stays behind the node's, and it looks again every ten seconds. What it wrote stays readable |
| `failed` | it stopped because of an error, which `error` names; what it wrote stays readable. The node goes on without it, and ferrited and ferrite-qt set the node's warning ("The OP_RETURN index has failed and is no longer updated. See getopreturninfo.") |
| `opening`, `off`, `stopping`, `stopped` | seen in ferrite-qt-fext, whose tab can switch the index off and on while the program runs |

Failure reasons: `open_failed` (its database could not be opened), `newer_format` (a newer version made it),
`other_chain` (it belongs to another chain), `write_failed`, `read_failed` (a read failed twice, the second time by
the index's own thread) and `internal`. An operator restarts the node, which opens the index again, and rebuilds it
with `-opreturnreindex` only if it fails again.

### Gaps

A height from 0 up to the index's tip whose outputs the index does not hold is in a gap, with a reason:

| Reason | Meaning | Can it be covered later |
|---|---|---|
| `pending` | not read yet | yes: the index reads it in this run |
| `pruned` | the block was deleted before the index read it | only after `-reindex`, which downloads the blocks again |
| `unreadable` | the block could not be read from disk, or failed its check | at the next start, if the read then succeeds |
| `skipped` | left unread because the index tracks too many separate ranges | after a restart |
| `trimmed` | below the index's floor: removed to stay under `-opreturnmaxsize` | only by rebuilding the index with `-opreturnreindex` while the blocks are on disk |

## getopreturninfo

Returns the state of the index. It takes no argument, reads no file, takes none of the node's locks and never waits:
it copies the index's status, its newest 100 gaps and the counters of the list of unconfirmed outputs. A poller can
call it about once a second and compare `sequence` with the value it saw last; the answer stays under 100 KB.

| Field | Present | Meaning |
|---|---|---|
| `state` | always | as above |
| `error` | when `state` is `failed` | the failure reason |
| `synced` | always | true only while the state is "running" and the index has recorded the node's best block, with nothing older left to read; false in any other state, also when the index is paused at the node's best block. It says nothing about the node's own download |
| `initialblockdownload` | always | whether the node is in its initial block download (true until the node has told the index its state) |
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
ferrite-cli getopreturninfo
```

Its only errors are those every call can get before it runs: -28 while the node starts, and -1 with the call's help
when an argument is passed.

## listopreturns

```
listopreturns "order" ( "cursor" count from_height to_height verbosity )
```

Returns the OP_RETURN outputs of the active chain from the index, a page at a time: order `"desc"` newest first, for
pages that people read, and order `"asc"` oldest first, for following the chain. The witness commitment of each
block's coinbase is never an output here; every other OP_RETURN output is, also an empty one, a non-standard one and
one that burns coins.

| # | Argument | Default | Accepted |
|---|---|---|---|
| 1 | `order` | required | `"asc"` or `"desc"`. There is no default, so that a client cannot turn round by mistake |
| 2 | `cursor` | `""` | `""` or null for none; the `next` of an earlier answer of the same order; or a block hash, meaning that whole block is done |
| 3 | `count` | 100 | 1 to 1000 outputs |
| 4 | `from_height` | 0 | 0 to 2147483647: the lowest height to include |
| 5 | `to_height` | the index's tip | 0 to 2147483647, not below `from_height`: the highest height to include; above the tip it is the tip |
| 6 | `verbosity` | 1 | 0: neither data nor output script; 1: `data`; 2: `data` and `script` |

`from_height` and `to_height` are not part of a cursor: they apply to each call. Numbers are JSON numbers without a
fraction or an exponent; ferrite-cli sends them as such.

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
`flags` (any of `push_only`, `parse_error`, `empty`, `utf8`, `multi_push`, `number_push`, `over_83`), the
transaction's `inputs`, `outputs`, `opreturns` and `vsize`, its `fee` (omitted when it is not known, and for a
transaction that moves coins into MWEB, part of whose fee is paid there), `paid_by` (the coin its first input spends:
`type` "script", "coinbase", "hogex", "pending" or "unavailable" (the block's undo data was pruned or could not be
read), and for "script" the coin's `script` in hex and its `address` when it has one), and at verbosity 1 and 2 `data` (the bytes of every data push after OP_RETURN, joined; for
a script that is not push-only, every byte after OP_RETURN), at verbosity 2 `script`. `paid_by` says which coins paid
for a transaction, not who wrote its data.

Every answer is true of the active chain at one moment, up to `tip`: the call reads with one snapshot of the index,
and checks at its end that the index's tip block is on the active chain. If the chain changed while it read and the
index has not followed yet, it waits for the index and reads once more, and then fails with -1 "The chain changed
while reading, try again".

### Pages for people: newest first

Call with order `"desc"` and no cursor for the newest outputs, and with the `next` of an answer for the page below
it. `next` is given while `more` is true; at the bottom of the heights it is omitted. A gap of any reason is listed
in `gaps` and passed; below the index's floor the answer lists one `trimmed` gap and ends. A newest-first page does
not learn of a reorganisation above its cursor: each row carries `blockhash`, and the answer carries `tip`.

### Following the chain: oldest first

A follower calls with order `"asc"`, no cursor and the `from_height` it wants, and then again and again with the same
order and `from_height` and with the `next` of the answer before. It stores each answer's rows together with that
`next`, in one transaction of its own database, keyed by (block hash, txid, vout). It calls again at once while
`more` is true, a second later when the answer has `waiting`, and otherwise when it is woken: by the ZMQ topics
`hashblock` or `sequence`, `-blocknotify`, or by polling `getopreturninfo` and comparing `sequence`.

An oldest-first answer never passes a height the index will still read, and never returns an output whose
transaction's coins are still being looked up: it stops before either, with `waiting` `{"reason": "pending",
"height": ...}` and a `next` before it. So every row it returns is final, and nothing is skipped. It also says
`waiting` pending when it reached the index's tip while the node already has the next block. Heights with the other
reasons are listed in `gaps` and passed each time an answer passes them; some can be covered later (see "Gaps"), and
a follower that wants their outputs keeps the ranges and reads them again with order `"desc"`, from a stored block
hash above them as the cursor.

A cursor names a block. When that block has left the active chain the call fails with -5 "Cursor block is not in the
active chain", and never goes on silently on another branch. The follower then calls again with the block hash of
its newest stored output as the cursor and, while that also gives -5, with the hash of the next older block it
stored; a call that fails with -1, -20 or -28 is made again with the same hash. When a call succeeds, the follower
deletes what it stored above that block and stores the answer, in one transaction. If no stored block is accepted, it
deletes everything and starts again without a cursor. It never compares hashes itself between calls: a second
reorganisation in between would go unnoticed. A transaction mined again in another block after a reorganisation is
returned again, under the new block's hash; a service that must not act twice on a message compares txid and vout.

When the node has not connected the cursor's block yet (it is starting, syncing or reindexing, or lost its newest
blocks in a crash), the answer is an empty page with `waiting` `{"reason": "node_behind", "height": ...}` and the same
cursor as `next`: the follower keeps its data and asks again later.

With these rules, after every answer it has stored, a follower holds exactly the OP_RETURN outputs of the chain of
its cursor's block from `from_height` up to that block, each once, but those of the heights it was told were gaps.
This holds across new blocks, restarts of the node, `-reindex`, `-reindex-chainstate`, `-opreturnreindex`, an index
still reading older blocks, and reorganisations. No time is promised.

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

The index's state is checked first, then the arguments in their order.

### Limits and costs

An answer holds at most `count` outputs and 1048576 bytes of scripts, counted before hex: the paying script of
each output (`paid_by.script`), at verbosity 1 and 2 its whole output script, which is read to find the data (a
script can be much longer than its data), and at verbosity 2 its data once more. It holds at least one output: its
first output is returned whole whatever its size, so one output near the block size adds about 2 MB of hex. It lists at most 100 gaps. It waits at most 2 seconds in all for the
index; reading from disk is bounded in bytes, not in time. It reads the outputs it returns in ranges of at most 64,
the rest of the range it ends in (at most 63 outputs), and for a range that begins inside a transaction that
transaction's first output; and the scripts only of the outputs it returns. It takes the node's main lock only for
short lookups in the block index, never while it reads the index.

## searchopreturns

```
searchopreturns filter "order" ( "cursor" count from_height to_height verbosity maxscan )
```

Searches the outputs that `listopreturns` returns for those whose data, payer, size or flags match a filter, a page
at a time, so that a service can follow only the outputs it needs (for example the inscriptions of one token
protocol) without an index of its own. The search compares bytes exactly: there is no case folding, no handling of
invisible characters and no pattern language. The text and pattern searches of the FEXT tab need the GUI's Unicode
tables and its pattern language; over RPC that language would become an interface that must stay stable, so this
release offers byte-exact keys only. Further keys can be added later without changing the call.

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
| `paid_by` | an address of this chain, or a script in hex of 1 to 10000 bytes; not an MWEB address | the coin its transaction's first input spends has this script; an output whose payer is "pending", "unavailable", "coinbase" or "hogex" never matches |
| `min_data_size`, `max_data_size` | 0 to 1000000, the first not above the second | its `data_size` is in the range |
| `flags` | an array of one or more flag names | it has all of them |
| `not_flags` | an array of one or more flag names | it has none of them |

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

Order `"asc"` follows as `listopreturns` does: a follower with one filter, the same `from_height` and the `next` of
the answer before gets every matching output once, and none of them changes later. Its page ends before a block the
index has not read and before an output whose transaction still has a coin to look up, whether that output would
match or not.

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

The index's state is checked first, then the arguments in their order, the filter's keys before its values.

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
(`decoderawtransaction` decodes it), and `prevouts` lists the coins the first 1000 inputs spend, in input order, each
with its `state` ("known", "pending", "unavailable" or "none" for a coinbase input) and, when known, its `value`,
`address`, `script`, `script_size`, `height` and `coinbase`. `height` is absent for a coin that an unconfirmed
transaction made.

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
such call at that moment gets -1 at once. A client that goes away does not end its call sooner: the call ends when the mempool answers or the 2
seconds run out. It takes the node's main lock only for short lookups in the block index, never while it reads the
index.

## getmempoolopreturns

`getmempoolopreturns ( since count verbosity )` returns the unconfirmed OP_RETURN outputs that the node keeps in
memory (`-opreturnmempool`) as a list of changes, so that a client, such as a messenger's relay server, can keep an
exact copy and show messages before a block holds them. It reads one snapshot of the list, which the node publishes
at most every 250 milliseconds: it reads no file, takes none of the node's locks and never waits. It answers whatever
the index's state is, also while the index has failed, and in ferrite-qt-fext, whose tab switches the two apart,
while the index is off.

| # | Argument | Default | Accepted |
|---|---|---|---|
| 1 | `since` | 0 | 0 to 9007199254740991: the changes with a sequence number above this are returned. Pass the `next` of the answer before, of the same epoch; 0 returns the whole list in one answer and no removals |
| 2 | `count` | 100 | 1 to 1000 outputs; the outputs of one transaction are never split. Not applied to `since` 0 |
| 3 | `verbosity` | 1 | 0: neither data nor output script; 1: `data`; 2: `data` and `script`; both from the first 4096 bytes of the script |

Every change of the list has a sequence number: a transaction joins it, changes, or leaves it. A transaction changes
when its paying coin and fee become known (they are looked up soon after it arrives; until then `paid_by` is
"pending" and `fee` is absent), when a block of the active chain holds it (`state` "confirming", with that block's
`height` and `blockhash`), and when that block leaves the chain again (`state` "unconfirmed"). After each change all
its outputs are returned again with the new `sequence`: keep one entry per txid and vout.

| Field | Meaning |
|---|---|
| `epoch` | 16 hex digits, chosen anew whenever the list starts again (at node start, or when it is switched off and on). Sequence numbers of different epochs cannot be compared |
| `resync` | true when `since` is older than the removals the list remembers (the last 4096) or above its last change; the answer then holds no change, `next` is 0, and `more` is true when the list has changed since it started, so whenever it holds anything |
| `transactions` | the number of transactions in the list |
| `dropped` | the transactions that left the list (reason "full") or that it did not take because it was full, since it started |
| `rows` | the outputs of the transactions added or changed after `since`, oldest change first. Each has `txid`, `vout`, `sequence`, `time` (when the node's mempool took the transaction), `state`, `height` and `blockhash` (while confirming), `pegin`, `truncated` (the script is longer than 4096 bytes: `data` and `script` hold what its first 4096 bytes give, and `gettxopreturns` returns all of it), and the fields of a row of `listopreturns` that do not name a block: `value`, `script_size`, `data_size`, `flags`, `inputs`, `outputs`, `opreturns`, `vsize`, `fee`, `paid_by` ("unavailable" when the node does not have the coin), `data` and `script` |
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

A client keeps the epoch, `since` and its copy, and loops:

```
a = getmempoolopreturns(since, 1000)
if since > 0 and (a.resync or a.epoch differs from the epoch kept):  forget the copy;  since = 0;  call again
keep a.epoch
for each r in a.removed:  delete every entry of r.txid
for each row in a.rows:   put it in the copy under (txid, vout), replacing what was there
since = a.next
if a.more:  call again at once;  otherwise call again after a second
```

An answer to `since` 0 is always complete and starts the copy, whatever its `epoch`. Only an answer to a `since`
above 0 that has `resync` true or another `epoch` than the answer before makes the client forget its copy and call
with 0.

A notification of `-zmqpubsequence` may bring the next call forward, but does not replace the timer: the list
shows a change up to 250 ms after it, and a fee or payer that becomes known, "full", "confirmed", "mined" and "gone"
come without one.

The removals go first: a transaction that left and came back has a row with a higher sequence number than its
removal. After an answer with `more` false the copy is the list as the node published it last. What a client sees:

- **A message confirms.** Its row comes again as "confirming", usually for a moment only, and the transaction leaves
  as "confirmed" with the `blockhash` under which `listopreturns` has it. While it is confirming its outputs can
  already be in `listopreturns`: a chat that shows both feeds shows a transaction once, by its txid.
- **Its block leaves the chain before the index recorded it.** The row comes again as "unconfirmed". If the mempool
  does not take the transaction back, because it conflicts with the new chain, it leaves as "gone" one to two
  minutes later.
- **It confirmed, then its block left the chain.** The mempool takes it back, and it joins the list again as a new
  entry, "unconfirmed"; mined again, it leaves again as "confirmed", with its new block. A follower of
  `listopreturns` meanwhile gets error -5 for a cursor in the old block and recovers as that call says.
- **Mined in both branches of a reorganisation.** The row goes from "confirming" in the one block to "confirming" in
  the other, without leaving the list.
- **The node restarts, or the list is switched off and on.** A new `epoch`, and sequence numbers start again: read
  from 0. Messages that confirmed meanwhile are in `listopreturns`.
- **The list is full.** It keeps up to 1000 transactions, 4000 OP_RETURN outputs and 8 MiB of scripts, and up to 356
  transactions, 1024 outputs and 4 MiB more while new ones wait for their coins to be looked up. The transactions
  that pay the lowest fee rates leave ("full") or are not taken, and `dropped` counts them; their outputs reach
  `listopreturns` once they are mined. A client that falls more than 4096 removals behind gets `resync`.

| Code | Message |
|---|---|
| -8 | since must be a whole number from 0 to 9007199254740991 |
| -1 | The list of unconfirmed OP_RETURN outputs is off |

and those of `listopreturns` for `count` and `verbosity`. The list's state is checked first, then the arguments in
their order. The list is off with `-opreturnmempool=0`, until it has started, and in ferrite-qt-fext while its tab
has switched it off.

Limits and costs: after a `since` above 0, an answer holds at most `count` outputs and 1000 removals, and ends
before a transaction whose outputs would take it above 1048576 bytes of scripts, counted before hex: the paying
script of each output, at verbosity 1 and 2 its kept script (the data is taken from it), and at verbosity 2 its data
once more. Its first transaction is returned whole, whatever its number of outputs and its size. The answer to
`since` 0 is never cut, so that a client that starts again after `resync` is up to date after one call: it holds the
whole list, up to 5024 outputs and 12 MiB of kept scripts, which verbosity 1 writes once in hex and verbosity 2
twice. Each row also holds its transaction's paying script, which can have up to 10000 bytes and which the list's
limit on scripts counts once for a transaction. Where transactions are standard, as on the main network, read from 0
at verbosity 0 for a small first answer, and use `gettxopreturns` for the data of a transaction. Besides the answer,
the call sorts the list's changed entries (at most 1356) by sequence number and searches the removals it remembers
once.

## Rules for clients

- **Later releases may add fields and values.** Ignore result fields you do not know, and read a value you do not
  know as the cautious case: an unknown `waiting` reason as "ask again later", an unknown gap reason as "these outputs
  are not in the index", an unknown `paid_by` type as "no script known", an unknown flag as absent, an unknown state
  as one in which the index does not answer, an unknown reason of a removal from the list of unconfirmed outputs as
  "gone" (the transaction left the list, and nothing more is known).
- **Error messages are constants.** The calls check their own arguments, and no answer or error of theirs repeats
  what the caller sent. Match on the code and the exact message.
- **A service account.** A user restricted with `-rpcwhitelist` may call only the methods its list names; new calls
  are on nobody's list until an operator adds them. Give each service that reads the index a user of its own
  (`-rpcauth`) whose list names the calls it needs, for example
  `rpcwhitelist=explorer:getopreturninfo,listopreturns,getblockopreturns,gettxopreturns,getmempoolopreturns,getblockcount,getbestblockhash,getblockhash,getblockheader`.
  `searchopreturns` is left out of that example on purpose: a service that passes its visitors' searches to the node
  hands them the node's two slots for slow calls. Add it for a service that needs it.
- **Bytes written by others.** Data and scripts are returned in hex only, because anyone can write them and they need
  not be text. Decode `data` as text only when its flags include `utf8`, with a strict UTF-8 decoder, and treat the
  result as untrusted text: never as HTML, a link, a command or a payment request; replace control, direction and
  invisible characters with a visible mark; and bound how much of it you show.
- **What a client must never take from a visitor.** The node's RPC server repeats an unknown parameter name in its
  error message, returns the request's `id` in its answer and writes method names to its log. Use positional
  parameters and ids of your own, and never let a visitor choose a method or a parameter name.
