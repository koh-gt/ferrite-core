Updated settings
----------------

- `-maxmempool` can be 1000000 MB (1 TB) at most on 64-bit systems. A node with a
  higher value does not start and says why. The option takes megabytes, so this
  also catches a value given in bytes.
