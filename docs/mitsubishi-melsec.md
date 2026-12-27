# Mitsubishi MELSEC

The gateway talks to Mitsubishi Electric controllers over the MELSEC communication protocol
(MC protocol, called SLMP on newer CPUs), the protocol Mitsubishi HMIs, SCADA systems and
third-party devices use. The `melsec` connector kind and the `melsec-to-opcua` bridge do
this. The gateway has its own implementation of the MC protocol in C. It needs no Mitsubishi
software or library, so it runs on Linux, in a container or in Kubernetes.

| | |
|---|---|
| Protocol | MC protocol, binary code, 3E or 4E frames, over TCP or UDP |
| Controllers | iQ-R, iQ-F (FX5), Q and L series: the CPU's built-in Ethernet port or an Ethernet module |
| Addressing | devices: `D100`, `D100:float32`, `M10`, `X1F`, `Y20`, `W1A:int32`, `ZR100`, `D10.A`, `TN0`, `TS0` |
| Values | polled; neighbouring devices are read with one request |
| Types | bool, 16/32/64-bit integers, single and double float, BCD, strings |

**When to use it.** iQ-R CPUs can have an OPC UA server module, which you can use with the
`opcua` kind. Most Mitsubishi controllers in the field, such as FX5, Q and L, have none. The MC
protocol needs nothing on the controller except an Ethernet port that is opened for it.

## Setting up the PLC

The MC protocol is off until a port is opened for it. In GX Works3 (iQ-R, iQ-F) open the CPU's
*Module Parameter → Ethernet Port*. In GX Works2 (Q, L) open *PLC Parameter → Built-in Ethernet
Port Setting*, or the Ethernet module's parameters. Then:

- **Communication data code**: binary. The connector does not speak the ASCII code.
- **Open setting / External device configuration**: add an *SLMP* (MC protocol) connection with
  TCP or UDP and a port number, for example 5000. That port goes into the connector's `port`.
- **Enable online change** ("Enable writing at RUN"): needed for writes while the CPU is in
  RUN. Without it, writes fail with end code 0055.

The PLC has no fixed MC protocol port, so `port` is required.

## The `melsec` connector

```json
{"id": "press1", "kind": "melsec", "config": {"host": "192.168.3.39", "port": 5000, "series": "fx5"}}
```

| Key | Default | Meaning |
|---|---|---|
| `host` | — | The CPU or its Ethernet module. |
| `port` | — | The port opened for the MC protocol (required). |
| `transport` | `tcp` | `tcp` or `udp`, as set for that port. |
| `series` | `ql` | `ql` (Q, L), `iqr` (iQ-R) or `fx5` (iQ-F). See below. |
| `frame` | `3e` | `3e` or `4e`. 4E adds a serial number to each request; use it with UDP. |
| `network` | 0 | Network number of the target station; 0 is the connected station. |
| `pc` | 255 | PC number of the target station; 255 is the connected station. |
| `module_io` | 1023 (0x03FF) | Request destination module I/O number: 0x03FF is the own CPU, 0x03E0 to 0x03E3 a CPU of a multiple-CPU system. |
| `module_station` | 0 | Request destination module station number (multidrop only). |
| `byte_order` | `cdab` | Word order of 32- and 64-bit values (see *Types*). |
| `timeout_ms` | 1000 | Connect and reply timeout. |
| `reconnect_after_timeouts` | 3 | Reconnect after this many timeouts in a row; 0 never. |
| `status_interval_ms` | 5000 | How often the CPU's operating status (SD203) is read; 0 never. |
| `poll_interval_ms` | 1000 | Poll interval of routes and bridges from this connector that set none. |
| `quarantine_s` | 60 | How long an address the device refuses is left out of the polls; doubles up to an hour. 0: never. See [Addresses a device refuses](connectors.md#addresses-a-device-refuses). |
| `max_words` | 960 | Words per Batch Read, at most 960. |
| `max_gap` | 0 | Unused words a read may span to join two addresses. |
| `max_queue` | 0 | Writes held while reconnecting; with 0 they fail with 503. |

**Series.** The series decides the request format:

- `ql`: Q and L CPUs. Device numbers have 3 bytes, device codes 1 byte (subcommands 0000/0001).
- `iqr`: iQ-R CPUs. Device numbers have 4 bytes, device codes 2 bytes (subcommands 0002/0003).
  iQ-R CPUs also accept `ql` for devices up to number 16,777,215.
- `fx5`: iQ-F CPUs. Like `ql`, but X and Y are numbered in octal, as GX Works3 shows them on an
  FX5: `X17` is followed by `X20`.

A CPU that does not take the format answers "the command or subcommand is not supported (check
the series setting)".

**Routing.** `network` and `pc` reach a station on a CC-Link IE or MELSECNET network through the
connected station. The defaults (0 and 255) address the connected station itself.

### Addresses

`<device><number>[.<bit>][:<type>[:<order>]]`

| Device | Name | Number | Code |
|---|---|---|---|
| `X`, `Y` | inputs, outputs | hexadecimal (octal on `fx5`) | 0x9C, 0x9D |
| `M`, `L`, `F`, `V`, `S` | internal, latch, annunciator, edge relays, step relays | decimal | 0x90, 0x92, 0x93, 0x94, 0x98 |
| `SM` | special relays | decimal | 0x91 |
| `B`, `SB` | link relays, link special relays | hexadecimal | 0xA0, 0xA1 |
| `DX`, `DY` | direct inputs and outputs | hexadecimal | 0xA2, 0xA3 |
| `D`, `SD` | data registers, special registers | decimal | 0xA8, 0xA9 |
| `W`, `SW` | link registers, link special registers | hexadecimal | 0xB4, 0xB5 |
| `R`, `ZR` | file registers (block, serial) | decimal, hexadecimal | 0xAF, 0xB0 |
| `Z` | index registers | decimal | 0xCC |
| `TN`, `SN`, `CN` | timer, retentive timer and counter current values | decimal | 0xC2, 0xC8, 0xC5 |
| `TS`, `TC`, `SS`, `SC`, `CS`, `CC` | timer, retentive timer and counter contacts and coils | decimal | 0xC1, 0xC0, 0xC7, 0xC6, 0xC4, 0xC3 |

A bit device (`X`, `M`, …) is a `bool` by default. A word device (`D`, `W`, …) is an `int16` by
default, as GX Works shows it.

- **Words of bit devices.** A numeric type on a bit device reads 16 points as one word, the
  first point in bit 0: `M16:uint16` is M16 to M31. Such an address starts at a multiple of 16
  (`M16`, `X20`, `B10`).
- **Bits of word devices.** `D10.A` is bit 10 of D10. The bit is one hexadecimal digit, `.0` to
  `.F`, as in GX Works. These bits are read-only: the MC protocol cannot write a single bit of a
  word, and a read-modify-write could overwrite a change the PLC program makes at the same time.
  Write the whole word instead.
- **Timers and counters.** The current value is `TN0`, `SN0` or `CN0`, a word you can read and
  write. The contacts and coils (`TS0`, `TC0`, …) are `bool` and read-only.

Types: `bool`, `int16`, `uint16`, `int32`, `uint32`, `int64`, `uint64`, `float32` (single
precision), `float64` (double precision), `bcd16`, `bcd32` (4 and 8 BCD digits), `string<n>`
(n bytes, in character order, as `$MOV` stores them). A value that is not valid BCD is `bad`.

**Word order.** On the wire every word is little-endian; the connector handles that itself.
MELSEC stores 32- and 64-bit values with the low word first, the default `cdab`, as for Omron
and many Modbus devices. `abcd` takes the high word first, and `badc` and `dcba` also swap the
bytes of each word. Set the order for the connector with `byte_order`, or for one address as its
third part: `D100:int32:abcd`. Strings ignore the order.

```bash
curl -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
  http://localhost:8080/connectors/press1/read \
  -d '{"addresses": ["D100:float32", "M10", "X1F", "D300:bcd16", "D302:string20", "TN0", "TS0"]}'
```

### How it works

- **Batched reads.** A read of several addresses is grouped by device and sorted. Addresses up to
  `max_gap` words apart are read with one Batch Read (04 01) of at most `max_words` words. Bits
  of bit devices are read in words of 16 points, so `M0`, `M5` and `M40` are one request of 3
  words. Timer and counter contacts and coils are read in bit units, up to 7168 points a
  request. When the PLC refuses a request for several addresses, they are read one by one, so
  only the address the PLC refuses is `bad`, with its end code, e.g. "the request runs past the
  last device number (end code C056)".
- **Writes** use Batch Write (14 01): a bit device's `bool` in bit units, everything else in word
  units.
- **CPU model and status.** At connect the connector reads the CPU model (Read CPU Model Name,
  01 01) and logs it, e.g. "connected to 192.168.3.39:5000 (MC protocol 3E over TCP), CPU
  FX5U-32MR/ES". Every `status_interval_ms` it reads the special register SD203, the CPU's
  operating status. In STOP and PAUSE the connector is `degraded` and values are `uncertain`
  ("the PLC is in STOP"). In RUN and STEP-RUN it is `running`. A CPU that refuses SD203 is
  taken as running.
- **Monitoring timer.** Each request tells the PLC to give up after half of `timeout_ms` (in
  steps of 250 ms), so a PLC that cannot reach a routed station answers with an end code before
  the connector times out.
- **Timeouts.** Each request waits up to `timeout_ms`. While requests time out the connector is
  `degraded`. After `reconnect_after_timeouts` timeouts in a row it reconnects. A 3E frame has
  no request number, so a late answer could be taken for the next request's. To prevent this,
  after a timeout over TCP the connector opens a new connection before the next request. A 4E
  frame carries a serial number, and a late answer to an earlier request is dropped.
- **Closed connections.** Ethernet ports close TCP connections that were idle for a while (the
  *alive check*), and a PLC closes them when it restarts. When a request finds the connection
  closed, the connector opens it again and sends the request once more, without going through
  the connector's reconnect back-off: values stay `good`. The log says "the MC protocol
  connection broke (…); reconnected". This happens at most once every 5 seconds; a connection
  that breaks more often is lost and the connector reconnects with its `reconnect` back-off.
- **UDP.** Before a request, datagrams that arrived late for an earlier request are dropped. With
  4E frames a response is taken only if it carries the request's serial number. Use `frame: 4e`
  with UDP.
- The MC protocol has no subscriptions. Routes from a `melsec` source poll it at their
  `poll_interval_ms`.

## The `melsec-to-opcua` bridge

This bridge declares a list of MELSEC addresses and turns each one into an OPC UA variable. It
is a module of its own, like every connector and bridge. Every `poll_interval_ms` it reads all
points with one connector read, which the connector batches. Points can have an optional linear
`scale`/`offset`, and points with `writable: true` are written back to the PLC.

<!-- example: melsec-to-opcua -->
```json
{
  "id": "press1-points",
  "type": "melsec-to-opcua",
  "source": {
    "connector": "press1",
    "poll_interval_ms": 500,
    "points": [
      {"name": "Zone1/Temp", "address": "D100:float32", "unit": "°C"},
      {"name": "Zone1/Setpoint", "address": "D102", "scale": 0.1, "unit": "°C", "writable": true},
      {"name": "Running", "address": "M10"},
      {"name": "Lamp", "address": "Y20", "writable": true},
      {"name": "Cycles", "address": "D200:uint32"},
      {"name": "Recipe", "address": "D300:string20", "writable": true},
      {"name": "Dwell", "address": "TN5", "scale": 0.1, "unit": "s"},
      {"name": "DwellDone", "address": "TS5"}
    ]
  },
  "target": {"root": "MELSEC"},
  "options": {"deadband": {"absolute": 0.1}}
}
```

Points can have rates of their own: see [Poll rates](bridges.md#poll-rates).

- **Datatype** defaults to the address's type (`D100:float32` → `float`, `D102` → `int16`,
  `bcd16` → `uint16`, a bit → `bool`), and to `double` for scaled points.
- **Writes.** A write to a scaled point is transformed back and rounded for integer types. After
  a write the bridge reads its points again, so the new value shows at once. Timer and counter
  contacts and coils and bits of word devices cannot be writable.
- **Quality** follows the connector: `Uncertain` in STOP and PAUSE, `UncertainLastUsableValue`
  while reconnecting, `Bad` for an address the PLC refuses.

An [edge](edge-fleet.md) can run next to a Mitsubishi PLC: give its connector kind `melsec`,
and its points are published with this bridge.

## Robustness

The connector checks every length it reads from the network:

- a response whose data length is below 2 or above 4098 bytes, or whose subheader is not the
  frame's response (an ASCII answer, a 4E answer to a 3E request), ends the connection with a
  message that names the setting to check;
- a response must carry exactly the number of words or points requested, or the values are
  `bad`.

The codec is fuzzed (`ci/fuzz.sh melsec`). The chaos run (`ci/chaos.sh`) puts misbehaving PLCs
in front of 3E, 4E and UDP connectors and the bridge, under the sanitizers:

- a proxy in front of the MELSEC emulator that corrupts the PLC's answers: lengths that lie,
  other subheaders and ASCII answers, foreign serial numbers, end codes, data of the wrong
  length, truncated, split and duplicated frames, stalls and resets. At the same time the PLC
  goes to STOP and PAUSE, hangs, refuses reads, closes its connections and restarts;
- a PLC that answers garbage over TCP and UDP.

## Testing without a controller

`server/connectors/melsec/tests/melsec_emulator.py` emulates a MELSEC CPU with the Python standard
library only:

- binary 3E and 4E frames over TCP and UDP on one port, in the Q/L or the iQ-R request format
  (`--series`);
- Batch Read and Batch Write in word and bit units for every device in the table above, Read
  CPU Model Name, and the operating status in SD203;
- closing every TCP connection on request, as the alive check closes idle connections.

Its framing and device codes were checked against the source code of an independent MC
protocol client, the Python `pymcprotocol` package.

The end-to-end scenario `test_melsec` in `server/tests/test_e2e.c` covers:

- 3E over TCP, 4E over UDP and an iQ-R, routes in both directions and the bridge with OPC UA
  writes;
- batching, the one-by-one fallback, bits and words of bit devices, bits of words, BCD,
  strings, timers and counters;
- STOP, a connection the PLC closes (reconnected without a gap) and a PLC that hangs.

To try the connector by hand:

```bash
python3 server/connectors/melsec/tests/melsec_emulator.py 5000 /tmp/melsec --series fx5
# switch the CPU to STOP and back
echo 2 > /tmp/melsec/mode; rm /tmp/melsec/mode
```
