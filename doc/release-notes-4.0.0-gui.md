### Changed defaults and settings
#### Watch-only balances on the Overview tab
The Overview tab no longer shows the balances of watch-only addresses in a second column beside a wallet's own
balances, unless the new option "Show watch-only balances separately" (Settings > Options > Wallet; on macOS:
Preferences > Wallet) is ticked. The option is off by default, also after an upgrade, and Reset Options turns it off
again. While it is off, a wallet that has private keys and watch-only addresses with funds shows a line under Total
that says the watch-only balances are hidden (not in privacy mode). A wallet without private keys still shows its
watch-only balances; the Transactions tab and the RPCs are unchanged. ferrite-qt and ferrite-qt-fext share the option.
