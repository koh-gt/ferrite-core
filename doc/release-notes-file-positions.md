Validation changes
------------------

- Positions in the block files and undo files are now kept in 64 bits, on
  Windows and on 32-bit systems too. The files and the block index are stored
  as before, so nothing has to be built again, and an earlier release can read
  them as long as none of the files is larger than 4 GiB.
