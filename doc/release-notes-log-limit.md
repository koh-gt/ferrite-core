Changes to the debug log
------------------------

- Each place in the code now writes at most 1 MiB to `debug.log` within an
  hour. After that its messages are left out of the file until the hour is
  over, so that messages which other nodes cause cannot fill the disk. The
  file says when this starts, marks every line with `[*]` while messages are
  being left out, and says afterwards how much is missing. Messages of the
  categories that `-debug` turns on, the message for each new block and the
  output of `-printtoconsole` are not limited. If this output is kept, for
  example by Docker or by the system journal, set a limit on its size there.
- The limit also holds for a wallet's own messages. If a rescan finds more than
  about 7,000 transactions of a wallet within an hour, `debug.log` names only
  some of them. The wallet has all of them.
