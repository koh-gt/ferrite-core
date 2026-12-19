<!-- The sections of the v4.0.0 release notes on the OP_RETURN index: they go under "Changes in v4.0.0" of
     doc/ferrite-release-notes/release-notes-4.0.0.md, the first two under "New features", the third under
     "RPC", and the last under "Documentation". -->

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
again, `-opreturnindex` together with `-opreturnreindex` for one start rebuilds it.

#### Pruned nodes
The index works on pruned nodes and keeps the outputs it has recorded after their blocks are deleted, up to its size
limit, which is on by default there. Blocks that were deleted before the index read them, for example because it was
switched on after the node had pruned, stay gaps in its history until `-reindex` downloads them again, and so do the
outputs removed for the size limit until `-opreturnreindex` while the blocks are still on disk; the calls report every
such gap. On a pruned node the payer of a transaction can also be unknown, when the block's undo data was deleted
before the index looked it up. A service that needs the complete history of OP_RETURN outputs, such as an indexer of
tokens, runs a node that does not prune.

### RPC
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

### Documentation
`doc/opreturn-index.md` describes the index, its options, states and gaps, each call, cursors and reorganisations, a
complete client that follows the chain and the mempool, the safe handling of the bytes, service accounts and what an
operator does when the index fails. `doc/fec-20.md` tells the authors of indexers of FEC-20 tokens how to read the
operations through the node, and sets out the FEC-20 rules, a draft in the convention's repository at the time of this
release, point by point: what the draft decides, what it leaves open, and what the reference reader does.
`contrib/opreturn/fec20_reader.py` is that reader, an example to read and to test against: it follows the rules that
the draft decides and names its own choice for each point that the draft leaves open.
