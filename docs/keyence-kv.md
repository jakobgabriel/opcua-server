# Keyence KV

The gateway talks to Keyence KV controllers over **Host Link**, which Keyence calls *upper link*:
the text protocol PCs and HMIs use on the PLC's Ethernet port. The `keyence` connector kind and the
`keyence-to-opcua` bridge do this. The gateway has its own implementation in C. It needs no Keyence
software or library, so it runs on Linux, in a container or in Kubernetes.

| | |
|---|---|
| Protocol | Host Link (upper link), text, over TCP or UDP, port 8501 |
| Controllers | KV-8000, KV-7000 series, KV-5000/5500, KV-3000, KV-NANO and KV-X500 series, through the CPU's Ethernet port or an Ethernet unit |
| Addressing | devices: `DM100`, `DM100:float32`, `MR1015`, `R115`, `W1F:int32`, `DM10.A`, `TC0`, `T0` |
| Values | polled; neighbouring devices are read with one command |
| Types | bool, 16/32/64-bit integers, single and double float, BCD, strings |

:::caution Not yet tested on a real PLC

The connector is tested against an emulator only. Commands, limits, device notation and error
codes were checked against the source code of an independent Host Link client, the Python
`plc-comm-kv-hostlink` package. Try your addresses with a [read](#addresses) before you rely on them.
Strings need a look in particular: which byte of a word holds the first character is an assumption.

:::

## Setting up the PLC

In KV STUDIO open the *Unit Editor* and select the CPU's Ethernet port or the Ethernet unit:

- set its IP address;
- check that the upper link (host link) port is on and which number it has. The usual one is 8501.

Host Link has no password. Everyone who can reach the port can read and write the PLC, so keep it in
the machine's network and let only the gateway in. What the gateway itself may write is set with a
[write policy](plc-writes.md).

## The `keyence` connector

```json
{"id": "cell1", "kind": "keyence", "config": {"host": "192.168.0.10"}}
```

| Key | Default | Meaning |
|---|---|---|
| `host` | — | The CPU or its Ethernet unit (required). |
| `port` | 8501 | The upper link port. |
| `transport` | `tcp` | `tcp` or `udp`. |
| `byte_order` | `cdab` | Word order of 32- and 64-bit values (see *Types*). |
| `timeout_ms` | 1000 | Connect and reply timeout. |
| `reconnect_after_timeouts` | 3 | Reconnect after this many timeouts in a row; 0 never. |
| `status_interval_ms` | 5000 | How often the operating mode and the error number are read; 0 never. |
| `poll_interval_ms` | 1000 | Poll interval of routes and bridges from this connector that set none. |
| `quarantine_s` | 60 | How long an address the device refuses is left out of the polls; doubles up to an hour. 0: never. See [Addresses a device refuses](connectors.md#addresses-a-device-refuses). |
| `max_words` | 1000 | Words per read command, at most 1000. |
| `max_gap` | 0 | Unused words a read may span to join two addresses. |
| `max_queue` | 0 | Writes held while reconnecting; with 0 they fail with 503. |

### Addresses

`<device><number>[.<bit>][:<type>[:<order>]]`

| Device | Name | Number | Default type |
|---|---|---|---|
| `R`, `MR`, `LR`, `CR` | input/output, internal, latch and control relays | channel and two digits 00 to 15: `MR1015` is relay 15 of channel 10 | `bool` |
| `B`, `VB` | link relays, work relays | hexadecimal | `bool` |
| `DM`, `EM`, `FM`, `ZF` | data memory, extended data memory, file registers | decimal | `uint16` |
| `W` | link registers | hexadecimal | `uint16` |
| `TM`, `CM`, `VM` | temporary, control and work memory | decimal | `uint16` |
| `T`, `C` | contacts of timers and counters, read-only | decimal | `bool` |
| `TC`, `CC` | current values of timers and counters | decimal | `uint32` |
| `TS`, `CS` | presets of timers and counters | decimal | `uint32` |
| `Z` | index registers, from `Z1` | decimal | `uint32` |
| `AT` | digital trimmers, read-only | decimal | `uint32` |
| `X`, `Y` | other names of `R` | channel and one hexadecimal digit: `X1F` is `R115` | `bool` |
| `M`, `L` | other names of `MR`, `LR` | decimal: `M175` is `MR1015` | `bool` |
| `D`, `E`, `F` | other names of `DM`, `EM`, `FM` | decimal | `uint16` |

Which devices and numbers exist depends on the model; the PLC answers E0 for the others.

- **Words of relays.** A numeric type on a relay device reads 16 relays as one word, the first in
  bit 0: `MR100:uint16` is MR100 to MR115. Such an address starts at the first relay of a channel
  (`MR100`, `X10`) or a multiple of 16 (`B10`, `M16`).
- **Bits of words.** `DM10.A` is bit 10 of DM10, one hexadecimal digit. These bits are read-only: Host
  Link cannot write a single bit of a word, and writing the whole word back could undo a change the
  PLC program makes at the same time.
- **KV STUDIO's formats** `.U`, `.S`, `.D`, `.L` and `.H` are types here: `:uint16`, `:int16`,
  `:uint32`, `:int32`. Mind that `DM100.D` is *bit 13* of DM100.
- The high-speed counters `CTH` and `CTC` are not supported.

Types: `bool`, `int16`, `uint16`, `int32`, `uint32`, `int64`, `uint64`, `float32`, `float64`, `bcd16`,
`bcd32` (4 and 8 BCD digits), `string<n>` (n bytes). `TC`, `CC`, `TS`, `CS`, `Z` and `AT` hold 32 bits
in one number, so they are `uint32` or `int32` only.

**Word order.** 32- and 64-bit values have the low word first, the default `cdab`. `abcd` takes the
high word first; `badc` and `dcba` also swap the bytes of each word. Set it for the connector with
`byte_order`, or for one address: `DM100:int32:abcd`. A string has its first character in the high byte
of the first word. If every two characters come out swapped, add an order that swaps the bytes:
`DM300:string20:dcba`.

```bash
curl -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
  http://localhost:8080/connectors/cell1/read \
  -d '{"addresses": ["DM100:float32", "MR1015", "X1F", "DM300:bcd16", "DM302:string20", "TC0", "T0"]}'
```

### How it works

- **Batched reads.** A read of several addresses is grouped by device and sorted. Addresses up to
  `max_gap` words apart are read with one `RDS` command: up to 1000 words, 512 of `TM`, 120 timers or
  counters, 12 of `Z`, 8 of `AT`. Relays are read in words of 16, so `MR0`, `MR5` and `MR215` are one
  command for 3 words. When the PLC refuses a command for several addresses, they are read one by one,
  so only the address it refuses is `bad`, with the reason ("the PLC does not have this device number
  (E0)").
- **Writes** use `WR` for relays and 32-bit devices and `WRS` for words. All words of a value go in one
  command.
- **Model, mode and errors.** At connect the connector asks for the model and logs it. Every
  `status_interval_ms` it asks for the operating mode and the error number. In PROGRAM the connector is
  `degraded` and values are `uncertain`. When the PLC reports an error the connector is `degraded` with
  its number, and values stay `good`: the number does not tell a low battery from something serious.
- **Late replies.** A Host Link reply does not say which command it answers. After a timeout or an
  unexpected reply the connector therefore sends the next command on a new socket, so that a late reply
  cannot be taken for the value of another address. This holds for TCP and UDP.
- **Timeouts.** While commands time out the connector is `degraded`. After `reconnect_after_timeouts`
  in a row it reconnects.
- **Closed connections.** When a command finds the TCP connection closed, the connector opens it again
  and sends the command once more; values stay `good`. This happens at most once every 5 seconds;
  a connection that breaks more often is lost and opened with the `reconnect` back-off.
- Host Link has no subscriptions. Routes from a `keyence` source poll it at their `poll_interval_ms`.

## The `keyence-to-opcua` bridge

This bridge declares a list of KV addresses and turns each one into an OPC UA variable. It is a module
of its own, like every connector and bridge. Every `poll_interval_ms` it reads its points with one
connector read, which the connector batches. Points can have an optional linear `scale`/`offset`, and
points with `writable: true` are written back to the PLC.

<!-- example: keyence-to-opcua -->
```json
{
  "id": "cell1-points",
  "type": "keyence-to-opcua",
  "source": {
    "connector": "cell1",
    "poll_interval_ms": 1000,
    "rates": {"fast": 100},
    "points": [
      {"name": "Axis/Position", "address": "DM100:float32", "unit": "mm", "rate": "fast"},
      {"name": "Zone1/Setpoint", "address": "DM110:int16", "scale": 0.1, "unit": "°C", "writable": true},
      {"name": "Running", "address": "MR1015"},
      {"name": "Lamp", "address": "R500", "writable": true},
      {"name": "Cycles", "address": "DM200:uint32"},
      {"name": "Recipe", "address": "DM300:string20", "writable": true},
      {"name": "Dwell", "address": "TC5"},
      {"name": "DwellDone", "address": "T5"}
    ]
  },
  "target": {"root": "Keyence"},
  "options": {"deadband": {"absolute": 0.1}}
}
```

- **Rates.** Points can have rates of their own: see [Poll rates](bridges.md#poll-rates).
- **Datatype** defaults to the address's type (`DM100:float32` → `float`, `DM110` → `uint16`, a relay →
  `bool`), and to `double` for scaled points.
- **Writes.** A write to a scaled point is transformed back and rounded for integer types, and the
  point is read back at once. Contacts, trimmers and bits of words cannot be writable.
- **Quality** follows the connector: `Uncertain` in PROGRAM, `UncertainLastUsableValue` while
  reconnecting, `Bad` for an address the PLC refuses.

An [edge](edge-fleet.md) can run next to a KV: give its connector kind `keyence`, and its points are
published with this bridge.

## Robustness

Nothing the PLC sends is trusted:

- a reply must be one line of printable text of at most 8 KB, or the connection ends;
- a read must bring exactly as many numbers as asked for, each unsigned and in the range of a word or
  32 bits, or its values are `bad`.

The codec is fuzzed (`ci/fuzz.sh keyence`). The chaos run (`ci/chaos.sh`) puts misbehaving PLCs in front
of TCP and UDP connectors and the bridge, under the sanitizers: a proxy that corrupts the emulator's
replies while it goes to PROGRAM, reports errors, answers late, hangs and restarts, and a PLC that
answers garbage (`ci/chaos/keyence_chaos.py`).

## Testing without a controller

`server/connectors/keyence/tests/keyence_emulator.py` emulates a KV with the Python standard library only: every
device of the table above, `RD`, `RDS`, `WR`, `WRS`, `?K`, `?M` and `?E` over TCP and UDP on one port. The
end-to-end scenario `test_keyence` in `server/tests/test_e2e.c` runs routes, the bridge, batching, the
one-by-one fallback, writes, PROGRAM, PLC errors, closed connections, late replies and a PLC that hangs
against it.

```bash
mkdir -p /tmp/kv; python3 server/connectors/keyence/tests/keyence_emulator.py 8501 /tmp/kv
# PROGRAM and back
echo 0 > /tmp/kv/mode; rm /tmp/kv/mode
```
