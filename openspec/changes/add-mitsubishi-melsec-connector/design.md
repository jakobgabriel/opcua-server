# Design

## Frames

The connector speaks the binary code only. A 3E request:

| Bytes | Field | Value |
|---|---|---|
| 2 | subheader | 50 00 (4E: 54 00, then a 2-byte serial number and 00 00) |
| 1 | network number | `network`, 0 = the connected station |
| 1 | PC number | `pc`, 255 = the connected station |
| 2 | request destination module I/O number | `module_io`, 0x03FF = the own CPU |
| 1 | request destination module station number | `module_station` |
| 2 | request data length | the bytes that follow |
| 2 | monitoring timer | 250 ms units: half of `timeout_ms` |
| 2, 2 | command, subcommand | |
| … | request data | |

All numbers are little-endian. A response starts with D0 00 (4E: D4 00, the serial number,
00 00), repeats the route, gives the response data length, then a 2-byte end code. On success
the data follows; on an error, the error information: the route of the station that answered
and the command and subcommand it refused.

Commands used:

| Command | Subcommand | Use |
|---|---|---|
| 04 01 Batch Read | 0000 words, 0001 bits (iQ-R: 0002, 0003) | device number, device code, points |
| 14 01 Batch Write | as for read | device number, device code, points, data |
| 01 01 Read CPU Model Name | 0000 | 16 ASCII characters and a model code; logged at connect |

A device part is the device number (3 bytes; iQ-R 4) and the device code (1 byte; iQ-R 2).

## Devices

| Device | Code | Kind | Number |
|---|---|---|---|
| X, Y | 0x9C, 0x9D | bit | hex (FX5: octal) |
| M, L, F, V, S, SM | 0x90, 0x92, 0x93, 0x94, 0x98, 0x91 | bit | decimal |
| B, SB, DX, DY | 0xA0, 0xA1, 0xA2, 0xA3 | bit | hex |
| TS, TC, SS, SC, CS, CC | 0xC1, 0xC0, 0xC7, 0xC6, 0xC4, 0xC3 | bit, bit units only, read-only | decimal |
| D, SD, R, Z | 0xA8, 0xA9, 0xAF, 0xCC | word | decimal |
| W, SW, ZR | 0xB4, 0xB5, 0xB0 | word | hex |
| TN, SN, CN | 0xC2, 0xC8, 0xC5 | word | decimal |

The codes agree with the source of `pymcprotocol` (MIT) and with the MC protocol reference.

## Reading

Each address becomes (device code, units, start, count):

- word devices: start = the number, count = the type's words;
- bit devices: in word units, start = number / 16, a bool reads its word and takes bit
  number % 16; a numeric type must start at a multiple of 16;
- timer and counter contacts and coils: in bit units, one point; the answer packs two points
  per byte, the first in the high nibble.

Addresses are sorted by (code, units, start) and joined into runs while the next start is at most
`max_gap` beyond the run's end and the run stays within `max_words` (bit units: 7168 points).
A run's answer must hold exactly the requested words (2 bytes each) or points ((n + 1) / 2
bytes); otherwise its values are `bad`. A refused run is read address by address.

## Byte order

Each word is little-endian on the wire. The codec turns the words into numbers first, so the
order names only how the value's bytes lie across words, as for FINS and Modbus: `cdab` (the
low word first) is MELSEC's own layout and the default. Strings are stored in character order
(the first character in the low byte) and ignore the order.

## Operating status

SD203 holds the CPU's operating status in its low 4 bits: 0 RUN, 1 STEP-RUN, 2 STOP, 3 PAUSE.
The connector reads it every `status_interval_ms` with an ordinary Batch Read. STOP and PAUSE
degrade the connector and make values `uncertain`. A CPU that refuses the read is taken as
running and the read is not repeated.

## Matching answers

The connector is synchronous: one request at a time. A 4E frame carries a serial number and an
answer with another serial (late, for a request that timed out) is dropped. A 3E frame has
none, so after a timeout over TCP the connector closes the connection and opens a new one before
the next request: a late answer can never be read as the answer to a different request. Over UDP
datagrams that arrived late are dropped before each request, and 4E is recommended.

## Errors and reconnects

- A response header that is not the frame's response subheader ends the connection with a
  message naming the likely setting: an ASCII answer means the port expects ASCII, a 4E answer
  to a 3E request means `frame` is wrong.
- A response data length below 2 or above 4098 ends the connection.
- A closed TCP connection is opened again once and the request repeated, at most every 5 s, so a
  PLC that closes idle connections (the *alive check*) does not make values `bad`.
- `reconnect_after_timeouts` timeouts in a row end the connection; the runtime reconnects with
  back-off.

## Not done

- ASCII code: every MELSEC port can be set to binary, which is shorter and simpler.
- Random read (04 03) and monitor registration: batched reads cover the common layouts.
- 1E frames (FX3 with an Ethernet adapter) and the serial (1C–4C) frames.
- Bit writes into word devices: no MC command does it; a read-modify-write would race the PLC
  program.
- Long timers and counters (LTN, LCN) and LZ of iQ-R.
