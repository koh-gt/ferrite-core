P2P and network changes
-----------------------

- `-whitelist` no longer gives permissions to peers that connect through Tor.
  Such a peer reaches the node from the address of the local Tor daemon, which
  says nothing about who the peer is. To give permissions to peers that connect
  through Tor, point a hidden service at an address of its own and name this
  address in `-whitebind`.
