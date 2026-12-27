# Design

- **Modules.** `gw_panasonic.c` (addresses, values, commands) and `gw_panasonic_frame.c` (frames, checksum, replies) have no I/O and are fuzzed. `gw_kind_panasonic.c` batches and maps errors, `gw_kind_panasonic_io.c` owns the socket. The bridge says only how a point is read; polling is the runtime's (`gw_bridge_poll.c`).
- **Late replies.** A reply names its command but not the address. A reply that arrives after its timeout would be taken for the answer to the next read and put a wrong value, with good quality, under another address. After a timeout or an unexpected reply the next command goes out on a new socket, for UDP too.
- **Frame length.** Old controllers do not answer an expansion frame at all, instead of refusing it. So `auto` asks for the status in one at each connect and falls back to standard frames when it times out.
- **Single-frame replies only.** The longest read is chosen so that its reply fits one frame; a reply announced as one of several is an error.
- **Relays in words.** Relays are read as words of 16: far fewer values than relay by relay. Contacts of timers and counters have no word form and are read eight at a time.
- **Errors.** 42, 60, 61, 66 and 67 mark an address as refused for the quarantine. The self-diagnostic error does not tell a light fault from a heavy one, so it degrades the connector but does not make values uncertain or count as a fault for `refuse_when`; a heavy one stops the CPU, which the mode shows.
- **Assumption.** Strings have their first character in the low byte. An address's order with swapped bytes gives the other way.
