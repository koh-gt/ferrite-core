Wallet
------

- Open a wallet file only if it is your own or comes from somebody you trust, as
  you would with a program. The files of legacy wallets are read by Berkeley DB
  4.8, which its maker no longer updates. Ferrite Core keeps this version
  because newer ones change the files, so that older releases could not open
  them.
