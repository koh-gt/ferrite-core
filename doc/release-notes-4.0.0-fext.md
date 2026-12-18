<!-- The sections of the v4.0.0 release notes on ferrite-qt-fext and its FEXT tab: they go under "Changes in v4.0.0"
     of doc/ferrite-release-notes/release-notes-4.0.0.md, the first under "New features" after the OP_RETURN index,
     the second under "Building" and the third under "Documentation". -->

### New features
#### ferrite-qt-fext, the wallet with a FEXT tab
This release adds a second GUI program, ferrite-qt-fext: the wallet of ferrite-qt with one more tab, FEXT, which shows
the messages written into the chain, the data of its OP_RETURN outputs, read from the node's OP_RETURN index.
Everything else is ferrite-qt's: the wallet and its tabs, the options, `ferrite.conf` and the data directory. The
window's title begins with "Ferrite Core FEXT", and the tab's button is the fifth of the toolbar (Alt+5). ferrite-qt
itself has no FEXT tab and is unchanged by it.

* **Where it is.** The archives that a build makes for Linux and Windows hold `ferrite-qt-fext` (on Windows
  `ferrite-qt-fext.exe`) beside `ferrite-qt`, and its manual page is `ferrite-qt-fext.1`. The Windows installer puts
  it beside `ferrite-qt.exe` with its own Start menu entry, "Ferrite Core FEXT (64-bit)"; `ferrite:` links still open
  ferrite-qt. The disk image of a macOS build holds Ferrite-Qt.app only.
* **One data directory, one program at a time.** ferrite-qt-fext uses the data directory, `ferrite.conf`, wallets and
  settings of ferrite-qt. Only one of ferrite-qt-fext, ferrite-qt and ferrited can use a data directory at a time; the
  programs can be used one after the other.
* **The tab.** The messages, as a table or as chat cards: the confirmed ones in the order of the chain, then the
  unconfirmed ones of the node's mempool. A count of new messages on the tab's button while the tab is not shown.
  Search by text, by transaction, by the address that paid, and by block or date. Hiding messages, texts and payers on
  this computer only. A details window for each message and a view of the transaction behind it, copy actions, and an
  export of up to 100,000 messages to a CSV file. Messages are written by strangers, so the tab shows them as plain
  text only: never as a link or as formatted text, with every character that could hide text or turn its direction
  replaced by a visible mark, and never inside the program's own texts. "Paid by" names the coin that paid for a
  message, not a person.
* **The index.** ferrite-qt-fext keeps the OP_RETURN index by default, except with `-disablewallet`, which also
  removes the tab. The index takes about 700 bytes of disk for each short message. Its options are the index's:
  `-opreturnindex`, `-opreturnmaxsize`, `-opreturnmempool` and `-opreturnreindex`, or `-fextindex`, `-fextmaxsize`,
  `-fextmempool` and `-fextreindex`. The tab calls the index "the FEXT record", and its dialog "History on this
  computer" switches the index and its list of unconfirmed messages on and off, sets the size limit (and asks before a
  lower limit removes messages) and rebuilds the index. The program remembers these choices for its next start, unless
  an option set in `ferrite.conf` or on the command line says otherwise.
* **Files it adds**, in the data directory (for testnet and regtest, in their folders of it): `indexes/opreturn`, the
  index; and `fext`, which holds the user's lists of hidden messages, muted payers and hidden texts with the key of
  their hashes (`hidden-messages`, `muted-payers`, `hidden-texts`, `text-key`), made when the user first hides or
  mutes something. A list that cannot be read is set aside as `<name>.bad-<time>`, never deleted, and a list made by a
  newer version is left as it is. The tab's settings are kept with ferrite-qt's.
* **Known limits.** The tab's own texts are in English in this release. The list of unconfirmed messages holds at most
  1,000 transactions, and 356 more while their coins are looked up; when it is full, the transactions that pay the
  lowest fee rates are left out until they are mined. The hidden and muted lists hold at most 20,000 messages, 10,000
  payers and 10,000 texts. Hiding by text counts texts that differ only in letter case, white space, marks such as
  accents and vowel signs, or invisible, control, direction and private-use characters as the same, so in writing
  systems whose letters carry such marks two different words can count as the same text, and hiding one hides the
  other. A text search reads the first 64 KiB of a long message, unless the settings ask for whole messages. With
  millions of messages on a slow disk, a fast scroll can show rows that are not read yet for a while; and when the
  whole list must be read again, after a reorganisation deeper than about 128 blocks with messages and in rarer
  cases, the window does not answer for about a fifth to a quarter of a second per million messages in the list.
* **Not in this release:** publishing a message from the tab, and saved filters.

### Building
ferrite-qt-fext is built by default wherever the GUI and the wallet are built; `--disable-fext-gui` builds without it.
The other programs are built the same way with or without it, and the Windows installer of a build without it holds
them alone, as before. The installer of a build with it is compressed with a dictionary of 64 MiB instead of 8 MiB:
the second GUI program shares most of its code with the first, and so adds only a part of its size. Making that
installer takes about ten times as much memory as the dictionary.

### Documentation
`doc/fext.md` describes ferrite-qt-fext for the people who use it and for those who run it for others: the program and
its data directory, why messages are shown as they are, the index and its switches, pruned nodes and gaps, each banner,
the unconfirmed messages, the list, the count of new messages, search, hiding and muting with their files, the details
window and the transaction view, copying, the CSV export, the keyboard and screen readers, and the known limits.
