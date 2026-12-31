Wallet
------

- A descriptor wallet file must hold the table of a wallet and nothing else.
  Ferrite Core refuses a file with another table, an index, a view or a trigger,
  leaves it as it is and says what it found. No version of Ferrite Core writes
  such a file. If you added something to a wallet file with another program,
  remove it with that program on a copy of the file, and open the copy.
