### Wallet and raw transactions
In these notes a transparent coin, input or address is one that is not in the MWEB.
* Sending (Ferrite fix): a transaction that spends MWEB coins together with transparent coins pays the fee of
  its transparent part from the transparent coins. Where those coins were worth less than that share of the
  fee, creating the transaction stopped the node. This could happen in `sendtoaddress`, `sendmany` and the
  send dialog of ferrite-qt when the fee is subtracted from the amount or the coins are chosen by hand, in
  `bumpfee` and `psbtbumpfee`, and in `fundrawtransaction`, `walletcreatefundedpsbt` and `send` with such a
  coin as a given input. Creating such a transaction now fails with an error that says to send a smaller
  amount or to use a lower fee rate (`psbtbumpfee` and the three funding calls give the error of the next
  item); nothing is added to the wallet.
* Funding (Ferrite fix): `fundrawtransaction`, `walletcreatefundedpsbt`, `send` and `psbtbumpfee` keep only
  the transparent part of the transaction they create, and a PSBT cannot hold an MWEB part. Where the wallet's
  transparent coins did not pay the outputs, they selected MWEB coins all the same and dropped the MWEB part:
  the result had no inputs, or paid less than the amount asked for. `send` stored such a transaction without
  inputs in the wallet, and with given inputs it could broadcast a payment of less than the amount asked
  for. These calls now add transparent coins only and otherwise fail with error -4. To spend MWEB coins use
  `sendtoaddress` or `sendmany`, or first send MWEB coins to a transparent address of the wallet.
* Outputs (Ferrite fix): `createrawtransaction`, `createpsbt`, `walletcreatefundedpsbt`, `send` and
  `ferrite-tx` (`outaddr`) accepted an MWEB address and built an output with an empty script. Nodes do not
  relay such a transaction, but anyone could spend that output once a block held it. These calls now refuse
  an MWEB address (RPC error -5; `ferrite-tx` exits with an error). Pay an MWEB address with `sendtoaddress`
  or `sendmany`.
* Fee bumps (Ferrite fix): `bumpfee` and `psbtbumpfee` stopped the node when they were given a transaction
  with an MWEB part (a peg-in, or a peg-out that also spends a transparent coin) or a transaction with an
  output that has no address, such as an OP_RETURN output. Both now fail with an error, and ferrite-qt no
  longer offers "Increase transaction fee" for a transaction with an MWEB part. The fee of a transaction
  with an MWEB part cannot be raised after it was sent; in this version neither can the fee of a payment
  with an OP_RETURN output. A node with the default `-mempoolreplacement=0` does not take the replacement
  that `bumpfee` makes into its memory pool: the wallet keeps it, and it is conflicted once the original
  transaction is mined.
* Peg-in below the dust threshold (Ferrite fix): a transaction that spends MWEB coins together with
  transparent coins moves what the transparent coins leave, after their share of the fee, into the MWEB.
  Where that was less than the dust threshold, the wallet made a transaction that nodes do not relay: it
  returned a txid, the transaction was never sent, and its inputs counted as spent until
  `abandontransaction`. This could happen in `sendtoaddress`, `sendmany`, `bumpfee` and the send dialog of
  ferrite-qt when a very small transparent coin was spent together with MWEB coins, for example when the
  whole balance was sent with the fee subtracted from the amount. Creating such a transaction now fails
  with an error that says to send a smaller amount or to use a lower fee rate; nothing is added to the
  wallet.
* MWEB spends in blocks (Ferrite fix): where a block spends an MWEB coin of the wallet and a transaction of
  the wallet that the block does not hold spends the same coin, the wallet now records the block's spend
  and marks that transaction, and the wallet's transactions that spend its outputs, as conflicted, as it
  does for a transparent coin. It does so when the block arrives and in every rescan (`rescanblockchain`,
  `-rescan`, an import call that rescans, or the catch-up when a wallet is loaded), also for a transaction
  that was abandoned or that the rescan of an earlier version had marked as confirmed. The other inputs of
  such a transaction count as unspent again. Before, a rescan marked such a transaction as confirmed in that
  block, and the wallet counted its change, which does not exist, and its other inputs as spent; a wallet
  that followed the chain left it unconfirmed with its inputs counted as spent, and after
  `abandontransaction` showed the coin that the block spent as unspent. A wallet restored from its seed with
  an earlier version that then tried to send holds such a transaction, and so can a wallet that shares its
  seed with another wallet. When such a block is disconnected, every transaction of the wallet that it
  confirmed or marked as conflicted for that spend, and the record of the spend, become unconfirmed, and the
  block that takes its place marks them again (the MWEB part of Bitcoin Core #27145). Before, only the first
  did: after a reorganisation to another block with the same spend and a restart, a second transaction of the
  wallet on the coin showed as unconfirmed, with its other inputs counted as spent, until `rescanblockchain`.
  This version does not include Bitcoin Core #27145 for transparent coins: after a reorganisation and a
  restart, a transaction of the wallet that conflicted with a replaced block can show as unconfirmed, with
  its inputs counted as spent, until `rescanblockchain` is run.
* Two transactions on one output (Ferrite fix): where two transactions of the wallet spend the same output,
  as a payment and its replacement, or an abandoned transaction and the one sent after it, the wallet now
  marks both as conflicted when a block conflicts with the transaction that created the output, and abandons
  both when that transaction is abandoned. Before, it marked only the first: the other stayed unconfirmed,
  or not abandoned, and its inputs counted as spent.
* `removeprunedfunds` (Bitcoin Core #34358): removing a transaction made the wallet forget, until it was
  loaded again, that other transactions spend the same coins: a transaction that conflicts with the
  removed one, or a spend of an MWEB coin that the wallet knows from a block. It showed those coins as
  unspent and could try to spend them again. It now forgets only the spends of the transaction that is
  removed.
* `removeprunedfunds` and MWEB coins (Ferrite fix): after `removeprunedfunds` removed a transaction that
  created an MWEB coin of the wallet, a later payment that spent that coin could stop the node. The payment
  is now made.
* ferrite-qt and removed wallet entries (Ferrite fix, also in 3.3.0): where the wallet removed an entry that
  the transaction list of ferrite-qt showed, as `removeprunedfunds` does, or as the wallet now does with its
  entry for an MWEB coin (next item), ferrite-qt read the removed entry and could stop. It no longer reads it.
* An MWEB coin counted twice (Ferrite fix, also in 3.3.0): a wallet that found one of its MWEB coins in a
  block without the transaction that created it, and later learned that transaction, for example from its
  node's memory pool after a reorganisation, counted the coin twice in `getbalance`, `getbalances`,
  `listunspent` and `listaddressgroupings`, also after a rescan and a restart, and a payment could fail with
  "MWEB change calculation failed". The transaction now takes the place of the wallet's entry for the coin:
  `gettransaction` of that entry's ID answers error -5, and `listwallettransactions` and the wallet's
  transaction count (`txcount` of `getwalletinfo`) show one entry fewer; `listtransactions` is unchanged.
  The entry stays until the transaction is confirmed; until then the change of a payment from the coin can
  count as `untrusted_pending` in `getbalances`. Loading a wallet repairs a wallet file that holds both with
  the transaction confirmed. Not changed: `listtransactions` does not list a coin that the wallet knows
  only from a block, without the transaction that created it (`listwallettransactions` does); and where the
  transaction is a payment of another wallet with the same seed, the record of its spend that the wallet made
  at the block stays beside it, so that `listwallettransactions` and `txcount` show that spend twice, once as
  conflicted. Balances are not affected. Known issue, not changed in this release: in rare cases an MWEB coin
  of the wallet can be listed under a transaction that is never confirmed.
* An MWEB coin hidden after a reorganisation (Ferrite fix, also in 3.3.0): where a block spent one of the
  wallet's MWEB coins by a transaction that the wallet does not have, such as a payment of another wallet with
  the same seed, and a reorganisation then dropped that spend for good, the wallet kept the coin hidden from
  `getbalance`, `getbalances`, `listunspent`, `listaddressgroupings`, coin selection and the coin control of
  ferrite-qt. Such a spend now counts only while a block holds it, or while the wallet has the transaction
  that makes it, for example from its node's memory pool. So the coin is shown again, and can be spent, as
  soon as the block is disconnected, unless that transaction returns to the memory pool. If a block holds the
  spend again, the coin is spent again, and a payment that the wallet made from the coin in the meantime is
  marked as conflicted; no coin is lost. A wallet that shares its seed with another should not pay from such
  a coin until the other wallet's payment is settled. While no block spends the coin, the wallet's record of
  the dropped spend stays with 0 confirmations in `gettransaction`, `listwallettransactions` and the
  transaction list of ferrite-qt, which shows it as unconfirmed, or as abandoned after `abandontransaction`
  with the record's ID. Version 3.3.0 counts such a record as a spend unless it is abandoned, so a wallet that
  goes back to 3.3.0 can hide the coin again.
* ferrite-qt, wallets without private keys (Ferrite fix): "Create Unsigned" could prepare a payment to an
  MWEB address. The PSBT that it makes holds only the transparent part of a transaction, so the payment
  was missing from it and nodes would have refused the signed transaction. The send dialog now refuses to
  pay an MWEB address from such a wallet.
* Many MWEB coins (Ferrite fix): nodes do not relay a transaction with more than 1,000 MWEB inputs, and the
  wallet did not know that limit. A wallet with many small MWEB coins could make such a transaction for a
  large payment in `sendtoaddress`, `sendmany`, `bumpfee` or the send dialog of ferrite-qt: it returned a
  txid, the transaction was never sent, and its inputs counted as spent until `abandontransaction`. The
  wallet now pays such an amount from its 1,000 largest MWEB coins and its transparent coins where they are
  enough. Otherwise, and where some inputs are fixed, as with coin control or in `bumpfee`, the payment fails
  with an error that says to send a smaller amount, or first to combine coins by sending part of the balance
  to an MWEB address of the wallet; nothing is added to the wallet.
* A wallet restored from its seed (Ferrite fix): a wallet that knows one of its MWEB coins and the spend of
  that coin only from blocks, as a wallet restored from its seed does after its rescan, did not record the
  spend. It showed the coin in `getbalance`, `getbalances` and `listunspent`, and a payment could choose it;
  nodes refused such a payment, while the wallet counted its inputs as spent until `abandontransaction`.
  The wallet now records such a spend as an entry of its own: `listwallettransactions` and `gettransaction`
  show it under an ID of its own, `txcount` of `getwalletinfo` counts it, and the wallet file keeps it in a
  record of a new type. Where a wallet that follows the chain saw such a spend in a block, `getbalance`
  counted the coin until the wallet was loaded again; it no longer does. A wallet restored with an earlier
  version gets the spends that it lacks with one `rescanblockchain` with this version. Earlier versions skip
  the new records, so there the wallet shows such coins as unspent again; back in this version it knows the
  spends again.
* Change into the MWEB in the funding calls (Ferrite fix): `fundrawtransaction`, `walletcreatefundedpsbt`
  and `send` with the option `change_type` "mweb" ended in an internal error ("Internal bug detected").
  Their change is transparent, so they now refuse that change type with error -5. Use "legacy",
  "p2sh-segwit" or "bech32", or `sendtoaddress` or `sendmany`, which put the change into the MWEB when the
  payment has an MWEB part. A wallet started with `-changetype=mweb` failed every payment with the same
  internal error, and a wallet started with `-addresstype=mweb` failed the same way for every payment that
  paid no bech32 address, such as a payment to a legacy or to an MWEB address. Payments now work with both
  settings. The change of a payment with an MWEB part, one that pays an MWEB address or spends MWEB coins,
  goes into the MWEB to the wallet's MWEB change address, as without these settings. The change of any other
  payment is transparent: `-changetype=mweb` counts as not given, and where the change type would be "mweb",
  from `-addresstype=mweb`, it is bech32.
* Mining to an MWEB address (Ferrite fix): `generateblock` and `generatetodescriptor` took an MWEB address, or
  a descriptor of one, for the block reward. The reward is paid by the coinbase, which has only transparent
  outputs: before MWEB was active, `generateblock` mined a block that paid the reward to an empty script,
  which anyone can spend, and once MWEB was active both calls ended in an internal error. These two calls and
  `generatetoaddress` now refuse an MWEB address with error -5; use a transparent address. Known issue, not
  changed in this release: once MWEB is active, `generateblock` ends in an internal error for every address;
  use `generatetoaddress` or `generatetodescriptor`.

A wallet that used `send` in these ways with an earlier version can hold a transaction that was never
broadcast. One without inputs changes no balance. One with an output to an MWEB address keeps its inputs
counted as spent until `abandontransaction` is called for it.

A wallet can also hold transactions of these kinds from an earlier version:
* A transaction that was never sent because its peg-in was below the dust threshold, or because it had
  more than 1,000 MWEB inputs, has 0 confirmations and is not in the memory pool. Call `abandontransaction`
  for it; its inputs then count as unspent again. If `bumpfee` made it, the transaction that it was to
  replace stays marked as replaced and cannot be bumped again.
* A transaction that spends an MWEB coin which another transaction spent in a block is marked as
  conflicted by one `rescanblockchain` with this version, also where the rescan of an earlier version had
  marked it as confirmed, which an earlier version also does when it loads a wallet that this version has
  used, as loading rescans the blocks that the wallet has not seen. Nothing else is needed: the wallet then
  shows the coins that are unspent. The conflicted transaction can stay in the wallet or be removed with
  `removeprunedfunds`; `abandontransaction` does not apply to it.

### Network
* Listener for inbound Tor connections (Ferrite fix): a node listens on 127.0.0.1 at a port of its own for
  connections that come through Tor, so that it can tell them from local connections, and the onion service
  that `-listenonion` creates forwards to that port. That port was the P2P port, which the node binds first,
  so this listener was never bound: every start with the default settings logged "Unable to bind to
  127.0.0.1:9574 on this computer. Ferrite Core is probably already running.", and connections through Tor
  arrived at the ordinary listener, where the node could not tell them from local connections. The port is
  now the P2P port plus one: 127.0.0.1:9575 on the main network, 19575 on testnet and 19445 on regtest
  (signet keeps 39574). The node logs "Bound to 127.0.0.1:9575" in place of that line, and `getpeerinfo`
  shows peers that come through Tor with the network "onion". If another program uses that port, choose
  another with `-bind=127.0.0.1:<port>=onion`. Not changed: the P2P and RPC ports, and the port that Tor
  peers connect to (the P2P port). A torrc written by hand that forwards to 127.0.0.1:9574, as `doc/tor.md`
  said before, keeps working as before, through the ordinary listener; for the node to know these peers as
  Tor peers, forward to 127.0.0.1:9575 (testnet: 19575), as `doc/tor.md` now says.

### Updated RPCs
* Every RPC call (Ferrite fix): a character beyond U+FFFF that a JSON string escapes as a UTF-16 surrogate
  pair (`\uXXXX\uXXXX`), for example in a label or a comment, is now read as that character; for half of
  these characters the server read the character 0x10000 lower, such as U+14B62 for U+24B62.
* `sendtoaddress`, `sendmany`: new error -6 "The transparent (non-MWEB) inputs are worth less than their share
  of the fee. ..." (was: the node stopped). `bumpfee`: the same text after "Unable to create transaction. ",
  code -4.
* `fundrawtransaction`, `walletcreatefundedpsbt`, `send`: new error -4 "This call cannot spend MWEB coins, and
  the wallet's available transparent (non-MWEB) coins are not enough. ..." (was: a result without inputs or
  with a wrong amount, or the node stopped). `psbtbumpfee`: the same text after "Unable to create
  transaction. ", code -4 (was: a PSBT without the payment, or the node stopped).
* `createrawtransaction`, `createpsbt`, `walletcreatefundedpsbt`, `send`: new error -5 "This call cannot pay
  an MWEB address. Use sendtoaddress or sendmany to pay one." (was: an output with an empty script).
* `ferrite-tx`: `outaddr` with an MWEB address now fails with "error: cannot pay an MWEB address in a raw
  transaction; a wallet pays one with sendtoaddress or sendmany" and exit code 1.
* `bumpfee`, `psbtbumpfee`: new errors -4 "Transaction has an MWEB part, so its fee cannot be bumped" and
  -5 "Transaction has an output whose address the wallet cannot determine, such as an OP_RETURN output"
  (was: the node stopped). The help of both says that a transaction with an MWEB part cannot be bumped.
* `sendtoaddress`, `sendmany`: new error -6 "The transparent (non-MWEB) inputs leave less than the dust
  threshold to move into MWEB, so nodes would not relay the transaction. ..." (was: the txid of a
  transaction that was never sent). `bumpfee`: the same text after "Unable to create transaction. ", code
  -4.
* `rescanblockchain`, every other rescan and every block that arrives: a wallet transaction that conflicts
  with a block's spend of an MWEB coin now has negative `confirmations`, no `blockhash` and `trusted` false
  in `gettransaction`, `listtransactions` and `listsinceblock`, and its `walletconflicts` name the wallet's
  record of that spend (was: positive confirmations in that block after a rescan, and 0 confirmations while
  the wallet followed the chain). `getbalances` and `listunspent` no longer count its outputs and count its
  other inputs again. The record adds one to `txcount` in `getwalletinfo`. `abandontransaction` of such a
  transaction fails with -5 "Transaction not eligible for abandonment" (was: accepted while the wallet
  followed the chain, after which the coin that the block spent was shown as unspent).
* `removeprunedfunds`: coins that another transaction of the wallet spends stay spent in `listunspent` and
  `getbalances` (was: unspent until the wallet was loaded again). After the removal of the transaction
  that created an MWEB coin, `sendtoaddress` and `sendmany` spend that coin (was: the node could stop).
* A block that spends an MWEB coin of the wallet, when it is disconnected: the wallet's transactions that it
  confirmed or marked as conflicted for that spend, and the record of the spend, have 0 `confirmations` (was:
  only the first; a record kept positive `confirmations` for a block no longer in the chain). After another
  block with the same spend takes its place and a restart, the wallet's transactions that conflict with that
  spend keep negative `confirmations`, and `getbalances` and `listunspent` count their other inputs (was: a
  second such transaction could show 0 confirmations and hide its other inputs until `rescanblockchain`).
* `gettransaction`, `listtransactions`, `listsinceblock`, `getbalances`, `listunspent`: the second wallet
  transaction on an output of a transaction that is conflicted or abandoned now has negative `confirmations`,
  or `abandoned` true, and its inputs count as unspent again (was: 0 confirmations, not abandoned, its inputs
  counted as spent).
* `sendtoaddress`, `sendmany`: new error -6 "Transaction would have more than 1000 MWEB inputs, the most that
  nodes relay. Send a smaller amount, or first combine coins by sending part of the balance to an MWEB
  address of this wallet." (was: the txid of a transaction that was never sent). `bumpfee`: the same text
  after "Unable to create transaction. ", code -4.
* `getbalance`, `getbalances`, `listunspent` of a wallet that knows an MWEB coin and its spend only from
  blocks, such as a wallet restored from its seed: the coin no longer counts and is not listed (was: shown
  as unspent). `listwallettransactions` and `gettransaction` show the spend as an entry with an ID of its
  own, and `txcount` in `getwalletinfo` counts it.
* `fundrawtransaction`, `walletcreatefundedpsbt`, `send`: `change_type` "mweb" now gives error -5 "This call
  cannot send change to an MWEB address. Use the change type "legacy", "p2sh-segwit" or "bech32"." (was:
  error -1, "Internal bug detected"). The help of `change_type` says so.
* `generatetoaddress`, `generatetodescriptor`, `generateblock`: an MWEB address, an `addr()` descriptor of one
  or an `mweb()` descriptor now gives error -5 "The block reward cannot be paid to an MWEB address. Use a
  transparent (non-MWEB) address." (was: -5 "Error: Invalid address" from `generatetoaddress`; error -1 from
  the other two, or from `generateblock` before MWEB was active a block that paid the reward to an empty
  script). The help of each says so.
* The help of every RPC call: the `curl` example now uses `http://127.0.0.1:9573/`, the RPC port of
  Ferrite's main network (was: port 8332, which is Bitcoin's). The help of `-rpcwallet` in `ferrite-cli`
  names the same port in its example (was: 0573).
* `getpeerinfo`: `network` is "onion" for a peer that comes through the listener for inbound Tor connections
  (was: "unroutable", as such peers came through the ordinary listener), and `ferrite-cli -netinfo` counts
  such peers in its "onion" column (was: not counted).

### Updated settings
* `-changetype=mweb`: payments use the change type that the wallet uses without `-changetype`, and bech32
  where that would be "mweb" (was: every payment, from `sendtoaddress`, `sendmany`, `fundrawtransaction`,
  `walletcreatefundedpsbt` or `send`, ended in error -1 "Internal bug detected"). A node with this setting
  starts as before, and each wallet that it loads writes one line to the debug log that says that "mweb" is
  not a type of transparent change. `getrawchangeaddress` without an address type fails with error -5 under
  this setting, as before. The help of `-changetype` says what "mweb" does.
* `-addresstype=mweb`: the transparent change of a payment is bech32 unless `-changetype` sets another type
  (was: error -1 "Internal bug detected" for every payment that paid no bech32 address). `getnewaddress`
  gives MWEB addresses as before.
* `-bind`: the listener for inbound Tor connections that the node adds when no `-bind=...=onion` is given,
  and a `-bind=<addr>=onion` without a port, use the P2P port plus one: 9575, testnet 19575, regtest 19445;
  signet 39574 as before (was: the P2P port, which the ordinary listener holds by default, so that this
  listener was not bound). The help of `-bind` shows the new defaults.
