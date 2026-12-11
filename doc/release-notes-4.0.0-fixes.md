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
  seed with another wallet.
* `removeprunedfunds` (Bitcoin Core #34358): removing a transaction made the wallet forget, until it was
  loaded again, that other transactions spend the same coins: a transaction that conflicts with the
  removed one, or a spend of an MWEB coin that the wallet knows from a block. It showed those coins as
  unspent and could try to spend them again. It now forgets only the spends of the transaction that is
  removed.
* `removeprunedfunds` and MWEB coins (Ferrite fix): after `removeprunedfunds` removed the transaction that
  created an MWEB coin of the wallet, the next payment that spent that coin stopped the node where a rescan
  had found the coin again, or where another entry of the wallet listed the same coin. The payment is now
  made.
* ferrite-qt, wallets without private keys (Ferrite fix): "Create Unsigned" could prepare a payment to an
  MWEB address. The PSBT that it makes holds only the transparent part of a transaction, so the payment
  was missing from it and nodes would have refused the signed transaction. The send dialog now refuses to
  pay an MWEB address from such a wallet.

A wallet that used `send` in these ways with an earlier version can hold a transaction that was never
broadcast. One without inputs changes no balance. One with an output to an MWEB address keeps its inputs
counted as spent until `abandontransaction` is called for it.

A wallet can also hold transactions of these kinds from an earlier version:
* A transaction that was never sent because its peg-in was below the dust threshold has 0 confirmations
  and is not in the memory pool. Call `abandontransaction` for it; its inputs then count as unspent again.
  If `bumpfee` made it, the transaction that it was to replace stays marked as replaced and cannot be
  bumped again.
* A transaction that spends an MWEB coin which another transaction spent in a block is marked as
  conflicted by one `rescanblockchain` with this version, also where the rescan of an earlier version had
  marked it as confirmed. Nothing else is needed: the wallet then shows the coins that are unspent. The
  conflicted transaction can stay in the wallet or be removed with `removeprunedfunds`;
  `abandontransaction` does not apply to it.

### Updated RPCs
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
  that created an MWEB coin, `sendtoaddress` and `sendmany` spend that coin (was: the node stopped, after
  a rescan or where another entry listed the coin).
