P2P and network changes
-----------------------

- A node now checks how much work a chain of headers holds before it stores the
  headers. It downloads the headers of such a chain once to add up their work,
  and once more to store them when there is enough of it: at least the minimum
  chain work of the release, and about the work of the node's own chain once it
  is synced. A first sync therefore downloads the headers twice and takes some
  minutes longer, more on a slow computer. The first pass shows in the log as
  `Pre-synchronizing blockheaders` and in the window as `Pre-syncing Headers`.

- During the initial headers sync, a node disconnects an outbound peer whose
  chain of headers turns out to have too little work, and asks another peer.

- Peers with the `noban` permission are trusted to send a useful chain, and their
  headers are stored at once.

- A node asks a peer for headers once at a time and waits up to two minutes for
  the answer. It asks a peer to announce blocks by their headers (`sendheaders`,
  BIP 130) only once that peer has shown a chain with the minimum chain work.

Updated RPCs
------------

- `getpeerinfo` has a new field `presynced_headers`: the height that the first
  pass has reached with this peer, or -1 when none runs.
