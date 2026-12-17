# fec20_reader.py: a reference reader of FEC-20 tokens

`fec20_reader.py` reads FEC-20 token operations from a Ferrite Core node and prints the balances. It is an example to
read and to test an indexer against, not a product: it keeps its whole history in one JSON file and applies it again
from the start after a reorganisation, which is simple to check but slow for a long history.

FEC-20 is a convention for tokens written as JSON into OP_RETURN outputs, described in the README of the repository
[ferritecoin/fec-20-fext](https://github.com/ferritecoin/fec-20-fext). The node interprets nothing of it.
[doc/fec-20.md](../../doc/fec-20.md) explains what the node offers an indexer, and lists the points that the
convention's README leaves open. The reader settles each point it had to settle with an assumption, stated at the top
of the script, most of them as a named constant. **The assumptions are this example's, not the convention's rules**:
an indexer that must agree with others applies the rules the convention's authors set.

## Running it

It needs Python 3.8 or later and nothing beyond its standard library, and a node that keeps the OP_RETURN index and
does not prune:

```sh
ferrited -opreturnindex
python3 contrib/opreturn/fec20_reader.py --state fec20-state.json --once
```

`--once` prints the balances once the reader has caught up with the node, and ends. Without it, the reader runs until
it is stopped with Ctrl-C, which loses nothing, and prints the balances each time it has caught up and they changed.
While it waits for the node, it says so once on standard error. Run it again with the same `--state` file and it goes
on where it stopped. The output is JSON: for each ticker its `max`, `lim` and `minted`, and the `balances` of the
addresses that hold some, with every amount as a string of decimal digits; `through` is the newest block it has read.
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
operation depends on: the data, the flags and sizes of its script, the sender (`paid_by`), the number of OP_RETURN
outputs of the transaction and, for a transfer, the destination, which it reads with `gettxopreturns` at verbosity 2
and `decoderawtransaction`. A receiver's address is taken as `paid_by` takes a sender's: for an output that pays to a
public key, the reader gets the address of the key's hash with `getdescriptorinfo` and `deriveaddresses`. Each page
is saved together with the new cursor: the reader writes the whole state to a new file and puts it in place of the
old one, so that a crash leaves the old state or the new one, never a mix.

- **A reorganisation**: the call fails with -5; the reader calls with the block hashes of the candidates it keeps,
  newest first, until the node accepts one, drops the candidates above it, and applies the rest again from the first.
- **A restart of the reader**: it reads its state file, applies the candidates again and goes on from its cursor.
- **A restart of the node, `-reindex`, a rebuilt index**: the calls fail with -28 (or -9, when the node begins to stop
  during a search), or the answers wait, until the node and the index have caught up again; the reader waits with
  them.
- **A gap, or a payer the node does not know** ("unavailable"): the balances cannot be complete, so the reader stops
  with an error before it saves that page. Run it on a node that does not prune.
- **A state file that is not the reader's, or one of another chain, another `--from-height` or another filter**: the
  reader refuses it with one line, as it does a `--state` in a directory that does not exist or cannot be written.

## Testing

`test/functional/tool_opreturn_reader.py` runs the reader against a regtest node through deploys, mints and
transfers, an invalid operation of each kind, a reorganisation that undoes a transfer and a restart of the reader in
the middle of the history, and compares its balances with a model of the same assumptions in the test.
