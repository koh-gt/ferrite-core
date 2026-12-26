# fec20_reader.py: a reference reader of FEC-20 tokens

`fec20_reader.py` reads FEC-20 token operations from a Ferrite Core node and prints the balances. It is an example to
read and to test an indexer against, not a product: it keeps its whole history in one JSON file and applies it again
from the start after a reorganisation, which is simple to check but slow for a long history.

FEC-20 is a convention for tokens written as JSON into OP_RETURN outputs. The README of the repository
[koh-gt/fec-20-fext](https://github.com/koh-gt/fec-20-fext) describes it, and the FEC-20 rules in that repository, a
draft at the time of this release ([pull request 1](https://github.com/koh-gt/fec-20-fext/pull/1)), complete the
README with the rules an indexer applies. The node interprets nothing of it. [doc/fec-20.md](../../doc/fec-20.md)
explains what the node offers an indexer, and sets the draft's rules point by point beside what this reader does. The
reader follows every rule that the draft decides. For each point that the draft leaves open, it makes a choice of its
own, stated at the top of the script, most of them as a named constant. **These choices are this example's, not the
convention's rules**: an indexer that must agree with others applies what the convention's authors decide.

## Running it

It needs Python 3.8 or later and nothing beyond its standard library, and a node that keeps the OP_RETURN index and
does not prune:

```sh
ferrited -opreturnindex
python3 contrib/opreturn/fec20_reader.py --state fec20-state.json --once
```

**Upgrading from format 2.** Keep the old file. It can lack a transfer's P2MR destination or operations missed
during a reorganisation. The reader refuses it without writing to it. Choose a new, unused path such as
`--state fec20-state-v3.json` and run the reader with the same network and `--from-height` as before. Let it
catch up before using the balances. Use the new path on subsequent runs. Changing the format number in the old
file cannot restore the missing information.

`--once` prints the balances once the reader has caught up with the node, and ends. Without it, the reader runs until
it is stopped with Ctrl-C, which loses nothing, and prints the balances each time it has caught up and they changed.
While it waits for the node, it says so once on standard error. Run it again with the same `--state` file and it goes
on where it stopped. The output is JSON: for each token, under its ticker as its deploy wrote it, its `dec`, `max`,
`lim` and `minted`, and the `balances` of the addresses that hold some. `max`, `lim`, `minted` and each balance are
strings of decimal digits, with a point and exactly `dec` digits after it for a token with decimals (`"2.50"` for a
`dec` of 2); `through` is the newest block it has read.
`--verbose` says on standard error what each candidate output did.

| Option | Meaning |
|---|---|
| `--state FILE` | the file that keeps the reader's position and state (required) |
| `--rpcurl http://HOST:PORT/` | the node (default: this computer, at the RPC port of the chosen network) |
| `--datadir DIR` | the node's data directory, whose `.cookie` the reader reads for a node on this computer |
| `--rpcuser USER`, `--rpcpassword PASSWORD` | a user of the node's RPC, for example a service account; asked for when only the user is given |
| `--testnet`, `--regtest` | the test network, or a regression test network |
| `--from-height N` | the first height to read (default 0); a state file remembers it |

The reader connects only to the host and port it is given, uses no proxy and follows no redirect. It reads the
cookie only for a node on this computer (a loopback address or `localhost`), and reads it again before each call,
because the node writes a new one at every start. It calls only `getblockhash`, `searchopreturns`, `gettxopreturns`,
`decoderawtransaction`, `getdescriptorinfo` and `deriveaddresses`, and changes nothing on the node. A service account
for it:

```
rpcauth=fec20:<salt>$<hash>
rpcwhitelist=fec20:getblockhash,searchopreturns,gettxopreturns,decoderawtransaction,getdescriptorinfo,deriveaddresses
rpcwhitelistdefault=0
```

## How it follows the chain

It follows `searchopreturns` in order "asc" with one filter that never changes, as the follower loop of
[doc/opreturn-index.md](../../doc/opreturn-index.md) does, and keeps every candidate output with the facts its
operation depends on: the data, the flags and sizes of its script, the sender (`paid_by`), whether another output of
the transaction holds an FEC-20 operation and, for a transfer, the receiver. It reads the last two from the
transaction's outputs, with `gettxopreturns` at verbosity 2 and `decoderawtransaction`, for a transfer and for a
transaction with more than one OP_RETURN output. It reads such a transaction once, however many candidates it holds,
and finds what each of them needs in one pass over its outputs: the time a transaction takes is in proportion to its
size, at most 1,000,000 bytes without its witness, whatever the number of its candidates. A transaction with more than
one FEC-20 operation, valid or not, carries none for the reader: its choice on a point that the draft leaves open. A
receiver's address is taken as `paid_by` takes a sender's: for an output that pays to a public key, the reader gets
the address of the key's hash with `getdescriptorinfo` and `deriveaddresses`. Each page is saved together with the
new cursor: the reader writes the whole state to a new file and puts it in place of the old one, so that a crash
leaves the old state or the new one, never a mix.

- **A reorganisation**: the call fails with -5; the reader calls with the block hashes of the candidates it keeps,
  newest first, until the node accepts one, drops the candidates above it, and applies the rest again from the first.
  It never calls with the hash of the newest block it keeps candidates of: a page can end inside a block, so it may
  keep that block in part, and the node's answer to a block hash goes on after all of that block.
- **A restart of the reader**: it reads its state file, applies the candidates again and goes on from its cursor.
- **A restart of the node, `-reindex`, a rebuilt index**: the calls fail with -28 (or -9, when the node begins to stop
  during a search), or the answers wait, until the node and the index have caught up again; the reader waits with
  them.
- **A gap, or a payer the node does not know** ("unavailable"): the balances cannot be complete, so the reader stops
  with an error before it saves that page. Run it on a node that does not prune.
- **A state file that is not the reader's, or one of another version of the reader, another chain, another
  `--from-height` or another filter**: the reader refuses it with one line, as it does a `--state` in a directory that
  does not exist or cannot be written.

## Testing

`test/functional/tool_opreturn_reader.py` runs the reader against a regtest node through the three examples of the
convention's README, byte for byte, more deploys, mints and transfers, an invalid operation of each kind, a case for
each rule of the draft and each choice and reading of the reader, operations on which a right and a wrong reading of
a rule differ, a transfer to an output of every type that the node names (the reader credits it to the address that
the node's `paid_by` gives the coin of that output, or to nobody when the coin has none), a reorganisation that
undoes a transfer and a restart of the reader in the middle of the history, and
compares its balances with a model of the same rules and choices in the test. Six points have no case of their own:
which address is the sender, which the reader takes from the node's `paid_by` (in the test, the first input of each
operation's transaction spends a coin of an ordinary address, or the transaction is a coinbase); that only an
operation in a block counts, as the reader reads only the rows of blocks; the order of the operations of one
transaction, which changes nothing for this reader, as none of several operations of a transaction counts; the
signature hash type of the first input, which the reader does not check; that the HogEx, which holds the data sent
out of MWEB by every peg-out of a block, is one transaction like any other (the test's wallet cannot send data out of
MWEB); and that operations at every height count (every operation of the test is above height 200).

`test/functional/tool_opreturn_follow.py` runs the reader as the service account above, with three mints in one block
read one at a time: the block leaves the chain while the reader keeps a part of it and is back before the reader's
next call, and the reader must count all three mints.
