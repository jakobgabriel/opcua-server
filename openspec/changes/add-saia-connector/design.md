# Design

- **Modules.** `gw_saia.c` (addresses, values) and `gw_saia_frame.c` (telegrams, checksum, replies) have no I/O and are fuzzed. `gw_kind_saia.c` batches and maps errors, `gw_kind_saia_io.c` owns the socket. The bridge says only how a point is read; polling is the runtime's.
- **Late replies.** A reply holds the sequence number of its request, and nothing else of it. Each request has a new number, so a late reply is dropped; no new socket is needed.
- **Repeats.** UDP loses datagrams, so reads are repeated with the same number. Writes are not: the PLC may have done the first one, and by the time of the second its program or a panel may have changed the value again.
- **Station number.** 255 is answered by the PCD at the address whatever its number. The connector uses it once, to ask for the number, and then the number itself: with 255 a gateway would never pass a telegram on, and a wrong IP address would not be noticed.
- **Floating point.** `ffp` is a type of its own beside `float32`, not a setting of the connector: programs mix both in one PCD. The default is `int32`, since a register does not say what it holds.
- **Data blocks are read-only.** Wireshark's dissector names the write command but not its data, and neither client has it. A guess could write to the wrong element.
- **Status.** Run and conditional run are running. Stop and halt make values uncertain; halt counts as a fault for `refuse_when`, since a PCD halts on an error its program does not handle. Any other letter is taken as running, its state unknown to a write policy.
- **Limits.** 32 words or 128 bits to a request, which both clients use. Code 1 answers a request for an element that does not exist, so it marks an address as refused for the quarantine.
