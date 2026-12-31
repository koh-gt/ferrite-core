# ferrite-qt-fext and the FEXT tab

ferrite-qt-fext is the Ferrite Core wallet, ferrite-qt, with one more tab: **FEXT**, which shows the messages that
people write into the chain, and sends yours. A message is the data of an OP_RETURN output: bytes that a transaction
carries and that no one can spend. This document is for the people who use the program and for those who run it for
others.

The node's side of FEXT, the OP_RETURN index and the RPC calls that read it, is described in
[opreturn-index.md](opreturn-index.md). [fec-20.md](fec-20.md) shows how the indexers of FEC-20 tokens read the same
outputs.

Contents:

- [The program](#the-program)
- [Messages are public, permanent and written by strangers](#messages-are-public-permanent-and-written-by-strangers)
- [The OP_RETURN index, which the tab calls the FEXT record](#the-op_return-index-which-the-tab-calls-the-fext-record)
- [Pruned nodes and gaps](#pruned-nodes-and-gaps)
- [Banners](#banners)
- [Unconfirmed messages](#unconfirmed-messages)
- [Sending a message](#sending-a-message)
- [The list: table and chat cards](#the-list-table-and-chat-cards)
- [The count of new messages](#the-count-of-new-messages)
- [Search](#search)
- [Hiding and muting](#hiding-and-muting)
- [The details window and the transaction view](#the-details-window-and-the-transaction-view)
- [Copying](#copying)
- [Export to a CSV file](#export-to-a-csv-file)
- [Keyboard and screen readers](#keyboard-and-screen-readers)
- [Known limits](#known-limits)
- [Not in this release](#not-in-this-release)
- [Building without the program](#building-without-the-program)

## The program

Everything but the tab is ferrite-qt: the wallet, the Overview, Send, Receive and Transactions tabs, the options and
`ferrite.conf`. Only the Send tab has one more field, for [a note with a payment](#a-note-with-a-payment). The window's
title begins with "Ferrite Core FEXT", and the toolbar has a fifth button, FEXT (Alt+5).
At the top of the tab are the search box, the buttons Table and Chat, which choose how the list looks, and More, a menu
with the tab's other actions; at the bottom is the box to write a message in. The first time, an introduction above
the list says the most important things of this document in short; Got it closes it for good.

Where it is: on Linux it is the download `ferrite-qt-fext`. On Windows the installer puts `ferrite-qt-fext.exe` beside
`ferrite-qt.exe`, with its own Start menu entry, "Ferrite Core FEXT (64-bit)". The standard wallet update and the server
zip files do not hold it. `ferrite:` links still open ferrite-qt. The disk image of a macOS build holds Ferrite-Qt.app
only.

**One data directory, one program at a time.** ferrite-qt-fext uses the same data directory, `ferrite.conf`, wallets
and window settings as ferrite-qt. Only one program can use a data directory at a time: started while ferrite-qt or
ferrited runs on it, another one stops with the error "Cannot obtain a lock on data directory". You can use the two
programs one after the other. ferrite-qt leaves the OP_RETURN index alone (it keeps no index unless `-opreturnindex`
is set), and when ferrite-qt-fext starts again, the index reads the blocks that came meanwhile. The option "Start
Ferrite Core on system login" starts whichever of the two programs last switched it on.

With `-disablewallet` the program shows no FEXT tab, and keeps no index unless `-opreturnindex` is set. Otherwise the
tab needs no wallet to show messages: it stays when every wallet is closed. Overview then leads back to the page where a
wallet is created or opened.

The tab's own texts are in English in this release; the rest of the window follows the language you chose.

## Messages are public, permanent and written by strangers

Anyone can write a message into the chain by paying for a transaction, and everyone can read it. Once it is in a
block, nobody can take it back, and nobody checks what it says. A message can be false or offensive, can claim to come
from someone else, or can ask you to pay. Ferrite Core never asks you to pay through a message, and FEXT never pays,
opens or runs anything because of what a message says.

"Paid by", in the list and in the details, names the coin that paid for a message, not a person: it does not tell who
wrote the message (see [the details window](#the-details-window-and-the-transaction-view)).

The tab shows a message so that it can only be read:

- Nothing in a message is ever a link, formatted text or a picture, and nothing in it is opened or run.
- The program's own words never hold text from a message: window titles, banners, menus, tooltips and the line under
  the search box are the program's alone, so a message cannot pose as the program. In the list and on the cards, a
  message is drawn only in its own place, apart from the program's text.
- Characters that could hide text, turn the direction of the text around them or make the text very costly to draw are
  replaced with a visible mark: a control character of ASCII with its control picture, such as ␀ for NUL, and the
  others with �. Where a message is shown on one line, a line break is shown as ↵. The details window says what it
  replaced, and its Hex tab shows the exact bytes.
- A message goes to the clipboard only when you choose a copy action.
- The tab lists only messages that are text: their bytes are well-formed UTF-8, and there is at least one. Other
  OP_RETURN data, such as tokens written in a binary format, is in the index but not in the tab.

## The OP_RETURN index, which the tab calls the FEXT record

The tab reads the node's OP_RETURN index, which its texts call the FEXT record. The index keeps every OP_RETURN output
of the chain, with facts about its transaction: the block, the time, the fee, the size and the coin that paid. It
takes about 700 bytes of disk for each short message. It is kept in the folder `indexes/opreturn` of the data
directory, which is `~/.ferrite` on Linux, `%APPDATA%\Ferrite` on Windows and `~/Library/Application Support/Ferrite`
on macOS, unless you chose another; testnet and regtest have their own, in its folders `testnet4` and `regtest`.

ferrite-qt-fext keeps the index by default; ferrited and ferrite-qt keep it only with `-opreturnindex`. Switched on in
a node that already has the chain, the index records new blocks at once and reads the older blocks from disk in the
background, newest first: the banner "Reading older blocks" tells how far it has come, and older messages appear at
the top of the list.

### Its options

Each option works under two names. In `ferrite.conf` an option is written without the dash, for example
`opreturnindex=0`.

| Option | Second name | In ferrite-qt-fext |
|---|---|---|
| `-opreturnindex` | `-fextindex` | keep the index (default: 1; 0 with `-disablewallet`) |
| `-opreturnmaxsize=<n>` | `-fextmaxsize` | keep the index under `<n>` MiB by removing its oldest messages: 0 for no limit, or 100 to 4194304 (default: on a pruned node the larger of the prune target and 1024, and 1024 with manual pruning; otherwise 0) |
| `-opreturnmempool` | `-fextmempool` | keep the list of unconfirmed messages, also while the index is off (default: 1) |
| `-opreturnreindex` | `-fextreindex` | delete the index at start and build it again from the blocks on this computer, at every start while it is set |

### The switches in "History on this computer"

More, History on this computer… shows the index's state, its size and size limit, how many messages it holds, from
which block to which, and the history it misses, with the reason for each part. Its switches work at once:

- **Keep a FEXT record**. Off, the index stops and keeps its files; the list then shows only unconfirmed messages.
  On again, the index reads the blocks it missed.
- **Show unconfirmed messages**. The list of unconfirmed messages (the same switch is in FEXT settings).
- **Size limit**, in MiB: 0 for none, or 100 to 4,194,304. A limit below the index's size removes the oldest messages
  at once, until the index is under the limit, and FEXT asks first. A higher limit, or none, brings nothing back. Only
  a rebuild without a limit brings the removed messages back, and only from blocks that are still on this computer.
- **Rebuild…** deletes the index and builds it again from the blocks on this computer, which can take a while. FEXT
  asks first. On a node that keeps only the newest blocks, the messages of older blocks are then lost for good. The
  size limit stays.

Your wallet is not affected by any of them. FEXT remembers your choices and uses them at the next start too. An option
set in `ferrite.conf` or on the command line counts first at a start: the dialog then says so under the switch, for
example "Set by -opreturnindex=0 (in ferrite.conf or on the command line). Your choice here lasts until the program
restarts."

Reset Options (in Settings, Options; on macOS in Preferences) and `-resetguisettings` reset the tab's settings and
these choices too.

## Pruned nodes and gaps

FEXT can only read messages from blocks that are on this computer. A node that prunes (`-prune`) deletes its old
blocks; the index keeps the messages it recorded before, up to its size limit, which such a node has by default.

- If the index was switched on after the node had deleted blocks, their messages are missing. The banner "Only recent
  history" tells from which block on the history is complete, and Why? explains: to get the older messages, the node
  must download the whole chain again (`-reindex`), or you read them on a node that does not prune.
- Where the index has no messages for a range of blocks, the list shows a gap row in their place, for example "History
  missing: blocks 1,000 to 2,000 (pruned before FEXT read them)". A gap means "not known", never "no messages". A gap
  row names its reason: not read yet; not read in this session (tried again at the next start); pruned before FEXT read
  them; could not be read (tried again at the next start); removed to stay under the size limit.
- On a pruned node, Paid by can be "not known": the node no longer had the coin's data when the index looked for it.

[Pruned nodes and the size limit](opreturn-index.md#pruned-nodes-and-the-size-limit) in the index's document has the
details.

## Banners

Banners above the list tell what the index is doing, at most three at a time. A banner with Close stays closed until
the program starts again.

| Banner | What you can do |
|---|---|
| "The FEXT record is off." | Turn on… opens History on this computer, where Keep a FEXT record switches it on. |
| "The FEXT record could not be opened.", "The FEXT record was made by a newer version of this program.", "The FEXT record belongs to another network." or "The FEXT record stopped after an error." | Rebuild… builds it again, after asking. Details opens History on this computer. After an error, the messages already stored can still be read. |
| "Something in the FEXT tab went wrong and was stopped; the tab goes on working." | Nothing is needed; your wallet is not affected. The debug log has a line about it, which helps a report. |
| "Low disk space: FEXT has stopped recording new messages." | Free disk space: it goes on when as much is free as the banner says. |
| "Opening the FEXT record…" | Wait. |
| "The node is still catching up", and how many blocks it is behind | Wait: messages appear as blocks arrive. |
| "Reading older blocks for messages", and how far it has come | Wait: older messages appear at the top. |
| "Only recent history is available on this computer", and from which block on | Why? explains what is missing and how to get it. |
| "This node does not receive unconfirmed transactions (-blocksonly)." | Nothing: messages appear when they are mined. |
| "Messages older than block 1,050,000 were removed to keep the FEXT record under 1.0 GiB." | History on this computer… changes the limit. |
| "Some unconfirmed messages are not shown: the list was full", and how many transactions were left out | Nothing: they appear once a block holds them. |
| "-opreturnreindex is set (in ferrite.conf or on the command line): the FEXT record is rebuilt at every start while it stays set." | Remove the option from `ferrite.conf` or the command line. |
| That a list of hidden or muted messages could not be read or is not used, for example "A list of hidden or muted messages could not be read and was set aside as hidden-texts.bad-1765432100. FEXT started without it." | See [The files](#the-files). |

## Unconfirmed messages

After the newest confirmed message, the list shows the unconfirmed messages of this node's mempool (the transactions
that wait for a block), with the state "unconfirmed" and the time this node first saw them. A message in a block that
the index has not read yet is "confirming".

The list of unconfirmed messages is kept in memory and starts again with each start of the program. It holds at most
1,000 transactions, 4,000 OP_RETURN outputs and 8 MiB of their scripts, and up to 356 transactions, 1,024 outputs and
4 MiB more while the coins of new ones are looked up. When it is full, the transactions that pay the lowest fee rates
are left out, and while more arrive at once than it can look up, further ones are left out whatever they pay; a
banner says how many; their messages appear once they are mined. A node started with
`-blocksonly` receives no unconfirmed transactions. Show unconfirmed messages (or `-opreturnmempool=0`) switches the
list off.

## Sending a message

Write the message in the box under the list and press **Send…** (Ctrl+Enter). The line under the box counts its
bytes and says what stands in its way, if anything does. A window then shows the message as readers will see it, its
fee, the address that readers will see as "Paid by" and what comes back to the wallet. Nothing leaves the program
before you press **Send** there; Cancel, and closing that window, keep the text. Once sent, the message shows at the
end of the list, first as "unconfirmed" and with its block's height once a block holds it (unless a filter of yours
hides it, or the unconfirmed messages are switched off). It is also in the Transactions tab, as "OP_RETURN data" with
the fee as its amount.

A message is public for good and not encrypted, and it leads back to the coins that paid for it: whoever knows that
one of these addresses is yours knows that the message is.

- **What pays.** The wallet that the window shows, with a transaction of its own: the message in an OP_RETURN output
  without value, and the change back to the wallet. The smallest confirmed coin that covers the fee pays alone, so that a message links no two of your
  addresses; where no single one does, the wallet chooses among its coins. Coins that you locked are left alone. MWEB
  coins never pay for a message. A wallet with a passphrase asks for it each time and is locked again at once. A
  wallet without private keys cannot send.
- **Choosing the coins.** The **Coins** button under the box lists the coins that can pay. Tick the ones that shall:
  they pay all together and no other coin does, also where one of them would do. Coins of more than one address in the
  same message show everyone that these addresses belong to one wallet. A coin that you locked is in the list and
  cannot be ticked, and a wallet with the `avoid_reuse` setting leaves out the coins of its used addresses. When a coin
  you ticked is spent or locked before you send, or the coins do not cover the fee, the tab sends nothing and says so.
- **The change.** It goes to a new address of the wallet. With exactly one coin ticked, you can have it sent back to the
  address of that coin instead. To write under one "Paid by" address, tick the coin on that address for each message;
  the change of the message before is that coin, and it can pay before it is confirmed. Everyone can then tell that the
  messages come from one wallet, and link them to the other payments of the address. This does not prove who wrote them.
  Not in a wallet with `avoid_reuse`, which would not spend that change by itself again.
- **What is chosen, for how long.** The coins and the way of the change hold for one message, as a fee rate does: once
  it is sent, and when you change to another wallet, the wallet chooses again.
- **The fee.** The fee rate is the wallet's own, as set with `-paytxfee` or estimated, unless you choose another with
  the **Fee** button under the box. While blocks are full, miners take the transactions with the highest fee rates
  first, so a higher rate can bring a message into a block sooner; it does not help one that nodes or miners refuse for
  its length. The window behind the button shows what the rate comes to for the message in the box. It takes no rate
  below what the node takes at the moment, and none that brings the fee above `-maxtxfee` (500 FEC, unless you set
  another). A rate holds for one message: once it is sent, and when you change to another wallet, the wallet's own rate
  is back. The confirmation says what the wallet's own rate would have cost.
- **A high fee.** For a fee of 1 FEC or more, whoever chose its rate, the confirmation asks for a tick that names the
  amount. The miner keeps a fee: nobody can give it back.
- **What can be sent.** Text in any script and emoji, as plain text; white space at its end is left out. Control
  characters, characters that turn the direction of text, invisible characters and others that the tab would show
  with a mark are not sent; **Remove them** takes them out of the box, and Ctrl+Z brings them back.
- **Up to 80 bytes** fits the older default relay limit. A letter of the English alphabet takes one byte, a letter with an
  accent usually two, a Chinese character three and an emoji four or more.
- **Above 80 bytes** nodes and miners that keep that limit refuse the message. It reaches a block only when
  a miner that takes it hears of it, and it may never. You are asked to confirm that you know. This node takes up to
  99,750 bytes, or fewer with a lower `-datacarriersize`.
- **When it cannot be sent.** The tab sends nothing while no wallet is open, while the node is still catching up with
  the chain, with `-datacarrier=0`, or for the moment in which the wallet does not know your last message yet. When the
  node refuses a message, its reason shows under the box, the text stays, and nothing is stored or spent. With
  `-walletbroadcast=0` the tab still sends: pressing Send is what gives the message to the node's peers.

**A message that never confirms** keeps its coin and its change waiting. To use them again, close the program and delete
the file `mempool.dat` in the data directory: it holds only transactions that wait for a block, this message among them,
and the program writes a new one. Start the program once with `-walletbroadcast=0`, choose the transaction in the
Transactions tab and then **Abandon transaction** in its menu, and start the program again without the option. Nodes
that already have the message may still bring it into a block, as long as the coin is not spent in another transaction.

### A note with a payment

The Send tab has a field **Public note** above the fee. What you type there goes into the chain with the payment, in an
OP_RETURN output of the same transaction. Leave it empty and the wallet builds the same transaction as ferrite-qt.

- **Everyone can read it, beside the payment.** A note stands in the same transaction as the addresses and amounts, for
  good, and nobody can take it back. An invoice number or a name in it tells every reader who paid whom for what. The
  note also shows in the FEXT tab of others, like any message.
- **It is no message to the recipient alone.** Many wallets show no note to the one who is paid. Ask what the recipient
  needs before you use it for a reference: an exchange or a shop that wants one gives you a field or an address of its
  own.
- **Up to 80 UTF-8 bytes** fits the older default relay limit. Nodes with a smaller limit or with
  `-datacarrier=0` can still reject the transaction. A note takes one line. Pasted line breaks become spaces,
  trailing white space is removed and the same character restrictions apply as in the FEXT tab.
- **Above 80 bytes**, you must tick a box acknowledging that the **whole payment may never confirm**.
  Nodes that relay only 80 bytes refuse the transaction regardless of the fee. A higher fee can make it more
  attractive to miners that accept longer notes. Consider 1 to 100 FEC, or up to 500 FEC for a very large note.
  This advice never changes your chosen fee rate. You can shorten or remove the note instead.
- **The local limit still applies.** The note must fit the node's `-datacarriersize`, including the script
  overhead. An 83-byte limit allows 80 bytes of text. The standard transaction size also limits the note,
  especially when the payment uses many inputs or recipients.
- **Check the fee and total before sending.** The confirmation shows the note from the prepared transaction.
  The fee includes the extra bytes even if the coin control estimate leaves them out. A fee of **1 FEC or more**
  requires its own tick on the Send tab, with or without a note. The wallet refuses fees above `-maxtxfee`
  (500 FEC by default). Changing the note requires a fresh review. In the Transactions tab the note appears
  as "OP_RETURN data" with an amount of 0.
- **No MWEB.** A payment with a note goes to transparent addresses only, and MWEB coins do not pay for it. The tab says
  so and sends nothing; without the note, the same payment goes.
- **Where the field takes no text**: in a wallet without private keys, which makes a transaction for another wallet to
  sign, and on a node with `-datacarrier=0`.
- **The message of a payment link** (`ferrite:` links have a private one, for you) never becomes a note. After a payment
  the field is empty again, and **Clear All** empties it.

## The list: table and chat cards

The list has the oldest messages at the top and the newest at the bottom, then the unconfirmed ones. While it shows its
bottom, new messages scroll in (FEXT settings: Scroll to new messages when at the bottom).

The table has these columns:

| Column | What it shows |
|---|---|
| State | confirmed, confirming or unconfirmed (an icon, which a screen reader reads as the word) |
| Time | the block's time, which its miner set; for an unconfirmed message the time this node first saw it |
| Block | the block's height, or "unconfirmed" |
| Paid by | the address of the coin that paid (a coin, not a person), or "new coins (coinbase)", "MWEB peg-out" (coins that come out of MWEB, the part of the chain whose amounts and addresses are hidden), "script" (a coin whose script has no address), "looking up…" or "not known" |
| Message | its first 200 characters, on one line, or more of it in an [expanded row](#expanding-a-row) |
| Size | the message's size |
| Fee (atom/vB) | the fee rate its transaction paid: atoms (hundred-millionths of a FEC) per virtual byte of its size |
| Transaction, Output | where the message is (hidden at first) |
| Burned | coins the output destroys, which no one can spend (hidden at first) |

A right click on the column headers shows or hides columns. In a narrow window, Size and Fee give way first. A message
with nothing to see is shown as "(no visible text)", or as "(no visible text, 3 spaces)".

The chat cards (Chat, or Ctrl+Shift+V) show one card per message: a grey line with the time, the payer, the size and
the fee rate, and the message on one line under it. The message is drawn only in its own line, so it can never look
like the grey line.

### Expanding a row

A message that its row cannot show whole has a small arrow at the end of the row. A click on the arrow expands the row
in place, so that it shows the message on several lines with its own line breaks, and a second click folds it again.
So do + and - for the current row, and **Expand this row** and **Fold this row** in the row menu.

- **An expanded row shows at most 12 lines** and at most 2,000 characters. Under a longer message it says so, and Enter
  opens the details window, which shows more.
- **At most 16 rows are expanded at once.** One more folds the row that was expanded first.
- **The list keeps its place.** The row grows downwards, and the rows on the screen stay where they are when a row above
  them changes its height. If the newest messages go below the screen that way, the list follows new messages again once
  you are back at the bottom.
- **What folds a row**: sorting the table, a search, the chat cards, and anything else that reads the list again. An
  unconfirmed message also folds when it gets into a block, because its row moves to that block.

### Sorting the table

A click on a header sorts the table by that column, a second click sorts it the other way round, and a third shows the
usual order again, with the newest messages at the bottom. That works for Paid by, Size, Fee and Burned; Time and Block
change between the newest first and the usual order. **Sort table by** in More offers the same orders, also from the
keyboard. The column that the table is sorted by shows, even if it is hidden otherwise.

- **A sorted table stands still.** New messages do not come into it. The line above it says "New messages arrived." or
  "The messages have changed since.", and **Refresh** sorts again with what there is now; the table keeps its place and
  its selected row. What you hide or mute leaves the table at once.
- **It holds at most 10,000 messages**, the first ones of the order, and the line above it says of how many. Sorting by
  Size, Paid by, Fee or Burned reads every message of the index, which can take a while with a large history. Meanwhile
  the table shows what it showed, the line counts the messages read, and **Stop** ends the reading.
- **Messages that are equal in the order** stand with the newest first. Those whose payer or fee is not known stand at
  the end, whichever way the table is sorted.
- **A search and an order go together**: the table sorts what the search finds.
- **Back to chain order**, the chat cards, going to a transaction, a block or a date, and sending a message show the
  usual order again. If you selected a message in the sorted table, the list shows that message in its place in the
  chain. The order is not kept when the program closes.

To read confirmed outputs in either order with a script, use [searchopreturns](opreturn-index.md#searchopreturns) with
`asc` or `desc`.

## The count of new messages

While the FEXT tab is not shown (another tab is, or the window is minimised), the FEXT button counts the new
messages: "FEXT (3)". It counts each message once, whether it comes unconfirmed or in a block, and only the messages
the list would show. It stops at "99+"; a "+" after a number means that some messages could not be checked, so the
count may be short. While the node is still catching up it does not count: those blocks are history, not news.
Showing the tab sets the count back to none. FEXT settings: Show the number of new messages on the FEXT button.

## Search

Ctrl+F goes to the search box. The box beside it chooses one of four kinds:

- **Text** finds the messages whose text holds what you typed. Letter case and invisible characters do not count, and
  every white-space character counts as a space. Otherwise it compares characters exactly: letters that only look
  alike, such as a Latin "a" and a Cyrillic "а", are different, and two spaces do not match one.
  The box takes plain text. In `FEC.*` the dot and star are literal characters. For confirmed
  messages, FEXT checks the data in the first 64 KiB of each output script. To check all of it, open More,
  then FEXT settings, and turn on **Search whole messages**. FEXT runs the search again. This can take longer.
- **Transaction ID** (64 hexadecimal digits) goes to that transaction's message. In Text, a typed or pasted
  transaction ID offers Go to transaction.
- **Paid by** finds the messages that a coin of an address, or of a script in hexadecimal, paid for. An MWEB address
  pays for no message.
- **Block or date** goes to a block height, or to the first block of a date such as 2026-11-14, in your time zone.

Text and Paid by show only what they find. They begin with the newest messages. When the list fills, scroll up
to search older messages. **Stop** keeps the results so far. The line under the box counts partial checks and
failed reads of confirmed messages since the search started. Either can miss a match. FEXT can check a message
again after a block changes or you change a hiding rule. Press Enter in the search box to start a fresh search.

For **unconfirmed messages**, only the first 4 KiB of each output script are available to search, even with
**Search whole messages** on. If the line reports this limit, search again after confirmation.

The **Show only messages of plain ASCII text** rule uses the same limits as Text search. Changing **Search whole
messages** applies this rule again to the list, including during a **Paid by** search.

Transaction ID and Block or date show every message from the one they go to on. A search runs a moment after you
stop typing, Enter runs it at once, and Esc empties the box.

## Hiding and muting

Hiding acts on this computer only: nothing is deleted, nothing is sent anywhere, and the index keeps every message.
The row menu and More offer:

- **Hide this message**, or **Hide the selected messages** (Delete). Above ten messages FEXT asks first. One hide
  takes at most 1,000 of the selected messages, of those the list has read, and the others stay shown. When it takes
  1,000, FEXT asks "Hide 1,000 messages? They are only not shown, on this computer: Hidden and muted shows them again."
- **Hide messages with this text**: every message with the same text, also later ones. Two texts count as the same
  when they are equal once letter case is ignored and these characters are left out: white space; marks written as
  characters of their own, such as an accent added to a letter or a vowel sign; and invisible, control, direction and
  private-use characters. Of a long message, about the first 4 KiB count. In writing systems whose letters carry such
  marks, two different words can count as the same text, so hiding one hides the other: in Hindi, काम (work) and कम
  (less) differ only in a vowel sign. A message with no visible text cannot be hidden by its text.
- **Mute this payer…**: every message that a coin of the payer's address pays for, after asking. It mutes an address
  of coins, not a person. Only a payer with an address can be muted.
- **Messages paid by this payer** (in More only) searches for them instead.

After a hide, the line under the search box offers Undo for ten seconds (Ctrl+Z). Undo shows the messages again where
they were, and the list keeps its place, its current row and its selected rows. FEXT settings has three more rules,
without lists:

- **Hide repeated texts**: of the messages with the same text (in the sense above), only one is shown: the first that
  the list reads and shows since you switched the rule on or the program started. When you switch the rule on, the
  list reads the unconfirmed messages first, then those on the screen and about a screen above and below it, from the
  newest down, then the others from the newest down. So the copy that stays shown is usually an unconfirmed one if
  there is one, else the newest on or near the screen, else the newest. Copies that the list reads later, new ones
  too, are hidden, and a search does not find them. A copy that another rule or one of your lists hides when the list
  reads it does not count: the next copy read is the one shown. But a copy that was shown keeps its text when
  something other than Hide this message hides it later: when you mute its payer, set a higher fee rate or switch on
  plain ASCII only, or when it was unconfirmed and left the mempool without being confirmed. No copy of that text is
  then shown until you switch the rule off and on again or start the program again. The rule remembers about 390,000
  texts; after that, copies of the texts it could not remember are shown, and the line under the search box says "Hide
  repeated texts cannot remember more texts, so copies of texts read from now on are shown."
- **Show only messages of plain ASCII text**.
- **Hide messages that paid a fee rate below** a rate in atom/vB. A message whose fee is not known stays shown.

A rule switched off, or a lower fee rate, shows the messages again as Undo does: the list keeps its place, its current
row and its selected rows.

The index looks up who paid for a new message, and its fee, a moment after the message arrives (later while the node
catches up with the chain). While you mute a payer, hide messages by their fee rate or search by payer, a new message
appears in the list, and counts on the tab's button, only then.

**Hidden and muted…** in More lists what you hid and muted, in three tabs (Messages, Payers, Texts), with the date of
each. Select entries and choose Show again or Unmute; here too the list keeps its place, its current row and its
selected rows. The lists hold at most 20,000 messages, 10,000 payers and 10,000 texts; a full list takes no more until
you remove some, and FEXT says so.

### The files

The lists are kept in the folder `fext` of the data directory (testnet and regtest have their own), which FEXT makes
the first time you hide or mute something:

| File | What it holds |
|---|---|
| `hidden-messages` | the transaction and output of each hidden message, its block, and when you hid it |
| `muted-payers` | the script of each muted payer, and when you muted it |
| `hidden-texts` | a keyed hash of each hidden text and its first 120 bytes, so that the list can show which text it is |
| `text-key` | the random key of those hashes: a list of hidden texts is used only with the key it was made with |

Each file is written whole at each change, so that a crash leaves the old file or the new one. A program stopped in the
middle of a write can also leave a file `<name>.XXXXXX` beside the list (its name and six random letters and digits):
a part of a list, which FEXT never reads and never deletes. You may delete it.

- A file that cannot be read is renamed `<name>.bad-<time>` (the time in seconds since 1970), never deleted, and its
  list starts empty. A banner says so.
- A file made by a newer version of the program, a file that is not an ordinary file (such as a link), and a damaged
  file that could not be renamed are left as they are and not used, and a banner names them. FEXT then does not
  write that list: what you hide or mute there lasts until the program closes, and the line under the search box says
  so.
- **Privacy.** The files are as private as your data directory: whoever can read it can read what you hid and muted,
  with the start of each hidden text. FEXT sends nothing anywhere. Reset Options and `-resetguisettings` leave these
  files alone.

## The details window and the transaction view

Enter, a double click or Show details opens a message's details window. It shows the message's status (confirmed in
block N with its confirmations, confirming, or unconfirmed since this node first saw it), the block's time as its
miner set it, the block, the transaction and output, Paid by, the fee, the size, the coins it burns, its kind (text,
binary or empty, and how its script holds it) and the transaction's other OP_RETURN outputs; then the message, as text
or in hexadecimal. A notice above it says: "Written by whoever paid for this transaction. Shown as plain text. FEXT
never acts on what a message says."

The window follows its message: it says so when the message leaves the chain in a reorganisation, is removed for the
size limit, or leaves the mempool. Of a very long message it shows the first 262,144 characters, or bytes in
hexadecimal; Copy as hex copies the whole message. At most eight details windows are open at once, and a ninth closes
the oldest; so it is with transaction views.

Transaction… (or Show transaction in the row menu) opens the transaction view: the transaction's inputs with the coins
they spend, its outputs (messages, payments and change), its fee and size, and its MWEB part, whose amounts and
addresses are hidden by design. It lists at most 10,000 inputs and 10,000 outputs.

**"Paid by" names a coin, not a person.** It is the coin that the transaction's first input spends. Whoever controls
that coin may have written the message, or anyone who built the transaction with its owner; the inputs need not belong
to one person; and FEXT does not know which computer sent the transaction. New coins (coinbase) and MWEB peg-outs have
no ordinary payer, and a node that prunes may no longer know the coin ("not known").

## Copying

The row menu (a right click, or the menu key) offers Copy text, Copy as hex (the message's bytes or its whole script),
Copy transaction ID, Copy message ID (the transaction ID, a colon and the output's number), Copy paid-by address and
Copy block height. The details window has copy buttons, and Ctrl+C in the list copies the current cell (from Paid by,
the whole address).

Copy text copies the text as the details window shows it, with its replacements, and of a very long message its first
262,144 characters; Copy as hex gives the exact bytes, all of them. Only plain text is copied, and only when you ask.
FEXT waits at most two seconds to read a message; if that is not enough, nothing is copied and a box says so.

## Export to a CSV file

Export…, in More or in the row menu, writes the selected messages, or all that the list holds, to a CSV file you
choose, in the list's order.

- **The file**: UTF-8, a line of column names, then a line per message: Block ("unconfirmed" for an unconfirmed
  message), Time (UTC) in ISO 8601, Transaction ID, Output, Paid by, Fee rate (atom/vB), Size (bytes), Text and Hex.
  Text is the message as the list shows it, on one line (line breaks as ↵), at most 65,536 characters; Hex is all of
  its bytes. Every field is in quotes. The file begins with a byte order mark (the bytes `EF BB BF`), by which a
  spreadsheet knows that the file is UTF-8. If your spreadsheet asks for the file's encoding, choose UTF-8 (Unicode):
  only then does it read the quotes and the apostrophes described below as FEXT wrote them. A program that does not
  expect the mark reads it as the beginning of the first column name; in Python, open the file with the encoding
  `utf-8-sig`.
- **Formula characters.** A spreadsheet may take a cell that begins with `=`, `+`, `-` or `@` (or their full-width
  forms) for a formula and run it. So FEXT puts an apostrophe:
  - at the start of a field whose first character other than white space is one of them, or that begins with a tab
    or a line break;
  - right after a semicolon that one of them follows (with only white space or quotes between), because a
    spreadsheet that separates cells with semicolons begins a new cell there, also inside a field.

  The text changes by these apostrophes only: `x;=1+1` is written `x;'=1+1`, and `;-)` is written `;'-)`. The Hex
  column always holds the exact bytes.
- **Limits**: at most 100,000 messages and 256 MiB; the disk must have room for the file and 64 MiB more. When the
  list holds more than 100,000 messages, the export offers the newest 100,000.
- **Nothing half-written**: the chosen file is replaced only when the export is complete. If it stops (Stop, a limit,
  the disk, or blocks that left the chain meanwhile), nothing is saved.

## Keyboard and screen readers

| Key | What it does |
|---|---|
| Alt+5 | shows the FEXT tab |
| Ctrl+F | goes to the search box; there Enter searches at once and Esc empties it |
| Ctrl+Shift+V | switches between the table and the chat cards |
| Ctrl+Enter, in the box under the list | shows what sending the message costs and asks before it is sent |
| Space, in the list of coins | ticks the current coin, or takes the tick away |
| +, - | expand and fold the current row of the table |
| Enter | opens the details window of the current message; on a row that could not be read, reads it again |
| Menu key | opens the row menu |
| Ctrl+C | copies the current cell |
| Delete | hides the selected messages, at most 1,000 at a time |
| Ctrl+Z | undoes a hide while its Undo shows |
| Esc, in the list | lets go of the selected rows; the current row stays |

On macOS, Ctrl in these keys is the Command key and Alt the Option key: ⌘F, ⌘⇧V, ⌘C, ⌘Z and ⌥5. Delete is the
forward delete key there (fn and Delete on a laptop's keyboard).

Every control has a name for screen readers. The State column is read as a word, and a message's cell as its text, as
the tab shows it; what a screen reader is told about the program's own controls never holds text from a message. The
FEXT button is read as "FEXT, 3 new messages". The Tab key goes from the list to the box under it, and leaves the box
again. Nothing in the tab goes away on a timer except Undo, and Hidden and muted can always show a message again.

## Known limits

- **A very large history on a slow disk.** The list reads the messages of the screen as you scroll. With millions of
  messages on a hard disk, a fast scroll can leave rows that show only "…" for a while (a screen reader says "Not read
  yet").
- **When the whole list must be read again**, after a reorganisation deeper than about 128 blocks that hold messages
  and in a few rarer cases, the window does not answer for about a fifth to a quarter of a second per million
  messages in the list. The list holds at most two million messages at a time: scrolling further lets the far end
  go, to be read again when you come back.
- **Hiding by text** leaves out marks written as characters of their own, such as accents and vowel signs, when it
  compares texts. In writing systems whose letters carry such marks, two different words can count as the same text,
  so hiding one hides the other: in Hindi, काम (work) and कम (less) differ only in a vowel sign.
- Text search and the plain ASCII filter check the first 64 KiB of each confirmed output script unless you ask for
  whole messages. They check the first 4 KiB for unconfirmed messages. Hiding by text compares about the first 4 KiB.
- The other limits are given above: the unconfirmed messages, expanded rows, a sorted table, one hide, the hidden and
  muted lists, the export, and the details window.

## Not in this release

- Saved filters, to keep a search and use it again.

## Building without the program

ferrite-qt-fext is built by default wherever the GUI and the wallet are built; `./configure --disable-fext-gui` builds
without it. The other programs are built the same way with or without it, and the Windows installer of a build
without it is the one of ferrite-qt alone. The OP_RETURN index is part of the node in every build: ferrited and
ferrite-qt keep it with `-opreturnindex`.
