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

A wallet that used `send` in these ways with an earlier version can hold a transaction that was never
broadcast. One without inputs changes no balance. One with an output to an MWEB address keeps its inputs
counted as spent until `abandontransaction` is called for it.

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
