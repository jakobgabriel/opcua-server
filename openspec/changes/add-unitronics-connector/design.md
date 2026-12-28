# Design

- **Modules.** `gw_unitronics.c` (addresses, values) and `gw_unitronics_frame.c` (messages, checksums, replies) have no I/O and are fuzzed. `gw_kind_unitronics.c` batches and maps errors, `gw_kind_unitronics_io.c` owns the socket. The bridge says only how a point is read; polling is the runtime's.
- **ASCII first.** Both sources agree on the ASCII commands for bits and integers, so these are read and written with them. Floats are written in ASCII and read, like timers and counters, with binary command 77; only the Python client has these. A binary request holds one block of one operand: how a reply pads the bits of mixed blocks is not certain, and this avoids it.
- **Floats** are stored with their two 16-bit halves swapped, in both kinds of message.
- **Late replies.** Each request has a new message id, so a late reply is dropped; no new connection is needed.
- **Requests the PLC leaves unanswered.** No reference shows a refusal. After a timeout the connector asks for the PLC's identification. When that is answered and the reply still has not come, the PLC is alive and does not serve the request: the batch is read address by address, and an address alone is marked refused for the quarantine. When the late reply comes first, or nothing does, it is a timeout and no address is blamed. At most five such addresses are looked for in one read, so that a long list of them cannot hold up the connector.
- **Writes are sent once,** also when the connection breaks: the PLC may have done the first one.
- **Run state is not known.** No reference tells how to read it. The kind has no `refuse_when`, rather than one that guesses.
- **Read-only.** System floats, timers and counters: no reference has a command that writes them.
- **Limits.** 120 16-bit units or 255 bits to a request keep every message under 500 bytes, which one client gives as the PLC's limit.
- **Unit id** is sent as two hexadecimal digits, as the Metasploit module does; the Python client sends decimal ones. They are the same up to 9, and the docs say so.
