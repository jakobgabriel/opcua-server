# Design

## Frames

A FINS command is a 10-byte header followed by a two-byte command code and parameters:

| Byte | Field | Value |
|---|---|---|
| 0 | ICF | 0x80: command, response required. Responses have bit 6 set (0xC0/0xC1). |
| 1 | RSV | 0 |
| 2 | GCT | 2, the gateway count |
| 3–5 | DNA, DA1, DA2 | destination network, node, unit (0 = the CPU) |
| 6–8 | SNA, SA1, SA2 | source network, node, unit |
| 9 | SID | service id, echoed in the response |

A response repeats MRC/SRC and then has a two-byte end code. Bit 7 of the first byte (relay
error) and bits 6–7 of the second (CPU error flags) are masked off. The rest is 0 on success.

Commands used:

| Code | Name | Use |
|---|---|---|
| 01 01 | Memory Area Read | area, address (2), bit (1), count (2) → count words or bytes |
| 01 02 | Memory Area Write | area, address, bit, count, data |
| 05 01 | Controller Data Read | the CPU model and version, logged at connect |
| 06 01 | Controller Status Read | the operating mode: 0 PROGRAM, 2 MONITOR, 4 RUN |

## Memory areas

| Address | Word code | Bit code | Note |
|---|---|---|---|
| `CIO<n>` | 0xB0 | 0x30 | |
| `W<n>` | 0xB1 | 0x31 | |
| `H<n>` | 0xB2 | 0x32 | |
| `A<n>` | 0xB3 | 0x33 | |
| `D<n>` | 0x82 | 0x02 | `DM<n>` also |
| `E<b>_<n>` | 0xA0+b (b 0–F), 0x60+b−0x10 (b 10–18) | 0x20+b, 0xE0+b−0x10 | bank in hex |
| `T<n>` / `C<n>` | 0x89 | | present value; counters at 0x8000+n |
| `TF<n>` / `CF<n>` | | 0x09 | completion flag, one byte per flag |

These codes are the CS/CJ/CP/NJ codes. They were checked against the source of libfins and the Python `fins`
package. The older C-series codes (CV mode) are not supported.

A bit of a word area (`D100.5`) is read with its word and written with the bit code. A bit
write does not touch the other bits of the word. Bits are 0–15.

## Words, bytes and types

A word goes over the wire big-endian. Omron stores 32- and 64-bit values with the low word
first, so the default order is `cdab`, word-swapped. It is set by `byte_order` on the connector
or as the third part of an address. A string fills words high byte first, so only a byte swap
(`badc`, `dcba`) changes it. `bcd16` and `bcd32` decode 4 and 8 BCD digits. An invalid digit
makes the value bad.

## Transport

- **TCP** (default): the connector connects to port 9600 and sends the node address
  handshake (command 0, client node from `src_node`, 0 = automatic). The answer (command 1)
  gives the client and server nodes. Data frames are command 2. An error frame (command 3) or
  a handshake error code ends the connection with a message, e.g. "all connections are in
  use" (0x20).
- **UDP**: one datagram per frame, on a connected socket. `src_node` defaults to the last octet of
  the gateway's own address. Older
  Ethernet units answer to an IP derived from SA1, so it must match the last octet of the
  host's address. This often fails in containers, so TCP is the default and recommended.

Every length from the network is checked: a TCP frame longer than 2048 bytes, or shorter than
its header, ends the connection. A response is checked against the request, by the number of
words or bytes and by MRC/SRC. A response with another SID (late, from a request that timed
out) is dropped.

## Reads

`read` parses all addresses first. One invalid address fails the whole request (422), as with
the other kinds. Then it sorts them by read area and word, and makes runs of addresses at most
`max_gap` words apart, each at most `max_words` (default 500, at most 999). Each run is one
Memory Area Read. An end code for a run of more than one address reads those addresses one by
one. An end code for one address makes that value bad with the code's text.

The connector is synchronous on its connector thread, like `modbus`. It has no subscriptions:
routes and the bridge poll it.

## Operating mode

Controller Status Read is sent at connect and then at most every `status_interval_ms` (default
5000, 0 = never), before a read. In PROGRAM mode the connector is degraded and read values are
`uncertain` with "the PLC is in PROGRAM mode". In MONITOR or RUN it is running. A CPU that
refuses the command (some CP1 models) is taken as running, and the check is not repeated.

## Failure handling

- **Timeout:** counts toward `reconnect_after_timeouts` (default 3). While timeouts last, the
  connector is degraded. When the limit is reached it reconnects.
- **Closed or reset socket, or a TCP error frame:** the connection is lost, and the runtime
  reconnects with backoff.
- **End code:** the values concerned are bad. The connection stays up.
