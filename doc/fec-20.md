# Reading FEC-20 tokens through the node

FEC-20 is a convention for tokens on Ferrite, described in the README of the repository
[koh-gt/fec-20-fext](https://github.com/koh-gt/fec-20-fext). Its rules are written down in the FEC-20 rules of the
same repository, which complete the README. At the time of this release the FEC-20 rules are a draft, in
[pull request 1](https://github.com/koh-gt/fec-20-fext/pull/1) of the repository, and mark some points as open. An
operation is a JSON object written into an OP_RETURN output, for example:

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
from the node exactly what the convention needs and what the node guarantees about it, and it sets out, point by
point, what the FEC-20 rules (draft) decide and which points they still leave open.

The calls, their arguments and their errors are described in [doc/opreturn-index.md](opreturn-index.md), which this
guide assumes. A small reader that applies the three FEC-20 operations under the rules of the draft, with a choice of
its own for each point the draft leaves open, is in [contrib/opreturn/](../contrib/opreturn/README.md): an example to
read and to test against. Every example answer below comes from a node on regtest, where addresses begin with `rfec1`.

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
- [The FEC-20 rules point by point](#the-fec-20-rules-point-by-point)
- [The reference reader](#the-reference-reader)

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
  (`"fec\u002d20"`); whether the rules accept escapes is open in the draft, and if they do, no byte filter finds such an
  operation, and the indexer reads with `listopreturns`. Further keys narrow the filter only where the rules imply
  them: `"flags":["utf8"]`, as the rules require well-formed UTF-8; `"max_data_size":80`, the most data that the rules
  allow a version 1 operation; `"not_flags":["multi_push"]` if the indexer reads the JSON only from one push, which the
  draft leaves open (the indexer then tests the sizes, as the Pushes row of the
  [table](#the-fec-20-rules-point-by-point) says).

Whatever the filter, an operation can depend on the other OP_RETURN outputs of its transaction, which the filter may
not return: the draft leaves open what happens when one transaction holds more than one FEC-20 operation. A row's
`opreturns` is the number of OP_RETURN outputs of its transaction. When it is above 1, an indexer that needs the
others reads the transaction, as for the destination of a transfer: `gettxopreturns` at verbosity 2 and
`decoderawtransaction` give every output with its whole script.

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
(the test for every size is under [Pushes](#the-fec-20-rules-point-by-point)). `opreturns` is the number
of OP_RETURN outputs of the transaction. `scanned` is the number of outputs the call examined, and `partial` the
number of those that it could not test whole, because their data goes on beyond the first 65536 bytes of the script
and did not match there: none here. `more` is true because `count` was 1: the next call passes `next` as the cursor.

The fields an indexer uses from each row are `txid`, `vout`, `height`, `blockhash`, `blockindex`, `flags`,
`script_size`, `data_size`, `data`, `opreturns` and `paid_by`, and from each answer `gaps` and `partial`. A row of
order "asc" never changes once returned: its `paid_by` is never "pending", and a reorganisation that removes its
block is reported by error -5, after which the follower goes back to a block it holds whole and deletes what it
stored above that block (see [Finality and reorganisations](#finality-and-reorganisations)).

## Who sent it

The README credits a mint to "the sender's address" and lets a transfer move only tokens that "the source address"
holds. A transaction has no sender field: it spends coins, and anyone can put anyone's coins in, if they can sign for
them. The node reports one fact, `paid_by`: the coin that the transaction's first input spends. The FEC-20 rules
(draft) take the sender from that coin: "The sender is the address of the coin that the transaction's first input
spends. A `mint` or `transfer` whose transaction has no such address is void." The node reports that coin on every
row, and `searchopreturns` can filter by it.

| `paid_by.type` | What it is | What it means for an indexer |
|---|---|---|
| "script", with `address` | the first input spends a coin with this script, and the node made `address` from it | the sender's address. For a script of one public key, `address` is that of the key's hash, which the reference reader takes as the sender's (see below) |
| "script", without `address` | a script that has no address: a bare multisig script, also one of a single key, or a script that is not standard | `script` (hex), or `script_size` for one longer than 520 bytes, is all there is: no sender's address for the reference reader (see below), so a mint or a transfer is void; whether a deploy counts is open (see the [table](#the-fec-20-rules-point-by-point)) |
| "coinbase" | the transaction is a coinbase: new coins, no input | no sender's address: as above |
| "hogex" | the output belongs to the block's MWEB integrating transaction (the HogEx): data sent out of MWEB with a peg-out | no sender's address the chain shows, as the coins came from MWEB: as above |
| "unavailable" | the node no longer has the coin's data (pruned undo data, or undo data that could not be read) | the indexer cannot decide: it stops, and runs on a node that does not prune |
| "pending" | not looked up yet | never in an answer of order "asc"; wait and read again |

`paid_by.address`, like the `address` of each coin in `prevouts` of `gettxopreturns`, is the address that the node
derives from the coin's script. `decoderawtransaction` lists the addresses of an output in another way, and the two
differ for two kinds of script: a pay-to-public-key script (type "pubkey") has the address of its key's hash in
`paid_by` and no address in `decoderawtransaction`; a bare multisig script (type "multisig"), also one of a single
key, has no address in `paid_by` and one address for each key in `decoderawtransaction`. The other scripts that have
an address ("pubkeyhash", "scripthash", "witness_v0_keyhash", "witness_v0_scripthash", "witness_v1_taproot",
"witness_v2_p2mr" and "witness_unknown") have the same one in both, and the remaining ones ("nonstandard",
"witness_mweb_pegin" and "witness_mweb_hogaddr") have none in either. The draft does not say what "the address of
the coin" is for a pay-to-public-key or a bare multisig coin. The reference reader takes the one `paid_by` gives, a
reading of its own: a mint paid by a pay-to-public-key coin credits the address of the key's hash, and one paid by a
bare multisig coin is void. A reader that takes the address from `decoderawtransaction` makes the first void and
credits the second to the key's address when the script has one key. The draft leaves open what a receiving output
that pays no ordinary single address receives: see
[The destination of a transfer](#the-destination-of-a-transfer).

A transaction that moves coins into MWEB (a peg-in, `pegin` true) has ordinary inputs: its `paid_by` is the coin its
first input spends, as for any other transaction. Its fee is partly paid in MWEB, so `fee` is absent.

Wallets choose the coins they spend. As the sender is the coin of the first input, a mint credits the address of that
coin, not an address the user typed. The wallet of Ferrite Core chooses that coin itself, often one the user never
looked at, such as the change of an earlier payment: on regtest, a mint sent with `fundrawtransaction` was credited
to a change address of the wallet. To choose the sender, build the transaction with `createrawtransaction` and put a
coin of the wanted address first. The tools of a convention should say so.

`paid_by` names coins, not persons. A sender's address in a row says which coins paid, never who wrote the data or
who the writer claims to be.

## The destination of a transfer

The README asks a transfer for "a valid destination `vout`". The FEC-20 rules (draft) say which output that is:
without a key that names the receiving output, "the receiver is the first output, by index, that is not an
`OP_RETURN` output". The draft lets a transfer name the receiving output by its index with a key whose name is still
open, and says that wallets that place change at an unpredictable position should always name the receiving output.
An indexer needs the transaction's outputs: `gettxopreturns` at verbosity 2 returns the transaction in hex (without
witness and MWEB data; its hash is the txid), and `decoderawtransaction` lists its outputs with their addresses. It
needs no `-txindex`, and works for a transaction of a block the node has pruned. A transfer on regtest, built with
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

`vout` lists every output in order with its `scriptPubKey.addresses`; `n` is the output number. An OP_RETURN output is
one whose script (`scriptPubKey.hex`) begins with OP_RETURN, `6a`, as the index counts them: `decoderawtransaction`
gives it the type "nulldata" only when the rest of its script is pushes, and "nonstandard" otherwise (`6a61`,
OP_RETURN OP_NOP, for example), so an indexer that looks for the first output that is not an OP_RETURN output tests
the first byte of each script. Take the sizes from `gettxopreturns`, not from the decoded transaction: the hex holds no
witness, so its `size`, `vsize` and `weight` are not those of the transaction. `prevouts` at verbosity 2
lists the coins that the inputs spend, with their addresses, for rules that look at more inputs than the first.

The addresses that `decoderawtransaction` lists are not always the address that `paid_by` gives the same script once
its coin is spent (see [Who sent it](#who-sent-it)): a pay-to-public-key output has none here, and its coin sends
with the address of its key's hash; a bare multisig output of one key has that key's address here, and its coin has
no sender's address. An output that moves coins into MWEB (a peg-in, type "witness_mweb_pegin") has no address here
either. The FEC-20 rules (draft) leave open what happens when the receiving output pays no ordinary single address,
for example bare multisig or pay-to-public-key, and indexers can differ there. Take an indexer that reads the
receiver's address from `decoderawtransaction` and the sender's from `paid_by`. A transfer to a pay-to-public-key
output credits nobody. A transfer to a bare multisig output of one key credits that key's address, from which the
receiving coin itself cannot send. It disagrees with an indexer that takes both as `paid_by` does. The reference
reader takes the receiver's address as `paid_by` takes the sender's, so that the coin that received the tokens can
send them on: a pay-to-public-key output receives at the address of its key's hash, and a bare multisig output, an
output that moves coins into MWEB and an output whose script has no address at all (type "nonstandard") cannot
receive, so a transfer to one moves nothing. An output of any other type receives at the one address that
`decoderawtransaction` lists for it: a P2MR output (type "witness_v2_p2mr") and an output of a witness version that
is not defined yet (type "witness_unknown") among them, for the draft's rule names no exception for them, and
`paid_by` gives their coins the same address. The node gives the address of a key's hash with `deriveaddresses` and
the descriptor `pkh(<key>)`, whose checksum `getdescriptorinfo` returns. Both refuse a key that is not a valid public
key (error -5), although `decoderawtransaction` gives its script the type "pubkey": no coin of such a script can ever
be spent, and the reader counts such an output as one that cannot receive.

## The order of operations

The README says that "A token cannot be minted or transferred unless it is deployed", so validity depends on order: a
deploy must come before the mints of its ticker, and a transfer needs the balance that the operations before it left.
The FEC-20 rules (draft) apply operations in chain order: block height, then the transaction's position in its block,
then the output index; only an operation in a block counts. That is the order of the rows of an answer of order
"asc": by block `height`, then by the transaction's place in its block (`blockindex`, 0 for the coinbase), then by
output number (`vout`). It is the same on every node. Two operations in one block are ordered by `blockindex`; two in
one transaction by `vout`, if they count at all: the draft leaves open whether none or each of several FEC-20
operations in one transaction counts.

The order in which transactions reached a node's mempool is not this order and differs between nodes: it never
decides anything.

## Finality and reorganisations

The node gives a guarantee to a follower of `searchopreturns` with one filter, or of `listopreturns`, that does three
things:

1. it calls in order "asc", with the same `from_height` on every call and the `next` of the answer before;
2. it recovers from error -5 as [doc/opreturn-index.md](opreturn-index.md#cursors-and-reorganisations) says;
3. it stores each answer together with its cursor in one transaction.

Then, after every answer it has stored, it holds every matching output of the chain of its cursor's block up to the
place where that answer ended, each once, and nothing else, apart from the heights it was told were gaps. An answer
can end inside a block, so the newest block the follower holds may lack its last outputs until a later answer brings
them: it is whole once an answer's `range.to` is above its height, or is its height in an answer with `more` false
and no `waiting`. For a follower that passes no `to_height`, as the reference reader, every answer with `more` false
and no `waiting` ends at the end of a block: the reader prints its balances then. A row it holds never changes. When
blocks leave the chain, the next call fails with -5, and the follower goes back to the newest block that it holds
whole and that is still on the chain, and deletes what it stored above that block. It never goes back to the newest
block it has stored outputs of: an answer can end inside a block, so it may hold that block in part.

So an indexer keeps, with each stored operation, its height, and can undo every operation above a height: it either
keeps an undo record per block, or replays the operations it kept from the start. After the recovery, the outputs
of the blocks that are still on the chain come again as they were, and the transactions of the removed blocks that a
block of the new branch holds come again, under that block's hash and perhaps in another order, and are applied
again in their new place.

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
deploy (or from 0) and must know that it did. (The draft leaves open whether operations before a given height count;
the reference reader counts them all.) Missing history shows in three ways, and in each the indexer stops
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

The FEC-20 rules (draft) set the size of an operation: the data of a version 1 operation is at most 80 bytes, and an
operation with more data is void; the limit of version 2 is open. "The limit applies to operations in blocks. How much
data a node relays is its own policy and does not decide whether an operation is valid." The README's "Ensure that the
JSON is smaller than 80 bytes" is its advice to the writer of an operation; whether an operation is valid is what the
draft decides, so 80 bytes of data do not make an operation void. 80 bytes of data is what the built-in relay limit of
v3.3.0 and earlier releases allowed: an OP_RETURN script of at most 83 bytes. The `ferrite.conf` that v3.2.0 and
v3.3.0 wrote into a new data directory raised that limit to 10,000 bytes. From v4.0.0 a node relays much more:

- **`-datacarriersize`**, the largest OP_RETURN script a node relays and mines, is 100,000 bytes by default. By default
  the standard weight of a transaction limits first: one OP_RETURN output of an ordinary transaction can carry just
  under 100,000 bytes of data. A `ferrite.conf` that v3.2.0 or v3.3.0 wrote for a new data directory sets
  `datacarriersize=10000`, which the node keeps after the upgrade.
- **One OP_RETURN script per transaction**, among its outputs and its MWEB peg-outs, is standard: a node does not
  relay or mine a transaction with two, but a miner can put one in a block.
- **Consensus sets no limit** of its own on OP_RETURN outputs: a block can hold outputs of any size its weight allows,
  and several in one transaction, whatever any node relays.

Relay limits differ between nodes and change between releases; they never decide whether an operation in a block is
valid. An indexer applies the limit of the rules to `data_size`. The flag `over_83` marks scripts longer than 83 bytes,
the built-in limit of v3.3.0 and earlier: a script of one push in its shortest form is longer than 83 bytes when its
data is longer than 80 bytes.

## The FEC-20 rules point by point

Two indexers give the same balances only if they apply the same rules to the same rows. The FEC-20 rules, a draft at
the time of this release ([pull request 1](https://github.com/koh-gt/fec-20-fext/pull/1) of the convention's
repository), decide most points and mark the others as open. For each point, the table gives the rule as the draft
states it, or **Open** where the draft has not decided it yet, and what the reference reader does. The reader's
choices on open points are its own, not rules of the convention: an indexer that must agree with others follows what
the convention's authors decide, and checks again when the draft changes. The draft announces test vectors, a list of
operations and the balances they give, which every reader must pass. The node decides none of these points.

| Point | The FEC-20 rules (draft) | The reference reader |
|---|---|---|
| What an operation is | The data of one OP_RETURN output that is well-formed UTF-8 JSON holding one object, in which every key and every value is a string, no key appears twice, and `"p"` is exactly `"fec-20"`. Anything else is not an FEC-20 operation | Follows it. The flag `utf8` tells whether the data is well-formed UTF-8 |
| White space and key order | JSON white space around the object and between its parts; keys in any order | Follows it |
| Byte order mark | **Open**, and not named in the draft: whether data that begins with a byte order mark (the bytes EF BB BF) before the object is JSON. The JSON standard (RFC 8259) lets a reader ignore the mark or refuse the text, and readers differ | Refuses it, as Python's `json` does: such data is not an FEC-20 operation. A reader that decodes the bytes with JavaScript's `TextDecoder` drops the mark, reads the object and applies the operation |
| Escape of half a character | **Open**, and not named in the draft: a string with the escape of half a surrogate pair, such as `"\ud800"`, which stands for no character. The JSON readers of Python and JavaScript read such a text, and those of PHP and Ruby refuse it | Reads it, as Python's `json` does: the data is an FEC-20 operation, void like all data with a backslash (see "Escapes"), and it makes another operation of its transaction void (see "Several operations"). For a reader that refuses the text it is no FEC-20 operation, and the other operation counts |
| Pushes | **Open**: how the data is read from the script: every push joined, or one push in its shortest form with nothing else | One push in its shortest form with nothing else: flags `push_only`, no `multi_push`, no `number_push`, and `script_size` equal to `data_size` + 2 for data of 1 to 75 bytes, + 3 for 76 to 255, + 4 for 256 to 65535 and + 6 above. The sizes also show `OP_0` or `OP_RESERVED` beside the push, which add nothing to the data and set no flag, and one push in a longer form than needed (72 bytes after `OP_PUSHDATA1`: `script_size` 75, not 74). Data pushed in any other way is no FEC-20 operation for the reader |
| Escapes | **Open**: whether JSON escapes (a backslash in a string) are allowed | Data with a backslash is void, so that a byte filter finds every operation the reader applies. It is still an FEC-20 operation (see "Several operations") |
| Versions | `"v"` is optional. An operation without it is a version 1 operation; `"v":"2"` marks a version 2 operation | An operation that has `"v"` is not applied: the draft does not specify version 2 yet and gives no meaning to another value, `"1"` included |
| Unknown keys | A key that a reader does not know makes the operation void; a new key arrives only with a new version of the rules and their test vectors | A reading of its own: it knows `p`, `op` and `v`, and the keys of each operation below as that operation's own, so `amt` in a deploy is a key it does not know there |
| Size | Version 1: the data is at most 80 bytes, and an operation with more data is void. Version 2: **Open**. The limit applies to operations in blocks, whatever a node relays | Follows it for version 1 (see [Size limits](#size-limits)) |
| Sender | The sender is the address of the coin that the transaction's first input spends. A mint or transfer whose transaction has no such address is void | Takes the address that `paid_by` gives that coin, so a mint or a transfer is void when `paid_by` has no address (a script without one, a coinbase, the HogEx). For a pay-to-public-key coin that is the address of its key's hash, and a bare multisig coin, also one of a single key, has none: a reading, as the draft does not say which address such a coin has (see [Who sent it](#who-sent-it)). In a transaction that moves coins into MWEB, the first input is the sender, as in any other. `paid_by` "unavailable" stops the reader |
| Deploy without a sender | **Open**: whether a deploy whose transaction has no sender address (for example a coinbase) is valid | It counts, as the README says that a deploy does not require ownership: in a coinbase, in the HogEx and from a coin without an address |
| Order | Chain order: block height, then the transaction's position in its block, then the output index. Only an operation in a block counts; when a block is replaced, its operations are undone | Follows it |
| Confirmations | How many confirmations a reader waits for before it shows a balance is the reader's choice | Counts an operation once a block holds it |
| Several operations | **Open**: what happens when one transaction holds more than one FEC-20 operation: none counts, or each counts in output order | None counts. It counts FEC-20 operations, valid or not otherwise, each read as one push (see "Pushes"), and reads them from the transaction when `opreturns` is above 1: another OP_RETURN output, such as a text, does not stop an operation from counting. A reading of its own: the HogEx of a block, which holds the data sent out of MWEB by every peg-out of that block, is one transaction like any other, so two operations sent out in one block are two operations in one transaction, and neither counts |
| Start height | **Open**: whether operations before a given block height count | All count: it reads from height 0 (its option `--from-height` starts later, for a chain without operations below that height) |
| Ticker | `"tick"` is 1 to 8 bytes of printable ASCII with no space | Follows it |
| Letter case | Tickers are compared without regard to case, so `FEXT` and `fext` are the same ticker. A token is shown with its ticker in the case of its deploy | Follows it, folding the ASCII letters of tickers. Keys and the values of `p` and `op` are compared exactly: `"Mint"` is not `mint` |
| Reserved ticker | `FEC` is reserved in any case, and a deploy of it is void | Follows it |
| Token identity | **Open**: whether a token is identified by its ticker alone, or by the block and position of its deploy, with the ticker as its display name | By its ticker, compared without regard to case |
| Numbers | `max`, `lim`, `amt` and `dec` are strings of decimal digits with no sign, no leading zero and no white space. `max`, `lim` and `amt` are above zero | Follows it: a sign, a leading zero, white space or an exponent makes the operation void. A JSON number in place of a string is no FEC-20 operation at all (see "What an operation is") |
| Decimals | `dec` is optional, from 0 to 18. Without it, a token has no decimals and every amount is a whole number. With `dec` above 0, an amount may have one point followed by at most that many digits | Three readings of its own. Only `amt` is an amount, which may have a point: the draft says that "an amount may have one point" but not whether `max` and `lim` are amounts, and the README says of each "Must be an integer", so a point in `max` or `lim` makes the deploy void. The digits after a point count as written, so `"1.50"` with `"dec":"1"` is void. A point needs a digit after it: `"1."` is void. The reader keeps every number exactly in units of 10^-dec |
| Largest number | **Open**: 2^64 - 1, or 20 digits | At most 20 digits in all, the point not counted, so that a token with decimals keeps a useful supply |
| Amount below 1 | **Open**: how an amount below 1 is written | With one zero before the point: `"0.5"`, with `dec` 1 or more; `".5"` is void |
| Deploy | Keys `tick`, `max`, `lim`, and optionally `dec`. `lim` is not above `max`. A deploy of a ticker that already exists, in any case, is void, so the first in chain order counts | Follows it, with a reading of its own: a ticker exists once a valid deploy of it counts, so a void deploy (for example one with `lim` above `max`) does not stop a later valid deploy of the same ticker |
| `lim` left out | **Open**: whether `lim` may be left out, and then equals `max` | Void: `lim` is required |
| Mint | Keys `tick` and `amt`. `amt` is not above the token's `lim`. A mint credits the sender. A mint that would take the total minted past `max` mints nothing; a mint of exactly what is left counts | Follows it |
| Mint to another output | **Open**: whether a version 2 mint may name another receiving output | Applies no version 2 operation |
| Transfer | Keys `tick` and `amt`, and optionally a key that names the receiving output by its index. An `amt` above the sender's balance moves nothing. Without that key, the receiver is the first output, by index, that is not an OP_RETURN output | Follows it, with a reading and a choice of its own: an OP_RETURN output is every output whose script begins with OP_RETURN (see [The destination of a transfer](#the-destination-of-a-transfer)), and a transfer whose transaction has no other output moves nothing |
| Key of the receiving output | **Open**: the name of the key that names the receiving output | Knows no such key yet: any such key makes the transfer void |
| Receiving output without an ordinary address | **Open**: what happens when the receiving output pays no ordinary single address (for example bare multisig or pay-to-public-key) | Takes the receiver's address as `paid_by` takes a sender's: a pay-to-public-key output receives at the address of its key's hash. A bare multisig output, an output that moves coins into MWEB, an output whose script has no address and a pay-to-public-key output whose key is not valid cannot receive: the transfer moves nothing. Every other output receives at its one address, a P2MR output and one of a witness version that is not defined yet among them: the draft does not say whether these pay an ordinary address |
| Other operations and conventions | An `"op"` other than `deploy`, `mint` and `transfer` has no effect. A `"p"` other than `"fec-20"` is not an FEC-20 operation | Follows it |
| Burned coins | The coin value of the OP_RETURN output plays no part | Follows it |
| Outputs not signed | **Open**: a transaction whose first input is signed without covering the outputs (signature hash types `NONE` and `SINGLE`). Proposed: such an operation is void | Does not check it. The node's OP_RETURN calls return a transaction without its witness, where a segwit input keeps its signature: an indexer that applies the proposal reads the block with `getblock` at verbosity 2 on a node that keeps its blocks |

## The reference reader

[contrib/opreturn/fec20_reader.py](../contrib/opreturn/fec20_reader.py) follows the chain as this guide describes,
applies the three FEC-20 operations under the rules of the draft and, for each point that the draft leaves open, under
the choice of the table's last column, which it names at its top. It keeps its position and its state in one file,
survives reorganisations and restarts, and prints balances. It is an example to read and to test an indexer against,
not a product; its choices are not the convention's rules.
