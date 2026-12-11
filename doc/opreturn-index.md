# The OP_RETURN index and its RPC calls

The OP_RETURN index keeps every OP_RETURN output of the active chain in a database of its own, so that programs can
read messages, token inscriptions and other data written into OP_RETURN outputs without scanning blocks. Block
explorers, the relay server of a messenger and indexers of layer-2 tokens read it through RPC calls. The FEXT tab of
ferrite-qt-fext shows it.

This document describes the index's options, its states, and the RPC calls that exist so far. The calls are marked
EXPERIMENTAL in this release: their shapes may change once their first users have tried them.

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

## Rules for clients

- **Later releases may add fields and values.** Ignore result fields you do not know, and read a value you do not
  know as the cautious case: an unknown gap reason as "these outputs are not in the index", an unknown state as one
  in which the index does not answer.
- **Error messages are constants.** The calls check their own arguments, and no answer or error of theirs repeats
  what the caller sent. Match on the code and the exact message.
- **A service account.** A user restricted with `-rpcwhitelist` may call only the methods its list names; new calls
  are on nobody's list until an operator adds them. Give each service that reads the index a user of its own
  (`-rpcauth`) whose list names the calls it needs, for example
  `rpcwhitelist=explorer:getopreturninfo,getblockcount,getbestblockhash,getblockhash,getblockheader`.
- **What a client must never take from a visitor.** The node's RPC server repeats an unknown parameter name in its
  error message, returns the request's `id` in its answer and writes method names to its log. Use positional
  parameters and ids of your own, and never let a visitor choose a method or a parameter name.
