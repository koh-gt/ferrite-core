P2P and network changes
-----------------------

- On Windows and macOS the node now waits for its peers' data in the same way as
  on Linux: it wakes up when a connection can be read from or written to, and no
  longer for the other conditions that a system may report.
