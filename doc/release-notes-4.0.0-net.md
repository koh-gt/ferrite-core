<!-- The network sections of the v4.0.0 release notes: the first goes under "Changed defaults and settings" and
     the last under "Miscellaneous" of doc/ferrite-release-notes/release-notes-4.0.0.md. -->

### Changed defaults and settings
#### Large block messages from inbound peers
Since v3.3.1 the block and compact block messages over 4 MB that inbound peers are still sending share a total of
128 MB. Such a message now counts toward the total with the bytes the node has received of it so far, instead of the
whole length that its header announces. A peer therefore holds only as much of the total as it has sent: peers that
send their messages slowly, or stop in the middle of one, no longer take more room from other inbound peers than
that. A peer whose next bytes would take the total over 128 MB is disconnected at that point, in the middle of its
message; before, it was disconnected when the header of the message arrived. As before, it is not banned and may
reconnect, and messages of up to 4 MB and messages from outbound peers do not count.

A peer is now also disconnected when its message that counts toward the total stays unfinished for longer than 20
minutes, whatever the peer's protocol version; until now only the ping timeout ended such a message, and only for
peers recent enough to answer the node's pings.

Inbound peers with the `noban` permission no longer count toward the total either, so it never disconnects them;
each of them can make the node hold one unfinished message of up to 32 MB outside the total. `noban` is among the
default permissions of `-whitelist` and `-whitebind`: every entry without a permission list grants it. Do not
whitelist an address through which peers you do not know connect, such as a proxy's or the local address of an onion
service: every peer that connects through it gets the permission.

### Miscellaneous
P2P: with `-debug=net` the node logs `LARGE MESSAGES TOTAL (<type>, <length> bytes, <received> received), peer=<id>`
when it disconnects a peer because of the total (v3.3.1 logged
`HEADER ERROR - LARGE MESSAGES TOTAL (<type>, <length> bytes), peer=<id>`), and
`large message unfinished for <n>s, disconnecting peer=<id>` when it disconnects a peer because of the time limit.

P2P: a look-up of a peer's state could race with the removal of a disconnecting peer's state on another thread and
stop the node. Every look-up of a peer's state now holds the lock that guards these states.
