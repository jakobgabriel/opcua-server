# Panasonic FP

The gateway talks to Panasonic FP controllers over **MEWTOCOL-COM**, the open text protocol of their
computer link. The `panasonic` connector kind and the `panasonic-to-opcua` bridge do this. The gateway
has its own implementation in C. It needs no Panasonic software or library, so it runs on Linux, in a
container or in Kubernetes.

| | |
|---|---|
| Protocol | MEWTOCOL-COM over TCP or UDP |
| Controllers | FP7, FP0H, FP-XH and others with an Ethernet port or unit; FP0R, FP-X, FP-Sigma, FP2 and older ones through an Ethernet unit or a serial device server |
| Addressing | devices: `DT100`, `DT100:float32`, `R10A`, `X1F`, `WR10`, `DT10.A`, `EV5`, `T5` |
| Values | polled; neighbouring words are read with one command |
| Types | bool, 16/32/64-bit integers, single and double float, BCD, strings |

:::caution Not yet tested on a real PLC

The connector is tested against an emulator only. Commands, frame lengths, byte order and error codes
were checked against the source code of independent MEWTOCOL-COM clients for Node.js. Try your addresses
with a [read](#addresses) before you rely on them.

:::

## Setting up the PLC

In FPWIN Pro or FPWIN GR, give the Ethernet port an address and set up a connection:

- operation mode or communication mode: **MEWTOCOL-COM** (not MEWTOCOL7);
- open method: server connection, unspecified partner;
- protocol: TCP/IP, and a port. 9094 is the usual one, and the connector's default.

The PLC serves one client per connection. If FPWIN or a panel uses the same one, set up another for the
gateway.

**Serial controllers** are reached through a serial device server (RS-232C or RS-485 to Ethernet) in raw
TCP mode, with the PLC's COM port set to computer link. Several controllers on one RS-485 line have
different station numbers. Give each its own `station`; the device server then has to accept several
clients and keep their commands apart.

MEWTOCOL-COM as the connector uses it has no password. Everyone who can reach the port can read and write
the PLC, so keep it in the machine's network and let only the gateway in. What the gateway itself may write
is set with a [write policy](plc-writes.md).

## The `panasonic` connector

```json
{"id": "feeder1", "kind": "panasonic", "config": {"host": "192.168.1.5"}}
```

| Key | Default | Meaning |
|---|---|---|
| `host` | — | The PLC, its Ethernet unit or a serial device server (required). |
| `port` | 9094 | The port of the MEWTOCOL-COM connection. |
| `transport` | `tcp` | `tcp` or `udp`. |
| `station` | 1 | The PLC's station number, 1 to 99; 0 addresses whoever is connected (`EE`). |
| `frame` | `auto` | `standard` (up to 118 characters), `expansion` (up to 2048), or `auto`. |
| `byte_order` | `cdab` | Word order of 32- and 64-bit values (see *Types*). |
| `timeout_ms` | 1000 | Connect and reply timeout. |
| `reconnect_after_timeouts` | 3 | Reconnect after this many timeouts in a row; 0 never. |
| `status_interval_ms` | 5000 | How often the operating mode and the self-diagnostic error are read; 0 never. |
| `poll_interval_ms` | 1000 | Poll interval of routes and bridges from this connector that set none. |
| `quarantine_s` | 60 | How long an address the device refuses is left out of the polls; doubles up to an hour. 0: never. See [Addresses a device refuses](connectors.md#addresses-a-device-refuses). |
| `max_words` | 509 | Words per read command, at most 509. |
| `max_gap` | 0 | Unused words a read may span to join two addresses. |
| `max_queue` | 0 | Writes held while reconnecting; with 0 they fail with 503. |

### Addresses

`<device><number>[.<bit>][:<type>[:<order>]]`

| Device | Name | Number | Type |
|---|---|---|---|
| `X`, `Y`, `R`, `L` | external inputs (read-only), external outputs, internal relays, link relays | word and one hexadecimal digit: `R10A` is relay A of word 10 | `bool` |
| `WX`, `WY`, `WR`, `WL` | the same as words of 16 relays: `WR10` is R100 to R10F | decimal | words |
| `DT`, `LD`, `FL` | data, link and file registers | decimal | words |
| `T`, `C` | contacts of timers and counters, read-only | decimal | `bool` |
| `EV`, `SV` | elapsed value and preset of a timer or counter | decimal | `uint16` or `int16` |

Which devices and numbers exist depends on the model; the PLC answers error 61 for the others.

- **Bits of registers.** `DT10.A` is bit 10 of DT10, one hexadecimal digit. These bits are read-only:
  there is no command for a single bit of a register, and writing the whole word back could undo a
  change the PLC program makes at the same time.
- **`LD` and `L`.** `LD5` is link register 5. `L5` is a link relay.
- Relays can be addressed up to word 999, so `R999F` is the last.
- `EV` and `SV` are 16 bits wide here. The FP7 has 32-bit timers; copy such a value to a `DT` pair in the
  PLC program.

Types of words: `int16`, `uint16` (the default), `int32`, `uint32`, `int64`, `uint64`, `float32` (REAL),
`float64`, `bcd16`, `bcd32` (4 and 8 BCD digits), `string<n>` (n bytes).

**Word order.** 32- and 64-bit values have the low word first, the default `cdab`. `abcd` takes the high
word first; `badc` and `dcba` also swap the bytes of each word. Set it for the connector with `byte_order`,
or for one address: `DT100:int32:abcd`. A string has its first character in the low byte of the first word;
with `badc` or `dcba` it is in the high byte. `string<n>` is the characters only. A STRING variable of
FPWIN Pro begins with words for its length, so its address is that of its first characters, not of the
variable.

```bash
curl -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
  http://localhost:8080/connectors/feeder1/read \
  -d '{"addresses": ["DT100:float32", "R10A", "X1F", "WR10", "DT300:bcd16", "DT302:string20", "EV5", "T5"]}'
```

### How it works

- **Batched reads.** A read of several addresses is grouped by device and sorted. Words up to `max_gap`
  apart are read with one command: up to 27 words in a standard frame, 509 in an expansion frame. Relays are
  read as words, so `R0`, `R5` and `R21` are one command for 3 words. Contacts of timers and counters are read
  eight at a time. When the PLC refuses a command for several addresses, they are read one by one, so only the
  address it refuses is `bad`, with the reason ("the PLC does not have this device number (error 61)").
- **Frames.** With `frame: "auto"` the connector tries an expansion frame at each connect. A PLC that does
  not answer it gets standard frames; that costs one `timeout_ms` per connect, so set `standard` for a PLC
  you know to be old. A value longer than a frame holds (a string of more than 48 characters to write, 54 to
  read) needs expansion frames.
- **Writes** use `WCS` for a relay and one command for all words of a value.
- **Checks.** Every command carries a checksum. A reply must have the right checksum, station and command, or
  its values are `bad`.
- **Mode and errors.** Every `status_interval_ms` the connector reads the PLC's status. In PROG it is
  `degraded` and values are `uncertain`. When the PLC reports a self-diagnostic error the connector is
  `degraded` with its number, and values stay `good`: the number does not say how serious it is.
- **Late replies.** A reply names the command but not the address. After a timeout or an unexpected reply the
  connector therefore sends the next command on a new socket, so that a late reply cannot be taken for the
  value of another address. This holds for TCP and UDP.
- **Timeouts.** While commands time out the connector is `degraded`. After `reconnect_after_timeouts` in a row
  it reconnects.
- **Closed connections.** When a command finds the TCP connection closed, the connector opens it again and
  sends the command once more; values stay `good`. This happens at most once every 5 seconds; a connection
  that breaks more often is lost and opened with the `reconnect` back-off.
- MEWTOCOL-COM has no subscriptions. Routes from a `panasonic` source poll it at their `poll_interval_ms`.

## The `panasonic-to-opcua` bridge

This bridge declares a list of FP addresses and turns each one into an OPC UA variable. It is a module of its
own, like every connector and bridge. Every `poll_interval_ms` it reads its points with one connector read,
which the connector batches. Points can have an optional linear `scale`/`offset`, and points with
`writable: true` are written back to the PLC.

<!-- example: panasonic-to-opcua -->
```json
{
  "id": "feeder1-points",
  "type": "panasonic-to-opcua",
  "source": {
    "connector": "feeder1",
    "poll_interval_ms": 1000,
    "rates": {"fast": 100},
    "points": [
      {"name": "Axis/Position", "address": "DT100:float32", "unit": "mm", "rate": "fast"},
      {"name": "Zone1/Setpoint", "address": "DT110:int16", "scale": 0.1, "unit": "°C", "writable": true},
      {"name": "Running", "address": "R10A"},
      {"name": "Lamp", "address": "Y5", "writable": true},
      {"name": "Cycles", "address": "DT200:uint32"},
      {"name": "Recipe", "address": "DT300:string20", "writable": true},
      {"name": "Dwell", "address": "EV5"},
      {"name": "DwellDone", "address": "T5"}
    ]
  },
  "target": {"root": "Panasonic"},
  "options": {"deadband": {"absolute": 0.1}}
}
```

- **Rates.** Points can have rates of their own: see [Poll rates](bridges.md#poll-rates).
- **Datatype** defaults to the address's type (`DT100:float32` → `float`, `DT110` → `uint16`, a relay →
  `bool`), and to `double` for scaled points.
- **Writes.** A write to a scaled point is transformed back and rounded for integer types, and the point is
  read back at once. Inputs, contacts and bits of registers cannot be writable.
- **Quality** follows the connector: `Uncertain` in PROG, `UncertainLastUsableValue` while reconnecting, `Bad`
  for an address the PLC refuses.

An [edge](edge-fleet.md) can run next to an FP: give its connector kind `panasonic`, and its points are
published with this bridge.

## Robustness

Nothing the PLC sends is trusted. A reply is one line of at most 2 KB, or the connection ends. A read must
bring exactly as many hexadecimal words or contacts as asked for, or its values are `bad`.

The codec is fuzzed (`ci/fuzz.sh panasonic`). The chaos run (`ci/chaos.sh`) puts misbehaving PLCs in front of
TCP and UDP connectors and the bridge, under the sanitizers: a proxy that corrupts the emulator's replies
while it goes to PROG, reports errors, answers late, hangs and restarts, and a PLC that answers garbage
(`ci/chaos/panasonic_chaos.py`).

## Testing without a controller

`server/connectors/panasonic/tests/panasonic_emulator.py` emulates an FP with the Python standard library only: the
devices of the table above, in standard and expansion frames, over TCP and UDP on one port. The end-to-end
scenario `test_panasonic` in `server/tests/test_e2e.c` runs routes, the bridge, batching, the one-by-one
fallback, writes, PROG, PLC errors, closed connections, late replies, a PLC that hangs and one without
expansion frames against it.

```bash
mkdir -p /tmp/fp; python3 server/connectors/panasonic/tests/panasonic_emulator.py 9094 /tmp/fp
# PROG and back
echo 0 > /tmp/fp/mode; rm /tmp/fp/mode
```
