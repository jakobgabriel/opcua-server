# Unitronics

The gateway talks to Unitronics Vision and Samba controllers over **PCOM/TCP**, the protocol that Unitronics
publishes for them. The `unitronics` connector kind and the `unitronics-to-opcua` bridge do this. The gateway has
its own implementation in C. It needs no Unitronics software or library, so it runs on Linux, in a container or
in Kubernetes.

| | |
|---|---|
| Protocol | PCOM over TCP, port 20256; ASCII and binary messages |
| Controllers | Vision and Samba with Ethernet. UniStream is not covered |
| Addressing | operands: `MI10`, `MF3`, `MB5`, `I31`, `O2`, `T2`, `C1.preset` |
| Values | polled; neighbouring operands are read with one request |
| Types | bool, 16 and 32-bit integers, float |

:::caution Not yet tested on a real PLC

The connector is tested against an emulator only. Messages and commands were checked against two sources: the
PCOM modules of Wireshark, Scapy and Metasploit, which are by one author, and a Python client. How floats are
written, and how floats, timers and counters are read, is in the Python client only. Unitronics' own description
of the protocol could not be read while this was written. Try your addresses with a [read](#addresses) before you
rely on them, and the first [writes](#writing) while the machine cannot do harm.

:::

## Setting up the PLC

In VisiLogic, the program sets up the Ethernet port. It needs:

- an IP address for the PLC;
- a socket that is a TCP server and speaks PCOM, usually on port 20256.

A socket serves one connection at a time. When VisiLogic or a panel uses the same socket, give the gateway one of
its own. Keep the TCP port open between the gateway and the PLC.

PCOM as the connector uses it has no password. Everyone who can reach the port can read and write the PLC, and
stop it, so keep it in the machine's network and let only the gateway in. What the gateway itself may write is set
with a [write policy](plc-writes.md).

## The `unitronics` connector

```json
{"id": "press4", "kind": "unitronics", "config": {"host": "192.168.1.7"}}
```

| Key | Default | Meaning |
|---|---|---|
| `host` | — | The PLC (required). |
| `port` | 20256 | The TCP port of its PCOM socket. |
| `unit_id` | 0 | The unit id, 0 to 127. 0 is the PLC at `host`; others are reached through it. |
| `timeout_ms` | 1000 | How long to wait for a connection or a reply. |
| `reconnect_after_timeouts` | 3 | Reconnect after this many timeouts in a row; 0 never. |
| `poll_interval_ms` | 1000 | Poll interval of routes and bridges from this connector that set none. |
| `quarantine_s` | 60 | How long an address the PLC refuses is left out of the polls; doubles up to an hour. 0: never. See [Addresses a device refuses](connectors.md#addresses-a-device-refuses). |
| `max_registers` | 120 | 16-bit units per request, at most 120. An MI is one; an ML, DW, MF or timer is two. |
| `max_gap` | 8 | Unused operands a read may span to join two addresses. |
| `max_queue` | 0 | Writes held while reconnecting; with 0 they fail with 503. |

### Addresses

`<operand><number>[.preset][:<type>]`

| Operand | Name | Types | Default |
|---|---|---|---|
| `MB`, `SB` | memory and system bits | `bool` | `bool` |
| `O` | outputs | `bool` | `bool` |
| `I` | inputs, read-only | `bool` | `bool` |
| `MI`, `SI` | memory and system integers | `int16`, `uint16` | `int16` |
| `ML`, `SL` | memory and system longs | `int32`, `uint32` | `int32` |
| `DW`, `SDW` | memory and system double words | `uint32`, `int32` | `uint32` |
| `MF` | memory floats | `float32` | `float32` |
| `SF` | system floats, read-only | `float32` | `float32` |
| `T` | timers, read-only: the current value, `T2.preset` the preset | `uint32`, `int32` | `uint32` |
| `C` | counters, read-only: the current value, `C1.preset` the preset | `uint16`, `int16` | `uint16` |

Numbers are decimal. How many of each operand there are depends on the model.

- **Fixed point.** Many programs keep 21.5 °C as 215 in an MI. Read it as `MI10` and give the bridge point
  `"scale": 0.1`.
- **Timers** are the PLC's own number, which should be in units of 10 ms: compare one with the PLC's display, then
  give the bridge point `"scale": 0.01` for seconds.
- **Data tables** cannot be read. Copy the row you need to MI, ML or MF operands in the program.

```bash
curl -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
  http://localhost:8080/connectors/press4/read \
  -d '{"addresses": ["MI10", "MF3", "MB5", "I31", "O2", "ML0", "T2", "T2.preset"]}'
```

### Writing

`MB`, `SB`, `O`, `MI`, `SI`, `ML`, `SL`, `DW`, `SDW` and `MF` can be written. System operands (`SB`, `SI`, `SL`,
`SDW`) change how the PLC itself works, so leave them out of what clients may write (`allow` in the
[write policy](plc-writes.md)). An output keeps a written value only as long as the program does not set it.

### How it works

- **Batched reads.** A read of several addresses is grouped by operand and sorted. Operands up to `max_gap` apart
  are read with one request of up to `max_registers` 16-bit units, or 255 bits. That keeps every message below the
  500 bytes a PLC is known to take.
- **Two kinds of messages.** Bits and integers are read and everything is written with ASCII messages. Floats,
  timers and counters are read with the binary command 77.
- **Checks.** Every message carries an id, its length, a checksum and the unit id. A reply must have the right ones
  and exactly as many values as asked for. A reply that comes after its timeout has an old id and is dropped, so it
  cannot be taken for the value of another address.
- **Operands the PLC does not have.** How a PLC answers these is not known for sure. The connector takes both ways:
  when a reply has no values, or when a request gets no reply but the PLC still identifies itself right after, the
  addresses of the batch are read one by one. Only the ones the PLC does not serve are `bad`, and they are left out
  of the polls (`quarantine_s`). Each address without a reply costs a timeout to find, so at most five are looked
  for in one read.
- **Writes** are sent once. One without a reply fails, and the message says that it may have been done.
- **Timeouts.** While requests time out the connector is `degraded`. After `reconnect_after_timeouts` in a row it
  reconnects. A connection the PLC closed while it was idle is opened again at once.
- **Run and stop.** None of the references tells how to ask whether the PLC runs, so the connector does not know:
  a stopped PLC still answers, and its values stay `good`. Let the program count an MI up and watch that. A write
  policy has no `refuse_when` here.
- PCOM has no subscriptions. Routes from a `unitronics` source poll it at their `poll_interval_ms`.

**Several PLCs behind one.** With `unit_id` a request goes to the PLC with that number, through the one at `host`.
The number is sent as two hexadecimal digits. One of the references sends decimal digits instead, which is the same
up to 9; check numbers above that on your network.

## The `unitronics-to-opcua` bridge

This bridge declares a list of addresses and turns each one into an OPC UA variable. It is a module of its own,
like every connector and bridge. Every `poll_interval_ms` it reads its points with one connector read, which the
connector batches. Points can have an optional linear `scale`/`offset`, and points with `writable: true` are
written back to the PLC.

<!-- example: unitronics-to-opcua -->
```json
{
  "id": "press4-points",
  "type": "unitronics-to-opcua",
  "source": {
    "connector": "press4",
    "poll_interval_ms": 1000,
    "rates": {"slow": 10000},
    "points": [
      {"name": "Oil/Temperature", "address": "MF3", "unit": "°C"},
      {"name": "Oil/Setpoint", "address": "MI10", "scale": 0.1, "unit": "°C", "writable": true},
      {"name": "Pump/Running", "address": "I31"},
      {"name": "Pump/Start", "address": "MB5", "writable": true},
      {"name": "Alarm", "address": "O2"},
      {"name": "Parts", "address": "ML0", "rate": "slow"},
      {"name": "Cycle/Elapsed", "address": "T2", "scale": 0.01, "unit": "s"},
      {"name": "Cycle/Limit", "address": "T2.preset", "scale": 0.01, "unit": "s", "rate": "slow"}
    ]
  },
  "target": {"root": "Unitronics"},
  "options": {"deadband": {"absolute": 0.1}}
}
```

- **Rates.** Points can have rates of their own: see [Poll rates](bridges.md#poll-rates).
- **Datatype** defaults to the address's type (`MF3` → `float`, `MI10` → `int16`, a bit → `bool`), and to
  `double` for scaled points.
- **Writes.** A write to a scaled point is transformed back and rounded for integer types, and the point is
  read back at once. Inputs, timers, counters and system floats cannot be writable.
- **Quality** follows the connector: `UncertainLastUsableValue` while reconnecting, `Bad` for an address the PLC
  does not serve.

An [edge](edge-fleet.md) can run next to a Unitronics PLC: give its connector kind `unitronics`, and its points are
published with this bridge.

## Robustness

Nothing the PLC sends is trusted. A reply with a wrong checksum, unit or command, or with other data than asked for,
makes the values `bad`. Bytes that are no PCOM message end the connection, because the start of the next message
cannot be told then.

The codec is fuzzed (`ci/fuzz.sh unitronics`). The chaos run (`ci/chaos.sh`) puts misbehaving PLCs in front of the
connector and the bridge, under the sanitizers: a proxy that corrupts, delays and cuts the emulator's replies
while it leaves requests unanswered, hangs and restarts, and a PLC that answers garbage
(`ci/chaos/unitronics_chaos.py`).

## Testing without a controller

`server/connectors/unitronics/tests/unitronics_emulator.py` emulates a PLC with the Python standard library only:
the operands of the table above over TCP. The end-to-end scenario `test_unitronics` in `server/tests/test_e2e.c`
runs routes, the bridge, batching, the one-by-one fallback, writes, late replies, a wrong unit id, dropped
connections, a PLC that hangs and one that is switched off against it.

```bash
mkdir -p /tmp/unitronics; python3 server/connectors/unitronics/tests/unitronics_emulator.py 20256 /tmp/unitronics
# set MI10 and MF3
echo "MI10 215
MF3 21.5" > /tmp/unitronics/poke
```
