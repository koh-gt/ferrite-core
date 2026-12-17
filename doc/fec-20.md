# Reading FEC-20 tokens through the node

FEC-20 is a convention for tokens on Ferrite, described in the README of the repository
[ferritecoin/fec-20-fext](https://github.com/ferritecoin/fec-20-fext). An operation is a JSON object written into an
OP_RETURN output, for example:

```
{"p":"fec-20","op":"deploy","tick":"FEXT","max":"60221400","lim":"3461"}
{"p":"fec-20","op":"mint","tick":"FEXT","amt":"3461"}
{"p":"fec-20","op":"transfer","tick":"FEXT","amt":"500"}
```

A deploy creates a token and, as the README says, does not require ownership; a mint issues an amount of it into the
sender's address; a transfer requires that the source address sending it possess the tokens, and requires "a valid
destination `vout`". The same README names two sister conventions, fec-721 for non-fungible tokens and fec-m for
multimedia and documents.

**The node interprets none of this.** Nothing about tokens is built into Ferrite Core: no ticker, no balance, no
rule of any convention. The node's OP_RETURN index stores every OP_RETURN output of the chain and returns its bytes
and facts about its transaction; deciding which outputs are operations, which are valid and what they do is the work
of an indexer, under the rules that the convention's authors set. This guide tells the author of an indexer how to get
from the node exactly what the convention needs, what the node guarantees about it, and which points the README
leaves open that an indexer must settle to give the same balances as every other indexer.

The calls, their arguments and their errors are described in [doc/opreturn-index.md](opreturn-index.md), which this
guide assumes. A small reader that applies the three fec-20 operations under stated assumptions is in
[contrib/opreturn/](../contrib/opreturn/README.md): an example to read and to test against. Every example answer below
comes from a node on regtest, where addresses begin with `rfec1`.

Contents:

- [What the indexer needs from the node](#what-the-indexer-needs-from-the-node)
- [Every candidate output, in chain order](#every-candidate-output-in-chain-order)
- [Who sent it](#who-sent-it)
- [The destination of a transfer](#the-destination-of-a-transfer)
- [The order of operations](#the-order-of-operations)
- [Finality and reorganisations](#finality-and-reorganisations)
- [Unconfirmed operations](#unconfirmed-operations)
- [A complete history](#a-complete-history)
- [Size limits](#size-limits)
- [Checklist for the authors of the token rules](#checklist-for-the-authors-of-the-token-rules)

## What the indexer needs from the node

| The convention needs | The node gives it with |
|---|---|
| every OP_RETURN output that may hold an operation, in the order of the chain | `searchopreturns` (or `listopreturns`) in order "asc", followed with a cursor |
| the operation's bytes | `data` of each row, in hex |
| the sender | `paid_by` of each row: the coin that the transaction's first input spends |
| the destination of a transfer | `gettxopreturns` at verbosity 2: the transaction in hex, whose outputs `decoderawtransaction` lists |
| the order of operations | the order of the rows: by `height`, then `blockindex`, then `vout` |
| finality | an answer of order "asc" holds only final rows; error -5 reports a reorganisation |
| knowing that no history is missing | `getopreturninfo`, and the `gaps` of each answer |

A node that serves an indexer keeps the index (`-opreturnindex`) and does not prune; see
[A complete history](#a-complete-history).

## Every candidate output, in chain order

An indexer reads the outputs with the follower loop of [doc/opreturn-index.md](opreturn-index.md): order "asc", the
same `from_height` on every call and the `next` of the answer before, recovering from error -5. Two calls can feed
the loop:

- **`listopreturns`** returns every OP_RETURN output. The indexer tests each one against its rules. This is always
  complete, whatever the rules accept.
- **`searchopreturns`** with a filter returns only the outputs that match it, with the same guarantees, as long as
  the filter never changes. The filter must be wider than the rules: it may return outputs that the rules reject, but
  never miss one they accept. `{"text":"fec-20"}` returns every output whose data holds the bytes `fec-20` within the
  first 65536 bytes of its script, so it finds every operation whose `"p"` value is written as those bytes there. The
  byte keys (`text`, `contains`, `prefix`) test only the first 65536 bytes of a script; `partial` counts the outputs
  that are longer and did not match there (an output that the filter's other keys refuse, such as `max_data_size`, is
  never counted). A follower whose rules accept data that long reads with `listopreturns`, or stops when `partial` is
  above 0. A JSON string can also spell the same value with escapes
  (`"fec\u002d20"`); if the rules accept that, no byte filter finds it, and the indexer reads with `listopreturns`.
  Further keys narrow the filter only where the rules imply them: `"flags":["utf8"]` if the rules require well-formed
  UTF-8, `"not_flags":["multi_push"]` if they require the JSON in one push (the indexer then tests the sizes, as the
  checklist's Pushes row says), `"max_data_size"` if they set a size limit.

The first candidate of the regtest chain, at verbosity 1, which adds `data`:

```sh
$ ferrite-cli searchopreturns '{"text":"fec-20"}' asc "" 1
{
  "tip": {
    "height": 114,
    "hash": "f73d77cfd53a9905acde924b586fced70d3d14d7c0ff7b9215ddb4788534c208"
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
  "scanned": 1,
  "partial": 0,
  "more": true,
  "next": "010000000066000000009b4f44a337323f73bf2fceaf94b27233a81a5609fb4849821462dcfd2a1230f3"
}
```

`data` is the operation's bytes in hex; decoded, they are
`{"p":"fec-20","op":"deploy","tick":"FEXT","max":"60221400","lim":"3461"}`. The flag `utf8` says the bytes are
well-formed UTF-8, `push_only` that the script after `OP_RETURN` is pushes only, and the absence of `multi_push` that
it holds no more than one data push. `OP_0` and `OP_RESERVED` set no flag, so the sizes tell whether the JSON is one
push with nothing beside it: here `script_size` 74 is `data_size` 72 plus 2, `OP_RETURN` and the push's length byte
(the test for every size is under [Pushes](#checklist-for-the-authors-of-the-token-rules)). `opreturns` is the number
of OP_RETURN outputs of the transaction. `scanned` is the number of outputs the call examined, and `partial` the
number of those that it could not test whole, because their data goes on beyond the first 65536 bytes of the script
and did not match there: none here. `more` is true because `count` was 1: the next call passes `next` as the cursor.

The fields an indexer uses from each row are `txid`, `vout`, `height`, `blockhash`, `blockindex`, `flags`,
`script_size`, `data_size`, `data`, `opreturns` and `paid_by`, and from each answer `gaps` and `partial`. A row of
order "asc" never changes once returned: its `paid_by` is never "pending", and a reorganisation that removes its
block is reported by error -5, after which the follower deletes what it stored above the fork (see
[Finality and reorganisations](#finality-and-reorganisations)).

## Who sent it

The README credits a mint to "the sender's address" and lets a transfer move only tokens that "the source address"
holds. A transaction has no sender field: it spends coins, and anyone can put anyone's coins in, if they can sign for
them. The node reports one fact, `paid_by`: the coin that the transaction's first input spends. Which input counts
as the sender is for the rules to say (see the [checklist](#checklist-for-the-authors-of-the-token-rules)); the
first input is the natural choice, because the node reports it on every row and `searchopreturns` can filter by it.

| `paid_by.type` | What it is | What it means for an indexer |
|---|---|---|
| "script", with `address` | the first input spends a coin with this script, and the node made `address` from it | the sender's address. For a script of one public key, the address is that of the key's hash |
| "script", without `address` | a script that has no address: a bare multisig script, also one of a single key, or a script that is not standard | `script` (hex) is all there is; the rules must say whether such a sender can hold tokens |
| "coinbase" | the transaction is a coinbase: new coins, no input | no sender |
| "hogex" | the output belongs to the block's MWEB integrating transaction (the HogEx): data sent out of MWEB with a peg-out | no sender the chain shows: the coins came from MWEB |
| "unavailable" | the node no longer has the coin's data (pruned undo data, or undo data that could not be read) | the indexer cannot decide: it stops, and runs on a node that does not prune |
| "pending" | not looked up yet | never in an answer of order "asc"; wait and read again |

`paid_by.address`, like the `address` of each coin in `prevouts` of `gettxopreturns`, is the address that the node
derives from the coin's script. `decoderawtransaction` lists the addresses of an output in another way, and the two
differ for two kinds of script: a pay-to-public-key script (type "pubkey") has the address of its key's hash in
`paid_by` and no address in `decoderawtransaction`; a bare multisig script (type "multisig"), also one of a single
key, has no address in `paid_by` and one address for each key in `decoderawtransaction`. The other scripts that have
an address ("pubkeyhash", "scripthash", "witness_v0_keyhash", "witness_v0_scripthash", "witness_v1_taproot" and
"witness_unknown") have the same one in both. The rules must take the address of a sender and that of a receiver in
one way: see [The destination of a transfer](#the-destination-of-a-transfer).

A transaction that moves coins into MWEB (a peg-in, `pegin` true) has ordinary inputs: its `paid_by` is the coin its
first input spends, as for any other transaction. Its fee is partly paid in MWEB, so `fee` is absent.

Wallets choose the coins they spend. If the sender is the coin of the first input, a mint credits the address of that
coin, not an address the user typed. The wallet of Ferrite Core chooses that coin itself, often one the user never
looked at, such as the change of an earlier payment: on regtest, a mint sent with `fundrawtransaction` was credited
to a change address of the wallet. To choose the sender, build the transaction with `createrawtransaction` and put a
coin of the wanted address first. The tools of a convention should say so.

`paid_by` names coins, not persons. A sender's address in a row says which coins paid, never who wrote the data or
who the writer claims to be.

## The destination of a transfer

The README asks a transfer for "a valid destination `vout`" and does not say which output that is. An indexer needs
the transaction's outputs: `gettxopreturns` at verbosity 2 returns the transaction in hex (without witness and MWEB
data; its hash is the txid), and `decoderawtransaction` lists its outputs with their addresses. It needs no
`-txindex`, and works for a transaction of a block the node has pruned. A transfer on regtest, built with
`createrawtransaction` with a payment to the receiver as output 0, the operation as output 1 and the change as
output 2:

```sh
$ ferrite-cli gettxopreturns 9f96cc0b625a154e47461ef7348fb6778810696cad20b12a37329368e3260fbf 2
{
  "txid": "9f96cc0b625a154e47461ef7348fb6778810696cad20b12a37329368e3260fbf",
  "confirmations": 1,
  "height": 114,
  "blockhash": "f73d77cfd53a9905acde924b586fced70d3d14d7c0ff7b9215ddb4788534c208",
  "blocktime": 1797550824,
  "blockindex": 1,
  "version": 2,
  "locktime": 0,
  "size": 289,
  "weight": 829,
  "coinbase": false,
  "hogex": false,
  "pegin": false,
  "inputs": 1,
  "outputs": 3,
  "opreturns": 1,
  "vsize": 208,
  "fee": 0.00100000,
  "paid_by": {
    "type": "script",
    "address": "rfec1qhud65mwk3lta0rcgyygheht97hypvv9wtk3ust",
    "script": "0014bf1baa6dd68fd7d78f0821117cdd65f5c81630ae"
  },
  "rows": [
    {
      "vout": 1,
      "value": 0.00000000,
      "script_size": 58,
      "data_size": 56,
      "flags": [
        "push_only",
        "utf8"
      ],
      "data": "7b2270223a226665632d3230222c226f70223a227472616e73666572222c227469636b223a2246455854222c22616d74223a22353030227d",
      "script": "6a387b2270223a226665632d3230222c226f70223a227472616e73666572222c227469636b223a2246455854222c22616d74223a22353030227d"
    }
  ],
  "more": false,
  "hex": "0200000001376e4b0e027172d0c9f64c27d9baf916ce43db0e3aed87d6fba9c5600eee1f160100000000ffffffff03a086010000000000160014fcc9d589d12e65832f5f1f0ae778f286f01782c100000000000000003a6a387b2270223a226665632d3230222c226f70223a227472616e73666572222c227469636b223a2246455854222c22616d74223a22353030227d204df10500000000160014bf1baa6dd68fd7d78f0821117cdd65f5c81630ae00000000",
  "prevouts": [
    {
      "state": "known",
      "value": 0.99900000,
      "address": "rfec1qhud65mwk3lta0rcgyygheht97hypvv9wtk3ust",
      "script": "0014bf1baa6dd68fd7d78f0821117cdd65f5c81630ae",
      "script_size": 22,
      "height": 113,
      "coinbase": false
    }
  ]
}
```

```sh
$ ferrite-cli decoderawtransaction 0200000001376e4b0e027172d0c9f64c27d9baf916ce43db0e3aed87d6fba9c5600eee1f160100000000ffffffff03a086010000000000160014fcc9d589d12e65832f5f1f0ae778f286f01782c100000000000000003a6a387b2270223a226665632d3230222c226f70223a227472616e73666572222c227469636b223a2246455854222c22616d74223a22353030227d204df10500000000160014bf1baa6dd68fd7d78f0821117cdd65f5c81630ae00000000
{
  "txid": "9f96cc0b625a154e47461ef7348fb6778810696cad20b12a37329368e3260fbf",
  "hash": "9f96cc0b625a154e47461ef7348fb6778810696cad20b12a37329368e3260fbf",
  "version": 2,
  "size": 180,
  "vsize": 180,
  "weight": 720,
  "locktime": 0,
  "vin": [
    {
      "ismweb": false,
      "txid": "161fee0e60c5a9fbd687ed3a0edb43ce16f9bad9274cf6c9d07271020e4b6e37",
      "vout": 1,
      "scriptSig": {
        "asm": "",
        "hex": ""
      },
      "sequence": 4294967295
    }
  ],
  "vout": [
    {
      "ismweb": false,
      "value": 0.00100000,
      "n": 0,
      "scriptPubKey": {
        "asm": "0 fcc9d589d12e65832f5f1f0ae778f286f01782c1",
        "hex": "0014fcc9d589d12e65832f5f1f0ae778f286f01782c1",
        "reqSigs": 1,
        "type": "witness_v0_keyhash",
        "addresses": [
          "rfec1qlnyatzw39ejcxt6lru9ww78jsmcp0qkpr0379l"
        ]
      }
    },
    {
      "ismweb": false,
      "value": 0.00000000,
      "n": 1,
      "scriptPubKey": {
        "asm": "OP_RETURN 7b2270223a226665632d3230222c226f70223a227472616e73666572222c227469636b223a2246455854222c22616d74223a22353030227d",
        "hex": "6a387b2270223a226665632d3230222c226f70223a227472616e73666572222c227469636b223a2246455854222c22616d74223a22353030227d",
        "type": "nulldata"
      }
    },
    {
      "ismweb": false,
      "value": 0.99700000,
      "n": 2,
      "scriptPubKey": {
        "asm": "0 bf1baa6dd68fd7d78f0821117cdd65f5c81630ae",
        "hex": "0014bf1baa6dd68fd7d78f0821117cdd65f5c81630ae",
        "reqSigs": 1,
        "type": "witness_v0_keyhash",
        "addresses": [
          "rfec1qhud65mwk3lta0rcgyygheht97hypvv9wtk3ust"
        ]
      }
    }
  ]
}
```

`vout` lists every output in order with its `scriptPubKey.addresses`; `n` is the output number. The OP_RETURN output
is the one of `type` "nulldata". Take the sizes from `gettxopreturns`, not from the decoded transaction: the hex
holds no witness, so its `size`, `vsize` and `weight` are not those of the transaction. `prevouts` at verbosity 2
lists the coins that the inputs spend, with their addresses, for rules that look at more inputs than the first.

The addresses that `decoderawtransaction` lists are not always the address that `paid_by` gives the same script once
its coin is spent (see [Who sent it](#who-sent-it)): a pay-to-public-key output has none here, and its coin sends
with the address of its key's hash; a bare multisig output of one key has that key's address here, and its coin has
no sender's address. Take an indexer that reads the receiver's address from `decoderawtransaction` and the sender's
from `paid_by`. A transfer to a pay-to-public-key output credits nobody. A transfer to a bare multisig output of one
key credits that key's address, from which the receiving coin itself cannot send. It disagrees with an indexer that
takes both as `paid_by` does. The rules must name one way for both. The recommendation is to take the receiver's
address as `paid_by` takes the sender's, so that the coin that received the tokens can send them on: only an output
whose script has such an address can receive, a pay-to-public-key output at the address of its key's hash, and a
bare multisig output not at all. The node gives that address with `deriveaddresses` and the descriptor `pkh(<key>)`,
whose checksum `getdescriptorinfo` returns. Both refuse a key that is not a valid public key (error -5), although
`decoderawtransaction` gives its script the type "pubkey": no coin of such a script can ever be spent, and the rules
should say whether it can receive.

## The order of operations

The README says that "A token cannot be minted or transferred unless it is deployed", so validity depends on order: a
deploy must come before the mints of its ticker, and a transfer needs the balance that the operations before it left.
The order of the chain is the order of the rows of an answer of order "asc": by block `height`, then by the
transaction's place in its block (`blockindex`, 0 for the coinbase), then by output number (`vout`). It is the same
on every node. Two operations in one block are ordered by `blockindex`; two in one transaction (a transaction with
several OP_RETURN outputs) by `vout`, if the rules accept them at all.

The order in which transactions reached a node's mempool is not this order and differs between nodes: it never
decides anything.

## Finality and reorganisations

The node gives a guarantee to a follower of `searchopreturns` with one filter, or of `listopreturns`, that does three
things:

1. it calls in order "asc", with the same `from_height` on every call and the `next` of the answer before;
2. it recovers from error -5 as [doc/opreturn-index.md](opreturn-index.md#cursors-and-reorganisations) says;
3. it stores each answer together with its cursor in one transaction.

Then, after every answer it has stored, it holds every matching output of the chain of its cursor's block, each
once, and nothing else, apart from the heights it was told were gaps. A row it holds never changes. When blocks leave
the chain, the next call fails with -5 and the follower deletes what it stored above the newest block still on the
chain.

So an indexer keeps, with each stored operation, its height, and can undo every operation above a height: it either
keeps an undo record per block, or replays the operations it kept from the start. After the recovery, the
transactions of the removed blocks that a block of the new branch holds come again, under that block's hash and
perhaps in another order, and are applied again in their new place.

How many confirmations to wait before a balance counts is the indexer's choice, and the node does not make it. An
indexer that wants N confirmations reads the tip's height from `getopreturninfo` and passes
`to_height` = tip height - N + 1: its answers then hold only blocks with at least N confirmations, and only a
reorganisation of N blocks or more reaches it, still by error -5. `to_height` is not part of the cursor and may change
from call to call.

## Unconfirmed operations

`getmempoolopreturns` lists the OP_RETURN outputs of unconfirmed transactions, with their `paid_by` once looked up.
An indexer may show them, marked as unconfirmed, as operations that may happen. It never counts them: an unconfirmed
transaction may never confirm, may be replaced by another that spends the same coins, may confirm in another order
than the mempool showed, and its validity depends on the operations that end up before it in the chain. The list
also leaves transactions out when it is full. An operation counts only once the follower has it from a block, and is
shown once, by txid and vout (see [doc/opreturn-index.md](opreturn-index.md#from-unconfirmed-to-confirmed)).

## A complete history

Balances depend on every operation from the first one on, so an indexer must read every height from the first
deploy (or from 0) and must know that it did. Missing history shows in three ways, and in each the indexer stops
rather than goes on with balances that other indexers would not have:

- **A gap in an answer.** An answer of order "asc" lists in `gaps` the heights it passed whose outputs the index
  does not hold ("pruned", "unreadable", "skipped" or "trimmed"). A gap means "not known", never "no operations".
- **`paid_by` "unavailable"** on a row: the node has deleted the data of the coin that paid, and cannot say who sent
  the operation.
- **`getopreturninfo`** shows the state of the whole index. Before it starts, an indexer checks the fields that
  [doc/opreturn-index.md](opreturn-index.md#pruned-nodes-and-the-size-limit) lists for a service that needs the whole
  history.

A node that has the whole history keeps the index, does not prune, and has no size limit for the index
(`-opreturnmaxsize=0`, the default on a node that does not prune). A pruned node, or an index that was switched on
after blocks were deleted, misses history, as [doc/opreturn-index.md](opreturn-index.md#pruned-nodes-and-the-size-limit)
explains.

## Size limits

The README asks for JSON "smaller than 80 bytes". That figure matches the built-in relay limit of v3.3.0 and earlier
releases: an OP_RETURN script of at most 83 bytes, which is 80 bytes of data. The `ferrite.conf` that v3.2.0 and v3.3.0
wrote into a new data directory raised that limit to 10,000 bytes. From v4.0.0 a node relays much more:

- **`-datacarriersize`**, the largest OP_RETURN script a node relays and mines, is 100,000 bytes by default. By default
  the standard weight of a transaction limits first: one OP_RETURN output of an ordinary transaction can carry just
  under 100,000 bytes of data. A `ferrite.conf` that v3.2.0 or v3.3.0 wrote for a new data directory sets
  `datacarriersize=10000`, which the node keeps after the upgrade.
- **One OP_RETURN script per transaction**, among its outputs and its MWEB peg-outs, is standard: a node does not
  relay or mine a transaction with two, but a miner can put one in a block.
- **Consensus sets no limit** of its own on OP_RETURN outputs: a block can hold outputs of any size its weight allows,
  and several in one transaction, whatever any node relays.

Relay limits differ between nodes and change between releases; they never decide whether an operation in a block is
valid. If the rules want a limit, they state it in bytes of data, and the indexer applies it to `data_size`; the flag
`over_83` marks scripts longer than 83 bytes, the built-in limit of v3.3.0 and earlier. The README's 80 bytes is either
such a rule or advice for the writer; the rules should say which.

## Checklist for the authors of the token rules

Two indexers give the same balances only if they apply the same rules to the same rows. The README leaves the points
below open. This list is drawn from the README alone: for more on mint and transfer, the README points to the wiki of
the fec-20-fext repository, which this guide does not cover. Where the README says something about a point, the row
gives it first. The node decides none of these points, and this guide recommends without deciding, and only where the
README is silent: the rules are the convention's authors' to set. For each point, the rules should say what an
indexer does, and the recommendation is one way to make it deterministic.

| Point | Question | Recommendation |
|---|---|---|
| Sender | A transaction can have several inputs, from several addresses. Which one is "the sender"? | The address of the coin of the first input: `paid_by`, reported on every row and usable as a filter |
| Sender without an address | The README: a deploy does "not require ownership". But `paid_by` can be a script without an address, a coinbase, a HogEx output or unavailable: what of a mint or a transfer then? | A mint or a transfer without a sender's address is invalid; a deploy needs none; "unavailable" stops the indexer |
| Destination | Which output is "a valid destination `vout`"? | Name it explicitly in the operation, by output number; otherwise define it exactly (for example: the first output that is not an OP_RETURN output) and say what happens when it has no address or is the sender |
| Addresses | `paid_by` and `decoderawtransaction` give a pay-to-public-key and a bare multisig script different addresses. Which address does a script have, as a sender and as a receiver? | One way for both, that of `paid_by`: a pay-to-public-key script has the address of its key's hash, and a bare multisig script has none, so it cannot receive |
| Duplicate keys | `{"p":"fec-20","op":"mint","op":"deploy",...}`: which value counts? | The operation is invalid |
| Key order and white space | The README allows white space: "Spaces can be omitted", and it shows a deploy written over several lines. Which white space, and where? May the keys come in another order than the README's? | Accept any key order and the white space JSON allows, also before and after the object |
| Ticker | Which characters may a ticker hold, how many, and in which Unicode form? A zero-width space, a direction control, a trailing space or a letter of another script that looks like a Latin one (a Greek capital omicron for O) makes a second ticker that looks like the first | State the allowed characters, for example printable ASCII without the space, and a length; any other ticker makes the operation invalid |
| Letter case | Are `"P"`, `"FEC-20"`, `"Mint"` and the tickers `"FEXT"` and `"fext"` the same? | Keys and values compared exactly; for tickers, state whether they are folded, and with which rule (only ASCII letters, for example) |
| Escapes | Is `"fec\u002d20"` the same as `"fec-20"`? | Not accepted: then a byte filter finds every operation |
| Values that are not strings | The README writes every value in double quotes. What of a number, `null`, an array or an object as a value, also of a key the rules do not know? | The operation is invalid, whatever the key |
| Numbers | The README says that `max` and `lim` "Must be an integer". A sign, a leading zero, white space or an exponent in the string? The form of `amt`? | Only strings of decimal digits without a leading zero, a sign or white space, for `amt` too |
| Bounds | What are the largest `max`, `lim` and `amt`? May they be zero? | State an upper bound (for example 2^64 - 1) and that zero is invalid |
| Invalid UTF-8 | Data that is not well-formed UTF-8 | Invalid; the flag `utf8` tells |
| Pushes | The README shows the content as `OP_RETURN <JSON_data>`. What of the JSON split over several pushes, mixed with number pushes, next to `OP_0` or `OP_RESERVED` (which add nothing to the data and set no flag), in a push written in a longer form than needed, or in a script that is not push-only? | Only one push of the whole JSON with nothing beside it: flags `push_only`, no `multi_push`, no `number_push`, and `script_size` equal to `data_size` + 2 for data of 1 to 75 bytes, + 3 for 76 to 255, + 4 for 256 to 65535 and + 6 above. This test also refuses one push in a longer form than needed (72 bytes after `OP_PUSHDATA1`: `script_size` 75, not 74); the rules must say whether such a push is valid |
| Several OP_RETURN outputs | A transaction with two operations (not relayed, but valid in a block) | None of them counts, or each in output order; state which |
| Coinbase, HogEx, MWEB | An operation in a coinbase, in the HogEx (data sent out of MWEB), or in a transaction that moves coins into MWEB | The rules of every other transaction: neither a coinbase nor the HogEx has a sender's address, so a mint or a transfer there is invalid, and a deploy, which needs none, counts; in a peg-in transaction the first input is the sender |
| Deploy of an existing ticker | The README says it is void. And two deploys of one ticker in one block? | The first in chain order counts |
| Deploy fields | Is `lim` required? May `lim` exceed `max`? | Both required; `lim` not above `max` |
| Mint above the limit | The README: `max` is "The maximum supply of the token" and `lim` "The maximum amount of token that can be issued in a single mint operation". What of a mint whose `amt` is above `lim`, or above what is left of `max`? | Invalid as a whole (no partial mint), or capped; state which |
| Transfer above the balance | The README requires that the source address "possess the tokens". What of an `amt` above what the sender holds? | Invalid as a whole: nothing moves |
| Size | The README asks for JSON "smaller than 80 bytes". Is data of 80 bytes or more invalid, or is that advice for the writer? | A rule: data of 80 bytes or more is no operation (see [Size limits](#size-limits)) |
| Unknown keys, operations and conventions | Extra keys; an `op` other than the three; a `"p"` of fec-721 or fec-m | Extra keys with string values ignored; unknown operations and other conventions ignored by a fec-20 indexer |
| Burned coins | The OP_RETURN output can itself carry coins, which no one can spend again. Does an operation in it count? | Yes, as in any other: the value of the OP_RETURN output plays no part |
| Confirmations | When does an operation count? | In a block; how many confirmations a display waits for is the indexer's choice |
| Order | Mempool order, time, or chain order? | Chain order only: height, position in the block, output number |

## The reference reader

[contrib/opreturn/fec20_reader.py](../contrib/opreturn/fec20_reader.py) follows the chain as this guide describes,
applies the three fec-20 operations under assumptions it states at its top, one for each point it had to settle,
keeps its position and its state in one file, survives reorganisations and restarts, and prints balances. It takes a
receiver's address as `paid_by` takes a sender's, as recommended above: a pay-to-public-key output receives at the
address of its key's hash, which the reader gets from the node with `getdescriptorinfo` and `deriveaddresses`; one
whose key the node refuses as not a valid public key cannot receive, nor can a bare multisig output. It is an
example to read and to test an indexer against, not a product; its assumptions are not the convention's rules.
