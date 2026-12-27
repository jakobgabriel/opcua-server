# Allen-Bradley SLC 500 / MicroLogix (PCCC)

The gateway talks to Allen-Bradley SLC 500 and MicroLogix controllers with PCCC, the command set
these processors share with RSLogix 500, RSLinx and PanelView terminals. On Ethernet, PCCC goes
inside EtherNet/IP: the gateway sends it with the CIP service *Execute PCCC*. The `pccc` connector
kind and the `pccc-to-opcua` bridge do this. The gateway has its own implementation of
EtherNet/IP and PCCC in C. It needs no Rockwell software or library, so it runs on Linux, in a
container or in Kubernetes.

| | |
|---|---|
| Protocol | PCCC (protected typed logical read and write) over EtherNet/IP, TCP port 44818 |
| Controllers | SLC 5/05 (channel 1), MicroLogix 1100 and 1400, and SLC 5/03, 5/04 or MicroLogix 1000/1200/1500 behind a 1761-NET-ENI |
| Addressing | data files: `N7:0`, `N7:0/3`, `B3/28`, `F8:2`, `L9:0`, `ST10:1`, `A11:0`, `S:1`, `O:0/2`, `I:1.2/3`, `T4:0.ACC`, `T4:0/DN`, `C5:0.PRE`, `R6:0.POS` |
| Values | polled; neighbouring elements of a file are read with one request |
| Types | bool, INT (int16), LONG (int32), FLOAT, STRING (82 characters), ASCII (2 characters) |

**When to use it.** SLC 500 and MicroLogix have no OPC UA server and no tag names: their memory
is data files, addressed as in RSLogix 500. ControlLogix, CompactLogix and Micro800 address tags
by name; use the [`cip` kind](allen-bradley-cip.md) for them. PLC-5 is not supported.

## Setting up the controller

Nothing has to be enabled on the processor: an SLC 5/05 or a MicroLogix 1100/1400 answers
EtherNet/IP on its Ethernet port as soon as that port has an IP address (set it in RSLogix 500
under *Channel Configuration → Channel 1*, with BOOTP or on the MicroLogix's display). Older
processors need a 1761-NET-ENI or ENIW module on their serial port; the connector then talks to
the module's IP address.

- **Writes in run mode.** The processor takes writes to data files in run mode. They change the
  same memory the program uses, so write only to addresses the program expects to be written
  from outside, for example setpoints in their own `N` file.
- **Files.** A file must exist in the program before it can be read: RSLogix 500 creates the
  files you define under *Data Files*. An address past the end of a file is refused with
  "illegal command or format (the file or element may not exist)".

## The `pccc` connector

```json
{"id": "mixer1", "kind": "pccc", "config": {"host": "192.168.1.20"}}
```

| Key | Default | Meaning |
|---|---|---|
| `host` | — | The controller's or the NET-ENI's IP address (required). |
| `port` | 44818 | The EtherNet/IP TCP port. |
| `connected` | `true` | Send PCCC over a CIP class 3 connection (Forward Open), as RSLinx does; `false` sends unconnected messages. |
| `timeout_ms` | 2000 | How long to wait for each response. |
| `reconnect_after_timeouts` | 3 | Reconnect after this many timeouts in a row; 0 never. |
| `status_interval_ms` | 5000 | How often the processor's status word S:1 (mode, major fault) is read; 0 never. |
| `poll_interval_ms` | 1000 | Poll interval of routes and bridges from this connector that set none. |
| `quarantine_s` | 60 | How long an address the device refuses is left out of the polls; doubles up to an hour. 0: never. See [Addresses a device refuses](connectors.md#addresses-a-device-refuses). |
| `max_bytes` | 236 | Data bytes per typed read, at most 236. |
| `max_gap` | 0 | Unused elements a read may span to join two addresses of one file. |
| `max_queue` | 0 | Writes held while reconnecting; with 0 they fail with 503. |

**Connected or unconnected.** By default the connector opens a CIP connection to the processor
(Forward Open) and sends every request over it, as RSLinx does. A device that does not take
connections, such as some NET-ENI firmware, refuses the Forward Open. The connector then says
"…; set connected to false for unconnected messages", and with `connected: false` every request
goes as an unconnected message.

### Addresses

`<file>:<element>[.<member>][/<bit>]`, as RSLogix 500 writes them.

| File | Type | File number | Element | Writable |
|---|---|---|---|---|
| `O` output | INT, a word of an output slot | 0, may be left out: `O:0` | slot; `.n` a word of the slot | yes |
| `I` input | INT, a word of an input slot | 1, may be left out: `I:1` | slot; `.n` a word of the slot | no |
| `S` status | INT | 2, may be left out: `S:1` | word | no |
| `B` bit | INT | 3 or any file number | word | yes |
| `N` integer | INT (int16) | any | element | yes |
| `F` float | FLOAT | any | element | yes |
| `L` long | LONG (int32) | any (MicroLogix 1100/1400) | element | yes |
| `ST` string | STRING, up to 82 characters | any | element | yes |
| `A` ASCII | 2 characters | any | element | yes |
| `T` timer | INT members | any | element, with a member | `.PRE`, `.ACC` |
| `C` counter | INT members | any | element, with a member | `.PRE`, `.ACC` |
| `R` control | INT members | any | element, with a member | `.LEN`, `.POS` |

- **Bits.** `/n` addresses a bit of a word: `N7:0/3`, `O:0/2`, `B3:1/12` (bits 0 to 15; 0 to 31 of
  an `L`). A `B` file also takes the bit number across the whole file, as RSLogix 500 shows it:
  `B3/28` is `B3:1/12`. A bit is written with a masked write, which changes that bit only: the
  program's changes to the other bits of the word in the meantime are kept.
- **Timers, counters and controls.** A `T`, `C` or `R` address needs a member. `.PRE` and `.ACC`
  (`.LEN` and `.POS` for `R`) are INT values that can be read and written. The status bits are
  `bool` and read-only: `T4:0/DN` or `T4:0.DN`, for timers `EN`, `TT`, `DN`; for counters `CU`,
  `CD`, `DN`, `OV`, `UN`, `UA`; for controls `EN`, `EU`, `DN`, `EM`, `ER`, `UL`, `IN`, `FD`.
- **I/O words.** `I:1.2` is word 2 of the input slot 1, and `I:1.2/3` its bit 3. Inputs are
  read-only.
- **Strings.** An `ST` element holds up to 82 characters, an `A` element 2. Characters are
  printable ASCII; the processor stores them with the bytes of each word swapped, which the
  connector handles. A string shorter than 2 written to an `A` element is padded with a space.
- **Files and elements** are numbered up to 999.

```bash
curl -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
  http://localhost:8080/connectors/mixer1/read \
  -d '{"addresses": ["N7:0", "N7:1/4", "F8:2", "L9:0", "ST10:0", "T4:0.ACC", "T4:0/DN", "S:1"]}'
```

### How it works

- **Batched reads.** A read of several addresses is grouped by file and sorted. Elements up to
  `max_gap` apart are read with one *protected typed logical read* of at most `max_bytes` bytes
  (236, the most a PCCC reply holds). Whole elements are read: a timer is 3 words, a string 42.
  An I/O address with a word number (`I:1.2`) is read alone. When the processor refuses a
  request for several addresses, they are read one by one, so only the address it refuses is
  `bad`, with its status, e.g. "illegal command or format (the file or element may not exist)
  (STS 10)".
- **Writes** use the *protected typed logical write*. A bit uses the masked write (function AB),
  which the processor carries out in one step on the word.
- **Identity and mode.** At connect the connector reads the processor's identity and logs it,
  e.g. "connected to 192.168.1.20:44818 (1766-L32BXB B/14.00, revision 14.00; PCCC over a CIP
  connection)". Every `status_interval_ms` it reads the status word S:1. Outside run mode
  (program, test, or the key switch on PROG) the connector is `degraded` and values are
  `uncertain` ("the processor is in program mode"). With a major fault (S:1/13) it says "the
  processor is faulted (major error halted)". A processor that refuses S:1 is taken as running.
- **Late replies.** An unconnected request carries a sender context and a connected one a
  sequence count; a reply with another one is late, for a request that timed out, and is
  dropped. Every PCCC request also carries a transaction number (TNS): a reply with another TNS
  ends the connection, so a late value is never taken for the next request's.
- **Timeouts.** Each request waits up to `timeout_ms`. While requests time out the connector is
  `degraded`. After `reconnect_after_timeouts` timeouts in a row it reconnects.
- **Closed connections.** Processors close idle connections and drop them when they restart.
  When a request finds the connection closed, the connector opens it again (session and Forward
  Open) and sends the request once more, without going through the reconnect back-off: values
  stay `good`. The log says "the EtherNet/IP connection broke (…); reconnected". This happens at
  most once every 5 seconds; a connection that breaks more often is lost and the connector
  reconnects with its `reconnect` back-off.
- PCCC has no subscriptions. Routes from a `pccc` source poll it at their `poll_interval_ms`.

## The `pccc-to-opcua` bridge

This bridge declares a list of data file addresses and turns each one into an OPC UA variable.
It is a module of its own, like every connector and bridge. Every `poll_interval_ms` it reads all
points with one connector read, which the connector batches. Points can have an optional linear
`scale`/`offset`, and points with `writable: true` are written back to the processor.

<!-- example: pccc-to-opcua -->
```json
{
  "id": "mixer1-points",
  "type": "pccc-to-opcua",
  "source": {
    "connector": "mixer1",
    "poll_interval_ms": 500,
    "points": [
      {"name": "Tank/Level", "address": "N7:0", "scale": 0.1, "unit": "%"},
      {"name": "Tank/Setpoint", "address": "F8:0", "unit": "%", "writable": true},
      {"name": "Agitator/Run", "address": "B3:0/0", "writable": true},
      {"name": "Agitator/Hours", "address": "L9:0"},
      {"name": "Mix/Time", "address": "T4:0.ACC", "scale": 0.01, "unit": "s"},
      {"name": "Mix/Preset", "address": "T4:0.PRE", "writable": true},
      {"name": "Mix/Done", "address": "T4:0/DN"},
      {"name": "Batches", "address": "C5:0.ACC"},
      {"name": "Recipe", "address": "ST10:0", "writable": true}
    ]
  },
  "target": {"root": "PCCC"},
  "options": {"deadband": {"absolute": 0.1}}
}
```

Points can have rates of their own: see [Poll rates](bridges.md#poll-rates).

- **Datatype** defaults to the file type (`N7:0` → `int16`, `F8:0` → `float`, `L9:0` → `int32`,
  `ST10:0` → `string`, a bit → `bool`), and to `double` for scaled points.
- **Writes.** A write to a scaled point is transformed back and rounded for integer types. After
  a write the bridge reads its points again, so the new value shows at once. Inputs, the status
  file, timer, counter and control status bits and the bits of an `L` cannot be writable.
- **Quality** follows the connector: `Uncertain` outside run mode and with a major fault,
  `UncertainLastUsableValue` while reconnecting, `Bad` for an address the processor refuses.

An [edge](edge-fleet.md) can run next to an SLC 500 or MicroLogix: give its connector kind
`pccc`, and its points are published with this bridge.

## Robustness

The connector checks every length it reads from the network:

- an encapsulation header that says more than 4096 bytes, a reply with another command, session
  or status, a common packet format whose item counts, types or lengths do not fit the packet, or
  a reply for another connection ends the connection with a message;
- a PCCC reply must echo the requestor ID and carry the request's TNS, and a read must return as
  many bytes as requested, or the values are `bad`.

The codec is fuzzed (`ci/fuzz.sh pccc`). The chaos run (`ci/chaos.sh`) puts misbehaving
processors in front of a connected and an unconnected connector and the bridge, under the
sanitizers:

- a proxy in front of the PCCC emulator that corrupts its answers: lengths that lie, other
  commands, sessions and statuses, foreign sender contexts, sequence counts and TNS, item counts
  and lengths that lie, CIP and PCCC errors, data of the wrong length, truncated, split and
  duplicated packets, stalls and resets. At the same time the processor goes to program mode,
  faults, hangs, closes its connections and restarts;
- a processor that answers garbage.

## Testing without a controller

`server/connectors/pccc/tests/pccc_emulator.py` emulates a MicroLogix 1400 with the Python standard
library only:

- EtherNet/IP sessions, Forward Open and Close, connected and unconnected messages, and the
  identity object;
- Execute PCCC with protected typed logical reads, writes and masked writes on the files O0, I1,
  S2, B3, T4, C5, R6, N7, F8, L9, ST10, A11 and N12 (300 elements);
- the status word S:1 (mode and major fault), and closing every connection on request.

Its framing was checked against the source code of an independent client, the Python `pycomm3`
package.

The end-to-end scenario `test_pccc` in `server/tests/test_e2e.c` covers:

- a connected and an unconnected connector, routes in both directions and the bridge with OPC UA
  writes;
- batching, the one-by-one fallback, bits, masked writes, longs, floats, strings, timers,
  counters, controls, status and I/O, element numbers above 254;
- program mode, a major fault, a connection the processor closes (reconnected without a gap) and
  a processor that hangs.

To try the connector by hand:

```bash
python3 server/connectors/pccc/tests/pccc_emulator.py 44818 /tmp/pccc
# switch the processor to program mode and back
echo program > /tmp/pccc/mode; rm /tmp/pccc/mode
```
