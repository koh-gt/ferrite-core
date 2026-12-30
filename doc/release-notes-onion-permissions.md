P2P and network changes
-----------------------

- `-whitelist` no longer gives permissions to peers that connect through Tor to
  the address that the node keeps for Tor. This is `127.0.0.1:9575`, or each
  address given with `-bind=<addr>:<port>=onion`. Such a peer reaches the node
  from the address of the local Tor daemon, which says nothing about who the
  peer is.
- If you set up an onion service yourself in `torrc`, let it lead to this
  address (see `doc/tor.md`) and not to the ordinary port 9574. The node cannot
  tell that a peer on the ordinary port comes through Tor, so `-whitelist` still
  gives it permissions there.
- To give permissions to peers that connect through Tor, point an onion service
  at an address of its own and name this address in `-whitebind`.
