# Design

- **Modules.** `gw_keyence.c` (addresses, values, commands) and `gw_keyence_reply.c` (replies) have no I/O and are fuzzed. `gw_kind_keyence.c` batches and maps errors, `gw_kind_keyence_io.c` owns the socket. The bridge says only how a point is read; polling is the runtime's (`gw_bridge_poll.c`).
- **Late replies.** Host Link replies carry no number. A reply that arrives after its timeout would be taken for the answer to the next command and put a wrong value, with good quality, under another address. After a timeout or an unexpected reply the next command goes out on a new socket, for UDP too: the late datagram goes to the old port.
- **One format on the wire.** Words are read and written as `.U`, 32-bit devices as `.D`; signs, floats, BCD and strings are made from these in the gateway. So one parser of unsigned numbers reads every reply, and it checks count and range.
- **Relays in words.** Relays are read as words of 16 that start at a channel: 16 times fewer values than relay by relay.
- **Errors.** E0 (device number) and E1 (command) mark an address as refused for the quarantine. `?E` does not tell a light error from a heavy one, so it degrades the connector but does not make values uncertain or count as a fault for `refuse_when`; a heavy one stops the CPU, which the mode shows.
- **Assumption.** Strings have their first character in the high byte. An address's order with swapped bytes gives the other way.
