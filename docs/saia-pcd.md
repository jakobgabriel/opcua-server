# Saia PCD

The gateway talks to Saia PCD controllers (Saia-Burgess Controls, now part of Honeywell) over
**Ether-S-Bus**, their native protocol on UDP. The `saia` connector kind and the `saia-to-opcua` bridge do this.
The gateway has its own implementation in C. It needs no Saia software or library, so it runs on Linux, in a
container or in Kubernetes.

| | |
|---|---|
| Protocol | Ether-S-Bus over UDP, port 5050 |
| Controllers | PCD1, PCD2, PCD3 and PCD7 with Ethernet, and stations on a serial S-Bus behind one that is a gateway |
| Addressing | media: `R100`, `R100:ffp`, `F5`, `I31`, `O2`, `T3`, `C1400`, `DB10.5` |
| Values | polled; neighbouring elements are read with one request |
| Types | bool, 32-bit integers, float (the PCD's own format and IEEE) |

:::caution Not yet tested on a real PLC

The connector is tested against an emulator only. Telegrams, commands and error codes were checked against
Wireshark's S-Bus dissector and two independent clients, and captured telegrams from one of them are unit
tests. Try your addresses with a [read](#addresses) before you rely on them.

:::

## Setting up the PLC

In PG5, open the hardware settings (Device Configurator) of the CPU:

- give it an IP address, and an **S-Bus station number** (0 to 254);
- leave Ether-S-Bus on. The protocol has no connection to set up.

Keep UDP port 5050 open between the gateway and the PCD.

**Stations behind a gateway.** A PCD can pass Ether-S-Bus telegrams on to PCDs on its serial S-Bus. Make one
connector for each of them, all with the `host` of the gateway PCD and each with the `station` of its own.

Ether-S-Bus as the connector uses it has no password. Everyone who can reach the port can read and write the
PLC, so keep it in the machine's or building's network and let only the gateway in. What the gateway itself may
write is set with a [write policy](plc-writes.md).

## The `saia` connector

```json
{"id": "hvac1", "kind": "saia", "config": {"host": "192.168.12.10"}}
```

| Key | Default | Meaning |
|---|---|---|
| `host` | — | The PCD, or the PCD that is the gateway to it (required). |
| `port` | 5050 | Its Ether-S-Bus UDP port. |
| `station` | asked | The S-Bus station number, 0 to 254. Without it the connector asks the PCD at `host`. |
| `timeout_ms` | 1000 | How long to wait for a reply. |
| `retries` | 1 | How often a read without an answer is sent again. Writes are sent once. |
| `reconnect_after_timeouts` | 3 | Reconnect after this many timeouts in a row; 0 never. |
| `status_interval_ms` | 5000 | How often the CPU's status is read; 0 never. |
| `poll_interval_ms` | 1000 | Poll interval of routes and bridges from this connector that set none. |
| `quarantine_s` | 60 | How long an address the PLC refuses is left out of the polls; doubles up to an hour. 0: never. See [Addresses a device refuses](connectors.md#addresses-a-device-refuses). |
| `max_registers` | 32 | Registers, timers, counters or data block elements per request, at most 32. |
| `max_gap` | 8 | Unused elements a read may span to join two addresses. |
| `max_queue` | 0 | Writes held while reconnecting; with 0 they fail with 503. |

### Addresses

`<medium><number>[:<type>]`, or `DB<block>.<element>[:<type>]`

| Medium | Name | Types | Default |
|---|---|---|---|
| `R` | registers | `int32`, `uint32`, `float32`, `ffp` | `int32` |
| `F` | flags | `bool` | `bool` |
| `O` | outputs | `bool` | `bool` |
| `I` | inputs, read-only | `bool` | `bool` |
| `T`, `C` | timers and counters (the current value) | `uint32`, `int32` | `uint32` |
| `DB` | elements of data blocks, read-only | `int32`, `uint32`, `float32`, `ffp` | `int32` |

Numbers are decimal. How many of each medium there are depends on the PCD and on its program; the PLC refuses
the others.

- **Floating point.** The PCD's own format is `ffp`, Motorola's fast floating point. What `FADD` and the other
  floating point instructions of the PCD work with is `ffp`. Use `float32` only for registers that the program
  holds in IEEE format. When a value of about 20 °C reads as a very large integer, its register is one of the two.
  `ffp` holds up to 9.22e18; a larger value is refused, one smaller than 2.7e-20 is written as 0.
- **Fixed point.** Many programs keep 21.5 °C as 215 in a register. Read it as `R110` and give the bridge point
  `"scale": 0.1`.
- **Data blocks** are read-only here: the command that writes them could not be checked against a second source.
  Copy values to write to registers.

```bash
curl -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
  http://localhost:8080/connectors/hvac1/read \
  -d '{"addresses": ["R100:ffp", "R110", "F200", "I4", "O12", "T10", "C1400", "DB10.0"]}'
```

### How it works

- **Batched reads.** A read of several addresses is grouped by medium and sorted. Elements up to `max_gap` apart
  are read with one request: up to 32 registers, timers, counters or data block elements, or 128 flags, inputs or
  outputs. When the PLC refuses a request for several addresses, they are read one by one, so only the address it
  refuses is `bad`.
- **Checks.** Every telegram carries its length, a checksum and a sequence number. A reply must have the right
  ones and exactly as many elements as asked for. A reply that comes after its timeout has an old sequence number
  and is dropped, so it cannot be taken for the value of another address.
- **Lost datagrams.** UDP can lose a request or its reply. A read without an answer is sent again, `retries`
  times. A write is not: the PLC may have done it already, and a second one could undo what its program did
  since. A write without an answer fails, and the message says that it may have been done.
- **CPU status.** Every `status_interval_ms` the connector reads the CPU's status. In STOP and HALT it is
  `degraded` and values are `uncertain`. HALT is what a PCD does on an error it has no program block for, so a
  [write policy](plc-writes.md) with `refuse_when: ["fault"]` refuses writes then.
- **Timeouts.** While requests time out the connector is `degraded`. After `reconnect_after_timeouts` in a row it
  reconnects.
- **Station number.** Without `station` the first request goes to station 255, which the PCD at `host` answers
  whatever its number. When it does not tell its number, the connector says so; set `station` then.
- S-Bus has no subscriptions. Routes from a `saia` source poll it at their `poll_interval_ms`.

## The `saia-to-opcua` bridge

This bridge declares a list of PCD addresses and turns each one into an OPC UA variable. It is a module of its
own, like every connector and bridge. Every `poll_interval_ms` it reads its points with one connector read,
which the connector batches. Points can have an optional linear `scale`/`offset`, and points with
`writable: true` are written back to the PLC.

<!-- example: saia-to-opcua -->
```json
{
  "id": "hvac1-points",
  "type": "saia-to-opcua",
  "source": {
    "connector": "hvac1",
    "poll_interval_ms": 1000,
    "rates": {"slow": 10000},
    "points": [
      {"name": "Supply/Temperature", "address": "R100:ffp", "unit": "°C"},
      {"name": "Supply/Setpoint", "address": "R110", "scale": 0.1, "unit": "°C", "writable": true},
      {"name": "Pump/Running", "address": "I4"},
      {"name": "Pump/Start", "address": "F200", "writable": true},
      {"name": "Alarm", "address": "O12"},
      {"name": "Energy", "address": "C1400", "unit": "kWh", "rate": "slow"},
      {"name": "Overrun", "address": "T10"},
      {"name": "Log/First", "address": "DB10.0", "rate": "slow"}
    ]
  },
  "target": {"root": "Saia"},
  "options": {"deadband": {"absolute": 0.1}}
}
```

- **Rates.** Points can have rates of their own: see [Poll rates](bridges.md#poll-rates).
- **Datatype** defaults to the address's type (`R100:ffp` → `float`, `R110` → `int32`, a flag → `bool`), and to
  `double` for scaled points.
- **Writes.** A write to a scaled point is transformed back and rounded for integer types, and the point is
  read back at once. Inputs and data blocks cannot be writable.
- **Quality** follows the connector: `Uncertain` in STOP and HALT, `UncertainLastUsableValue` while reconnecting,
  `Bad` for an address the PLC refuses.

An [edge](edge-fleet.md) can run next to a PCD: give its connector kind `saia`, and its points are published
with this bridge.

## Robustness

Nothing the PLC sends is trusted. A datagram whose length, checksum or sequence number is wrong is dropped, and
one with other data than asked for makes the values `bad`.

The codec is fuzzed (`ci/fuzz.sh saia`). The chaos run (`ci/chaos.sh`) puts misbehaving PLCs in front of the
connector and the bridge, under the sanitizers: a proxy that corrupts, delays and loses the emulator's replies
while it goes to STOP and HALT, hangs and restarts, and a PLC that answers garbage (`ci/chaos/saia_chaos.py`).

## Testing without a controller

`server/connectors/saia/tests/saia_emulator.py` emulates a PCD with the Python standard library only: the media
of the table above over UDP. The end-to-end scenario `test_saia` in `server/tests/test_e2e.c` runs routes, the
bridge, batching, the one-by-one fallback, writes, STOP and HALT, lost and late datagrams, a wrong station
number, a PLC that hangs and one that is switched off against it.

```bash
mkdir -p /tmp/pcd; python3 server/connectors/saia/tests/saia_emulator.py 5050 /tmp/pcd
# STOP and back
echo S > /tmp/pcd/mode; rm /tmp/pcd/mode
```
