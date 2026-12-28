# Connectors

A **connector** links the hub to one external system: another OPC UA server,
an MQTT broker, a Sparkplug B network, a WebSocket endpoint, an HTTP API, a
PLC or another device. Every
connector kind implements the same contract, so the REST API, routes, bridges
and the tag registry work with any of them the same way. Built-in kinds:
`opcua`, `mqtt`, `sparkplug`, `websocket`, `rest`, `modbus`, `s7`, `s7plus`, `ads`, `fins`, `melsec`,
`keyence`, `panasonic`, `saia`, `unitronics`, `cip`, `pccc` and `bacnet` (all in C, in the server
binary). See [protocols.md](protocols.md) for what each one carries in which
direction.

## Instances

```json
{
  "id": "broker1",
  "kind": "mqtt",
  "enabled": true,
  "description": "Plant UNS broker",
  "config": {"broker_url": "mqtt://broker:1883", "password": "…"}
}
```

- `id` matches `[a-z0-9][a-z0-9-_]{0,62}` and is unique.
- `config` is validated against the kind's JSON Schema
  (`GET /api/v1/connector-kinds/{kind}`); every violation is reported with its
  JSON pointer, e.g. `/config/broker_url`.
- Fields the schema marks `"x-secret": true` (passwords, tokens) are returned
  as `"***"`. Sending `"***"` back on update keeps the stored secret. Secrets
  are scrubbed from log messages.
- Every kind also accepts `config.reconnect`:
  `{"initial_ms": 1000, "factor": 2, "max_ms": 60000, "jitter": 0.2}`.

## Lifecycle

```
           create/start                    connection lost
 stopped ──────────────► starting ──► running ─────────────► reconnecting
    ▲                       │            │  ▲                    │   │
    │ stop / enabled=false  │ permanent  │  │ partial failure     │   │ backoff,
    └───────────────────────┤ error      ▼  │ cleared             │   │ retry start
                            ▼         degraded                   │   │
                          failed ◄──────────────────────────────-┘   │
                       (no retries)      ◄── back to running ────────┘
```

- **starting → running** when `start()` returns.
- **reconnecting**: `start()` raised a transient error, or the connector
  reported a lost connection. The runtime stops it, waits (exponential backoff
  with jitter) and starts it again. Subscriptions are re-created after every
  successful start, so routes keep working without operator action.
- **failed**: the configuration cannot work (unsupported scheme, untrusted
  certificate). No retries until the config changes.
- **degraded**: running, but with a partial failure the connector reported.
- Changing `config` restarts the connector; routes bound to it stay bound. A change of
  `write_policy` or `writes` only is applied without a restart.

`GET /api/v1/connectors/{id}/status` returns `state`, `since`, `last_error`
and the counters `values_in`, `values_out`, `errors` (reset on hub restart), and `quarantined`: how
many addresses are left out of the polls for now (next section). PLC connectors also have
`writes_coalesced`: writes that a newer one replaced ([Bursts of writes](plc-writes.md#bursts-of-writes)).

## Addresses a device refuses

A PLC answers a batched read that contains one wrong address with an error for the whole batch, and
the connector then has to read that batch address by address. So that a typo or a deleted data block
does not cost these requests in every poll, the address is put in *quarantine*:

- After the device refused it, an address is left out of the polls of routes and bridges for
  `quarantine_s` seconds (default 60). Each time it is refused again, the wait doubles, up to an hour.
- Its value stays `bad` with the device's reason. The other addresses are read in full batches.
- The log names it once per period, and the connector's status lists the first 20:

  ```json
  {"state": "running", "quarantined": 1, "quarantined_addresses": [
    {"address": "DB9.DBW0", "reason": "the PLC does not have this area or data block", "retry_at": "2026-12-27T12:23:45.240Z"}]}
  ```

- It is asked for again at once when the connector reconnects or its config changes, when it was
  written, and when the connector sees that the PLC runs again after a stop, changed its mode or has
  a new program. **A read over the API always asks the device**; when it answers, the polls have the
  address again. Use that after adding a data block in RUN, which most protocols do not report.
- Only a refusal counts: the address does not exist, is out of range or may not be read. A timeout, a
  busy device or a hardware fault does not.
- When everything a poll wants is in quarantine, one address is still asked, so that a dead
  connection is noticed.

This holds for `s7`, `s7plus`, `ads`, `modbus`, `fins`, `melsec`, `keyence`, `panasonic`, `saia`, `unitronics`, `cip`, `pccc` and `bacnet`.
`quarantine_s: 0` in the connector's config asks for every address in every poll.

## Values

Everything a connector delivers or receives is a value record:

```json
{"value": 21.5, "quality": "good", "source_ts": "2026-12-11T10:00:00.000Z", "server_ts": "2026-12-11T10:00:00.012Z"}
```

`quality` is `good`, `uncertain` or `bad`; connectors map their protocol's
status codes to these and may keep the original in `status_detail`. When the
source has no timestamp, `source_ts` equals `server_ts`.

## Writes to devices

Connectors to PLCs and other devices take a `write_policy`: which addresses may be written, limits,
rates, and the PLC states in which nothing is written. Every write to them is audited and can be
frozen. See [Writing to PLCs safely](plc-writes.md).

## Addresses

A connector address is written `<connector-id>:<address>`; the part after the
first colon belongs to the kind:

| Kind    | Address                                  | Example                                   |
|---------|------------------------------------------|-------------------------------------------|
| `opcua` | NodeId, or `nsu=<uri>;…`                 | `plc1:ns=3;s=Line1.Speed`                 |
| `mqtt`  | topic (wildcards `+`/`#` only as source) | `broker1:plant/+/speed`                   |
| `rest`  | `[METHOD ]<path>[#<json-pointer>]`       | `mes:GET /api/orders/current#/quantity`   |
| `sparkplug` | `<group>/<node>[/<device>]:<metric>` (wildcards `+`/`#` as source) | `spb:Plant1/E1/D1:Motor/Speed` |
| `websocket` | channel, `/`-separated (wildcards `+`/`#` as source); empty for raw messages | `ws1:devices/d1/temp` |
| `modbus` | `[<unit>/]<table>/<offset>[:<type>[:<order>]]` | `press1:1/hr/100:float32:cdab` |
| `s7` | Siemens absolute address, optional `:<type>` | `press1:DB10.DBD4:real`, `press1:M0.1` |
| `s7plus` | Symbol as TIA Portal writes it | `line1:"Oven_DB".actualTemp` |

## Capabilities

| Capability  | Meaning                                              |
|-------------|------------------------------------------------------|
| `read`      | On-demand reads (`POST /connectors/{id}/read`, poll routes) |
| `write`     | Write a value to an address                          |
| `subscribe` | Push values when they change                         |
| `publish`   | Send values (MQTT publish)                           |
| `browse`    | List children (`GET /connectors/{id}/browse`)        |
| `inbound`   | Receive pushed data through the hub (webhooks)       |
| `call`      | Invoke methods (`POST /connectors/{id}/call`)        |
| `events`    | Event subscriptions (`events:` sources, `GET /events`) |
| `history`   | Historical reads (`GET /connectors/{id}/history`)    |

The hub refuses operations and routes a kind cannot serve
(`capability_not_supported`).

## Built-in kinds

`GET /api/v1/connector-kinds` returns the full config schema of each kind. Every setting of every
kind, with its type, default and meaning, is listed in the
[connector reference](connector-reference.md), which is generated from those schemas.

| Kind | For | Read | Write | Subscribe | Browse | More |
|---|---|---|---|---|---|---|
| [`opcua`](#opcua) | OPC UA servers | ✓ | ✓ | monitored items | ✓ | methods, events, history |
| [`s7`](#s7) | Siemens S7-300/400/1200/1500, LOGO! (PUT/GET) | ✓ batched | ✓ | polled | data blocks | UDTs, arrays, CPU state |
| [`s7plus`](#s7plus) | Siemens S7-1200/1500, optimized DBs | ✓ | ✓ | polled | symbols | TLS, access-level password |
| [`ads`](#ads) | Beckhoff TwinCAT 2/3 | ✓ sum reads | ✓ | device notifications | symbol table | structs, arrays, route setup |
| [`fins`](#fins) | Omron CS/CJ/CP, NJ/NX | ✓ batched | ✓ | polled | — | CPU mode and errors |
| [`melsec`](#melsec) | Mitsubishi iQ-R, iQ-F, Q, L (MC protocol) | ✓ batched | ✓ | polled | — | CPU status |
| [`keyence`](#keyence) | Keyence KV (Host Link) | ✓ batched | ✓ | polled | — | operating mode, error number |
| [`panasonic`](#panasonic) | Panasonic FP (MEWTOCOL-COM) | ✓ batched | ✓ | polled | — | operating mode, self-diagnostic error |
| [`saia`](#saia) | Saia PCD (Ether-S-Bus) | ✓ batched | ✓ | polled | — | CPU status |
| [`unitronics`](#unitronics) | Unitronics Vision, Samba (PCOM/TCP) | ✓ batched | ✓ | polled | — | timer and counter presets |
| [`cip`](#cip) | Allen-Bradley ControlLogix, CompactLogix, Micro800 (EtherNet/IP) | ✓ Multiple Service Packets | ✓ | polled | tag list, UDT members | UDTs, arrays, mode and faults |
| [`pccc`](#pccc) | Allen-Bradley SLC 500, MicroLogix (PCCC) | ✓ batched | ✓ | polled | — | mode and faults |
| [`bacnet`](#bacnet) | Building automation (BACnet/IP) | ✓ ReadPropertyMultiple | ✓ | polled | object list | write priorities |
| [`modbus`](#modbus) | Modbus TCP and RTU devices | ✓ batched | ✓ | polled | — | broadcast, RS-485 |
| [`mqtt`](#mqtt) | MQTT brokers | — | publish | topics, wildcards | — | MQTT 5, last will |
| [`sparkplug`](#sparkplug) | Sparkplug B 3.0 | ✓ (cached) | commands | BIRTH/DATA | nodes, metrics | host and edge roles |
| [`rest`](#rest) | HTTP/JSON APIs | ✓ polled | ✓ | webhooks | — | retries, auth |
| [`websocket`](#websocket) | WebSocket peers | — | ✓ | messages | — | client or server |

"Polled" means the kind has no subscriptions: routes and bridges read at their
`poll_interval_ms`, else the connector's.

### `s7`

```json
{"id": "press1", "kind": "s7", "config": {"host": "192.168.0.10", "rack": 0, "slot": 1}}
```

Siemens S7-300/400, ET 200, LOGO! and S7-1200/1500 (PUT/GET, non-optimized data blocks) over
S7comm, with the gateway's own S7comm client. Addresses are absolute
(`DB10.DBD4:real`, `DB1.DBX0.3`, `M10.7`, `QW2:int`, `DB1.DBB20:string[16]`). Reads are
batched into ranges and multi-variable requests, pipelined up to the parallel jobs the CPU grants. Arrays (`DB1.DBD0:real[10]`) and UDTs
(`DB10.DBB0:UDT_Motor`, layouts from TIA Portal sources or explicit members, also managed over
REST at `/connectors/{id}/udts`) read as JSON. CPU STOP makes values uncertain. Browse lists
the data blocks. Addresses, types, settings and PLC configuration are described in
[Siemens S7](siemens-s7.md).

All settings: [connector reference](connector-reference.md#s7).

### `s7plus`

```json
{"id": "line1", "kind": "s7plus", "config": {"host": "192.168.0.11", "tls": true}}
```

S7-1200/1500 over S7CommPlus with symbolic access to optimized data blocks
(`"Oven_DB".actualTemp`, `"Motor_DB".speed[2]`), TLS 1.3 and the CPU's access-level password;
browse walks data blocks, members and arrays. See [Siemens S7](siemens-s7.md#the-s7plus-connector).

All settings: [connector reference](connector-reference.md#s7plus).

### `ads`

```json
{"id": "line2", "kind": "ads", "config": {"host": "192.168.0.30", "ams_net_id": "5.12.34.56.1.1"}}
```

Beckhoff TwinCAT 2/3 over ADS (AMS/TCP), with an own C implementation and no TwinCAT installation
on the gateway. Symbolic addresses (`MAIN.counter`, `GVL.motor.speed`, `GVL.grid[1,2]`) or raw
`ig=…,io=…:TYPE`. Subscriptions are device notifications: the controller sends a value when it
changes. Above `max_notifications` the connector polls with sum reads. Structures and arrays come
as JSON. Browse uses the uploaded symbol table and pages it. The connector can add its route on
the controller. See [Beckhoff ADS](beckhoff-ads.md).

All settings: [connector reference](connector-reference.md#ads).

### `fins`

```json
{"id": "press1", "kind": "fins", "config": {"host": "192.168.250.1"}}
```

Omron CS/CJ/CP and NJ/NX controllers over FINS/TCP (default) or FINS/UDP, with an own C
implementation. Addresses are memory areas: `D100:float32`, `CIO0.05`, `W10.3`, `H5`, `E0_100`,
timers and counters (`T0`, `C2`, `TF0`). 32-bit values default to Omron's word order, low word
first. Reads are batched into Memory Area Reads per area; a refused batch is read address by
address. Bits are written with the area's bit code. PROGRAM mode makes the connector degraded and
values uncertain. See [Omron FINS](omron-fins.md).

All settings: [connector reference](connector-reference.md#fins).

### `melsec`

```json
{"id": "press2", "kind": "melsec", "config": {"host": "192.168.3.39", "port": 5000, "series": "fx5"}}
```

Mitsubishi iQ-R, iQ-F (FX5), Q and L controllers over the MC protocol (SLMP), binary 3E or 4E
frames over TCP (default) or UDP, with an own C implementation. Addresses are devices:
`D100:float32`, `M10`, `X1F`, `W1A:int32`, `ZR100`, `D10.A`, timers and counters (`TN0`, `TS0`,
`CN2`). `series` picks the request format (`ql`, `iqr`, or `fx5` with octal X and Y). 32-bit
values default to MELSEC's word order, low word first. Reads are batched into Batch Reads per
device, bits of bit devices in words of 16 points; a refused batch is read address by address.
STOP and PAUSE make the connector degraded and values uncertain. See
[Mitsubishi MELSEC](mitsubishi-melsec.md).

All settings: [connector reference](connector-reference.md#melsec).

### `keyence`

```json
{"id": "cell1", "kind": "keyence", "config": {"host": "192.168.0.10"}}
```

Keyence KV controllers (KV-8000, KV-7000, KV-5000/3000, KV-NANO, KV-X500) over Host Link, the text
protocol of their upper link port, over TCP or UDP, with an own C implementation. Addresses are devices
as in KV STUDIO: `DM100`, `DM100:float32`, `MR1015`, `W1F:int32`, `DM10.A`, `TC0`. Reads are batched into
commands of up to 1000 words; a refused batch is read address by address. PROGRAM makes the connector
degraded and values uncertain. See [Keyence KV](keyence-kv.md).

All settings: [connector reference](connector-reference.md#keyence).

### `panasonic`

```json
{"id": "feeder1", "kind": "panasonic", "config": {"host": "192.168.1.5"}}
```

Panasonic FP controllers (FP7, FP0H, FP-XH and others with Ethernet, older ones through a serial device
server) over MEWTOCOL-COM, over TCP or UDP, with an own C implementation. Addresses are the PLC's devices:
`DT100`, `DT100:float32`, `R10A`, `X1F`, `WR10`, `DT10.A`, `EV5`. Reads are batched into commands of up to
509 words, 27 for a PLC without expansion frames, which the connector finds out; a refused batch is read
address by address. PROG makes the connector degraded and values uncertain. See
[Panasonic FP](panasonic-fp.md).

All settings: [connector reference](connector-reference.md#panasonic).

### `saia`

```json
{"id": "hvac1", "kind": "saia", "config": {"host": "192.168.12.10"}}
```

Saia PCD controllers (PCD1, PCD2, PCD3, PCD7) over Ether-S-Bus, their native protocol on UDP, with an own C
implementation. Addresses are the PCD's media: `R100`, `R100:ffp` (the PCD's own floating point format),
`F5`, `I31`, `O2`, `T3`, `C1400`, `DB10.5`. Reads are batched into requests of 32 registers or 128 flags; a
refused batch is read address by address. A read that gets no answer is sent again, a write is not. STOP and
HALT make the connector degraded and values uncertain. See [Saia PCD](saia-pcd.md).

All settings: [connector reference](connector-reference.md#saia).

### `unitronics`

```json
{"id": "press4", "kind": "unitronics", "config": {"host": "192.168.1.7"}}
```

Unitronics Vision and Samba controllers over PCOM/TCP, with an own C implementation. Addresses are the PLC's
operands: `MB5`, `SB2`, `I31`, `O2`, `MI10`, `ML0`, `DW0`, `MF3` (floating point), `T2`, `C1.preset`. Reads are
batched into requests of 120 16-bit units or 255 bits; when the PLC does not serve a batch it is read address by
address. A write is sent once. The connector does not know whether the PLC runs. See [Unitronics](unitronics.md).

All settings: [connector reference](connector-reference.md#unitronics).

### `bacnet`

```json
{"id": "ahu1", "kind": "bacnet", "config": {"host": "192.168.10.50", "device_instance": 1234}}
```

BACnet/IP building automation devices (HVAC controllers, chillers, meters), directly or behind a
BACnet router (`network`, `mac`), with an own C implementation of ReadProperty,
ReadPropertyMultiple, WriteProperty and Who-Is. Addresses are objects and properties:
`analog-input:3`, `av:12`, `bo:1`, `msv:2.state-text[1]`, `device:1234.object-name`; without a
property the present-value. Reads are batched into ReadPropertyMultiple per object, with the
status flags: objects in fault or out of service are uncertain. Writes to present-value carry a
priority (`write_priority`, or `options.priority`), and `null` relinquishes it. Browse lists the
device's object-list with the object names. See [BACnet/IP](bacnet.md).

All settings: [connector reference](connector-reference.md#bacnet).

### `pccc`

```json
{"id": "mixer1", "kind": "pccc", "config": {"host": "192.168.1.20"}}
```

Allen-Bradley SLC 500 (5/05, or 5/03 and 5/04 through a 1761-NET-ENI) and MicroLogix
1100/1400 over PCCC, sent with Execute PCCC on EtherNet/IP, by default over a CIP connection
(`connected: false` for unconnected messages), with an own C implementation. Addresses are data
files as in RSLogix 500: `N7:0`, `N7:0/3`, `B3/28`, `F8:2`, `L9:0`, `ST10:1`, `S:1`, `O:0/2`,
`I:1.2`, `T4:0.ACC`, `T4:0/DN`, `C5:0.PRE`, `R6:0.POS`. Reads are batched into typed reads per
file of up to 236 bytes; a refused batch is read address by address. Bits are written with a
masked write. Program mode and major faults (S:1) make the connector degraded and values
uncertain. See [Allen-Bradley SLC 500 / MicroLogix](allen-bradley-pccc.md).

All settings: [connector reference](connector-reference.md#pccc).

### `cip`

```json
{"id": "line1", "kind": "cip", "config": {"host": "192.168.1.10", "path": "1,0"}}
```

Allen-Bradley ControlLogix, CompactLogix and Micro800 (and other controllers with CIP symbolic
tags) over EtherNet/IP, with an own C implementation and no Rockwell software. `path` is the
route from the Ethernet module to the CPU (`1,0`: backplane, slot 0; `""` for Micro800).
Addresses are tag names: `Speed`, `Motor1.Speed`, `Program:Main.Count`, `Grid[1,2]`,
`Status.3`, `Speeds[0]{10}`, optionally with a type (`Setpoint:DINT`). Reads are packed into
Multiple Service Packets; large values are read in fragments. Structures (UDTs) are decoded to
JSON with the controller's templates. Bits are written with Read-Modify-Write. Browse lists
the controller and program tags, members and elements from the controller's tag list. PROGRAM
mode and major faults make the connector degraded and values uncertain. See
[Allen-Bradley / EtherNet/IP](allen-bradley-cip.md).

All settings: [connector reference](connector-reference.md#cip).

### `modbus`

```json
{"id": "press1", "kind": "modbus", "config": {
  "mode": "tcp", "host": "192.168.10.20", "port": 502, "unit_id": 1,
  "byte_order": "abcd", "timeout_ms": 1000}}
```

```json
{"id": "dosing", "kind": "modbus", "config": {
  "mode": "rtu", "device": "/dev/ttyUSB0", "baud": 19200, "parity": "even",
  "data_bits": 8, "stop_bits": 1, "address_base": 1}}
```

Modbus TCP and RTU masters with the project's own Modbus client (`gw_mbclient*.c`, no library).

**Addresses** are `[<unit>/]<table>/<offset>[.<bit>][:<type>[:<order>]]`:

| Part | Values | Default |
|---|---|---|
| `unit` | 0–255, the unit (slave) id | `unit_id` (1) |
| `table` | `coil`, `di` (discrete input), `ir` (input register), `hr` (holding register) | — |
| `offset` | register or bit number; with `address_base: 1` numbering starts at 1 | — |
| `.<bit>` | in `ir` and `hr`: one bit of the register, 0 (least significant) to 15; type `bool` | — |
| `type` | `bool` (coils, inputs); `int16`, `uint16`, `int32`, `uint32`, `int64`, `uint64`, `float32`, `float64`, `string<n>` (n bytes) for registers | `bool` / `uint16` |
| `order` | `abcd` (big endian), `cdab` (word swap), `badc` (byte swap), `dcba` (little endian) | `byte_order` (`abcd`) |

Examples: `1/hr/100:float32:cdab`, `3/coil/7`, `ir/12:int32`, `hr/200:string16`, `hr/40.3`.
Strings keep their word order; only a byte swap (`badc`, `dcba`) applies to them.

- **Sources:** Modbus has no subscriptions, so routes from a `modbus` source
  poll it every `poll_interval_ms`: the route's, else the connector's
  `poll_interval_ms`, else 1000. To expose many registers at once, use the
  [`modbus-to-opcua` bridge](bridges.md#modbus-to-opcua): it reads a whole point
  list with one batched read per interval.
- **Reads are batched.** The addresses of one read are grouped by unit and table.
  Addresses that touch, or are at most `max_gap` registers apart, are read with
  one request of up to `max_registers` (125) registers or `max_bits` (2000) bits.
  If a batch draws a Modbus exception, its addresses are read one at a time, so
  one bad address does not fail its neighbours. The bad address is then
  [left out of the polls](#addresses-a-device-refuses), and later batches do not span it. When every
  address of a refused batch can be read alone, the device lacks the unused registers in between
  (`max_gap`): the connector remembers that and does not read across them again until it reconnects.
- **Requests in flight (TCP).** All requests of a read go out as one run. With
  `max_in_flight` > 1 the gateway sends that many before the first reply comes
  back and matches replies by transaction id, so a poll of many ranges costs
  about one round trip per `max_in_flight` requests instead of one each. Most
  Modbus TCP gateways and many PLCs take several; the default 1 suits devices
  that handle one request at a time. With 1 ms of latency each way, 100 reads
  took 228 ms one at a time and 16 ms with 16 in flight.
  `max_in_flight: "auto"` finds the level by itself: it starts at 1 and doubles
  (up to 16) after 8 polls in a row that wanted more and were answered well. On a
  timeout, a reply cut off or a stream out of step it goes back to 1, and half the
  level that failed becomes its ceiling. The ceiling is kept in the connector's
  store, so a restart does not learn it again the hard way; after 1024 good polls
  at the ceiling it tries one step higher. On RTU, and with `request_delay_ms`,
  requests go one at a time whatever `max_in_flight` says. The `in_flight` method shows the level
  and ceiling. The default stays 1 because a broken gateway that answers under the
  wrong transaction id with the right byte count would give wrong values without
  any error, at any level above 1.
- **Replies are checked.** A reply is used only when it answers its request:
  function, byte count and register or bit count, the echoed address and value
  of a write, the transaction id on TCP, unit and CRC on RTU. A late reply to a
  request that already timed out is recognised by its transaction id and
  dropped. A TCP stream that is out of step (a bad MBAP header, a reply cut off
  part way) is closed and opened again. On RTU the gateway keeps the
  3.5-character silence between frames and drains the line after a bad frame.
- **Targets** are coils, holding registers and bits of holding registers. One
  coil or register is written with function 5 or 6; set `single_write: false`
  for devices that only accept 15 and 16, which are used for everything wider.
  A register bit (`hr/40.3`) is written with mask write register (22), so the
  device changes that bit alone. A device without function 22 (exception 1) gets
  read, change, write instead, which is not atomic: another master may change
  the register in between. `mask_write: false` uses that from the start. A value that does not fit the
  type (`70000` into `int16`, `1.5` into `int32`) is refused with 422 before
  anything is sent.
- **Errors.** An exception, a CRC error or a timeout makes the affected values
  `bad` (with the reason in `status_detail`); a write that draws one fails with
  502. While requests time out the connector is `degraded`. On TCP,
  `reconnect_after_timeouts` timeouts in a row (default 3; 0 never) drop and
  re-open the connection, because a half-open TCP connection never recovers by
  itself. On RTU (default 0) a silent unit does not take the bus down. A
  refused, reset or closed connection moves the connector to `reconnecting`. Writes made while reconnecting fail with 503 unless
  `max_queue` > 0. The default is 0 because a stale setpoint replayed later is
  rarely wanted on a machine.
- **Unit ids.** TCP accepts 0–247 and 255; RTU accepts 0–247. On RTU, unit 0 is
  the broadcast address: it can be written (every device acts, none answers; the
  gateway waits `broadcast_delay_ms`, default 100), not read.
- **Serial settings (RTU).** `baud`, `parity`, `data_bits`, `stop_bits`;
  `rs485: true` switches the port to RS-485 mode (the driver must support it);
  `byte_timeout_ms` is the largest gap inside a reply; `request_delay_ms` pauses
  before every request for devices that need a longer silent interval. For an
  adapter without automatic direction control and a driver without the kernel's
  RS-485 mode, `rts: "high"` (or `"low"`) switches the driver with RTS while the
  gateway sends, waiting `rts_delay_us` before and after.
- **Methods** (`POST /connectors/{id}/call`, arguments by name or position):

  | Method | Arguments | Outputs |
  |---|---|---|
  | `read_device_identification` | `category` (`basic`, `regular`, `extended`), `unit` | `conformity`, `objects` (`VendorName`, `ProductCode`, `MajorMinorRevision`, … and private objects as `0x80`…); function 43/14, following "more follows" |
  | `report_server_id` | `unit` | `server_id`, `run`, `data` (base64); function 17 |
  | `mask_write_register` | `address` (`hr/…`), `and_mask`, `or_mask` | —; function 22 |
  | `read_write_registers` | `read` (`hr/…`), `count`, `write` (`hr/…`), `values` | `values`: the registers read; function 23, the write first |
  | `in_flight` | — | `mode` (`fixed`, `auto`, `rtu`), `level`, `ceiling` |
  | `raw_request` | `function`, `data` (base64, after the function code), `unit` | `reply`: the reply after the function code, base64. Needs `allow_raw_requests`; on RTU only functions whose reply length the specification defines (7, 8, 11, 12, 17, 20, 21, 24, 43) |

  A device's exception answers 502 `method_failed`.
- **Tracing.** `trace: true` logs every frame sent and received, as hex, at
  debug level.
- **Scaling.** Use the route transforms (`scale`, `deadband`) for raw counts, or
  `scale`/`offset` per point in the bridge.
- **RTU in containers** needs the serial device passed in (`docker run --device`,
  or a `hostPath` device with node affinity on Kubernetes). An RTU-to-TCP gateway
  avoids that.

All settings: [connector reference](connector-reference.md#modbus).

### `opcua`

```json
{"id": "plc1", "kind": "opcua", "config": {
  "endpoint_url": "opc.tcp://plc1:4840",
  "security_policy": "Basic256Sha256", "security_mode": "SignAndEncrypt",
  "auth": {"type": "username", "username": "hub", "password": "..."},
  "client_certificate": "/certs/hub.der", "client_private_key": "/certs/hub.key.pem",
  "trusted_server_certs": ["/certs/trusted/"]}}
```

- With a security policy other than `None`, the server certificate must be in
  `trusted_server_certs` (files or directories), or `trust_server_cert` must be
  `true`. Otherwise the connector goes to `failed` and `last_error` names the
  certificate's SHA-256 fingerprint.
- `auth.type` is `anonymous`, `username` or `certificate`. Certificate auth uses
  the client certificate as the user identity.
- Use `nsu=<namespace uri>;…` addresses. The index is looked up again after
  every connect, so the address keeps working when the server renumbers its
  namespaces. Browse returns addresses in this form.
- Subscribe routes become monitored items. `sampling_interval_ms` and
  `queue_size` on the route are passed to the server. An `absolute` deadband on
  a route without `extract`/`scale` is pushed down as a DataChangeFilter.
- Methods: `POST /connectors/{id}/call` reads the method's `InputArguments`
  and converts the JSON values to those types. Enumerations are sent as
  Int32; structured arguments are not supported yet. Acknowledging alarms is
  a method call, too: `Acknowledge` on the condition, with `object` set to the
  condition.
- Events: `events:<NodeId>` as a route source delivers one JSON object per
  event. The route can set `fields`, a list of event field names (default:
  EventId, EventType, SourceNode, SourceName, Time, ReceiveTime, Message,
  Severity), and `min_severity`.
- History: `GET /connectors/{id}/history` works for any node whose
  `Historizing` is set.
- The built-in connector `local` is an OPC UA client of this server itself
  (its own endpoint), for example `local:nsu=urn:opcua-server:demo;s=Sine`. It
  cannot be changed or deleted. It uses a 100 ms publishing interval, so that bridge chains
  through the local server stay fast.

All settings: [connector reference](connector-reference.md#opcua).

### `mqtt`

```json
{"id": "broker1", "kind": "mqtt", "config": {
  "broker_url": "mqtts://broker:8883", "protocol_version": "5",
  "username": "hub", "password": "...", "tls": {"ca_file": "/certs/ca.crt"},
  "default_qos": 1, "max_queue": 10000}}
```

An MQTT 3.1.1 or 5 client of the server's own, with TLS (`mqtts://`, CA, client certificates)
through OpenSSL. The same client serves the `sparkplug` kind, the MQTT bridges and the edge link.
It keeps to what an MQTT 5 broker announces in its CONNACK (Receive Maximum: QoS 1/2 messages
beyond it wait in the client; Maximum QoS, Retain Available and Maximum Packet Size: a publish
that exceeds them fails at once; Server Keep Alive). An MQTT 3.1.1 broker gets at most 20 QoS 1/2
messages in flight. Packets from the broker over 64 MiB, with a malformed length or a topic
alias end the connection; it reconnects with the connector's `reconnect` backoff.

- **Sources** are topics. `+` and `#` may stand for whole levels; a wildcard route creates one
  tag per topic that matches, so `plant/+/temp` gives a tag for every machine that publishes.
- **Targets** publish the value. `POST /connectors/{id}/write` publishes once.
- Per route: `format` (`json` or `raw`), `qos` (default `default_qos`), and `retain`.
- `json` accepts a bare value or an envelope
  `{"value": …, "quality": …, "timestamp": …}` and publishes the envelope. A
  payload that does not parse is dropped and recorded on the route.
- While the broker is unreachable, writes are queued. Up to `max_queue` are
  kept; beyond that the oldest are dropped and counted (`queued` and `dropped`
  in `/status`).
- The default `client_id` is `opcua-hub-<connector id>`, which stays the
  same across restarts. With `clean_start: false` the broker keeps the session, so QoS 1/2
  messages published while the gateway was away are delivered when it comes back.
- `last_will` is published by the broker when the gateway drops off without disconnecting,
  e.g. a retained `offline` on a status topic.
- Bridges use two more formats internally: `message` delivers the whole message (payload,
  retain flag, MQTT 5 response topic, correlation data and user properties), and `bytes`
  publishes a payload unchanged.

All settings: [connector reference](connector-reference.md#mqtt).

### `rest`

```json
{"id": "mes", "kind": "rest", "config": {
  "base_url": "https://mes.example.com", "auth": {"type": "bearer", "token": "..."},
  "retries": 2, "inbound": true, "inbound_token": "..."}}
```

Polls and pushes to HTTP/JSON APIs (libcurl), and receives webhooks.

- **Addresses** are `[METHOD ]<path>[#<json-pointer>]`, relative to `base_url`. The method is
  `GET` for sources and `POST` for targets unless given (`PUT`, `PATCH`, `DELETE`); the JSON
  pointer picks the value out of the response, e.g. `GET /machines/7#/status/speed`.
- **Authentication:** `auth.type` `basic`, `bearer` or `api_key` (a header of your choice), plus
  any `headers`; `tls` for a private CA or client certificates.
- **Sources:** `GET <path>#<pointer>` routes are polled every `poll_interval_ms`.
  A non-2xx response, or a pointer that matches nothing, gives a `bad` value.
- **Targets:** each write sends the value record as JSON, or only the value
  when the route sets `body: "value"`. 5xx, 408, 429 and network errors are
  retried `retries` times with backoff; other 4xx responses are not retried.
- **Webhooks:** with `inbound: true`, `POST /api/v1/connectors/mes/inbound/scrap`
  feeds routes whose source is `mes:/scrap`. The request needs
  `X-Hub-Token: <inbound_token>`; without an `inbound_token` any caller is
  accepted. On a connector that also has `base_url`, set `mode: "subscribe"`
  on webhook routes, otherwise they poll.

All settings: [connector reference](connector-reference.md#rest).

### `sparkplug`

```json
{"id": "spb", "kind": "sparkplug", "config": {
  "broker_url": "mqtt://broker:1883", "role": "both",
  "host_id": "opcua-server", "groups": ["Plant1"],
  "group_id": "Gateway", "edge_node_id": "opcua-server"}}
```

Sparkplug B 3.0 over MQTT, in one of three roles:

- **`host`** — a primary host application. It publishes its `STATE`, follows the edge nodes'
  NBIRTH/DBIRTH/NDATA/DDATA/NDEATH/DDEATH, checks sequence numbers (a gap waits
  `reorder_timeout_ms`, then asks for a rebirth, at most every `rebirth_min_interval_ms`) and
  sends NCMD/DCMD for writes. Addresses are `<group>/<edge node>[/<device>]:<metric>`; in sources
  `+` may stand for a group, node or device and the metric may be `#` or end in `/#`. Browse
  lists the nodes, devices and metrics from their births; reads answer from the last values.
- **`edge`** — the gateway is an edge node: routes to it become metrics, published with
  NBIRTH/DBIRTH and NDATA, and NCMD/DCMD from a host are writes. With `primary_host_id` it
  publishes only while that host is online.
- **`both`** — two MQTT sessions, because each role needs its own last will.

The quality of a value travels in the metric property `quality_property`. Datatypes, quality
mapping and examples: [Sparkplug B](sparkplug.md).

All settings: [connector reference](connector-reference.md#sparkplug).

### `websocket`

```json
{"id": "ws1", "kind": "websocket", "config": {
  "mode": "client", "url": "wss://cloud.example.com/ingest",
  "auth": {"type": "bearer", "token": "..."},
  "on_connect": [{"type": "subscribe", "channels": ["site1/#"]}], "ping_interval_s": 30}}
```

```json
{"id": "ws-peers", "kind": "websocket", "config": {
  "mode": "server", "inbound_token": "at-least-16-characters", "max_clients": 32}}
```

- `mode: client` connects to an external WebSocket server, sends `on_connect`
  messages after every (re)connect and pings every `ping_interval_s`. While the
  connection is down, writes wait in an offline queue (`max_queue`).
- `mode: server` accepts peers at
  `ws(s)://<hub>/api/v1/connectors/{id}/ws` with the `inbound_token` (header
  `X-Hub-Token` or query `token`, at least 8 characters). Writes are sent to
  every connected peer.
- Messages are JSON text frames. The channel is the string at `topic_pointer`
  (default `/topic`), the value at `value_pointer`, or the envelope rules
  (`{"value", "quality", "timestamp"}`). Writes are sent as
  `{"topic", "value", "quality", "timestamp"}`. With `format: raw` the frame text
  is the value of the channel `""`.

All settings: [connector reference](connector-reference.md#websocket).

## Throughput

`server/tests/test_e2e.c` (scenario `test_throughput`) publishes 1 000 values
per second (100 topics at 10 values/s) for `E2E_THROUGHPUT_S` seconds (default
5, 30 in CI). A wildcard route `mq:e2e/load/+` → `tag:Load` carries them to 100
tags, and an OPC UA client subscribes to those tags' nodes. The check fails if
any value is missing at the OPC UA client.

| Run | Sent | Rate | Received over OPC UA |
|---|---|---|---|
| C gateway, native, 2026-12-12 (server and Mosquitto on one Linux VM) | 30 000 | 1 000/s | 30 000 |

### Own clients against the libraries they replaced

The `s7` and `modbus` kinds once used snap7 and libmodbus. Their own clients were measured
against them with the same server (a snap7 server for S7, a libmodbus server for Modbus), once
on one machine and once through a proxy that delays each direction by 1 ms:

| Workload | Before | Own client |
|---|---|---|
| S7: read 200 ranges, 1 ms each way | 33.4 ms (snap7) | 4.9 ms |
| S7: write 8 KB, 1 ms each way | 29.5 ms (snap7) | 4.7 ms |
| Modbus: one read, 1 ms each way | 2.3 ms (libmodbus) | 2.3 ms (`max_in_flight` 1) |
| Modbus: 100 reads, 1 ms each way | 233 ms (libmodbus) | 16 ms (`max_in_flight` 16) |

A Modbus read takes 3 system calls instead of libmodbus' 7. Against a device that misbehaves,
libmodbus (with the flush the connector used to do) mistook a late reply for the next one and
returned wrong values for a frame whose MBAP length was 65 535; the own client drops the late
reply, and reconnects on the bad frame.

Both own clients have every client function of the library they replaced. S7: every snap7
client service (see [the S7comm client](siemens-s7.md#the-s7comm-client)) but the
asynchronous calls. Modbus: every libmodbus master function, which are functions 1 to 6, 15,
16, 17, 22, 23 and 43/14 (read device identification, which libmodbus lacks) and raw requests,
plus RTS switching for RS-485 and frame tracing. Coils and inputs are unpacked a byte at a
time.

## Writing a connector kind

A connector is a [module](connector-modules.md): a directory with a manifest, a schema document and
the code. Its heart is a `gw_conn_kind` (`server/api/gw_conn.h`): a name, pure functions of the
validated config (address checks, wildcard matching) and instance functions that run on the
connector's own I/O thread. The runtime owns the lifecycle, reconnection with backoff, the offline
write queue, statistics and secret masking, so a kind only connects, disconnects, validates
addresses and moves data.

`examples/connector-memory` is a complete one, with a unit test. Copy it and:

1. Declare it in `connector.cmake`. The name is the kind's; `API` is the version of the connector API
   (`GW_CONNECTOR_API` in `server/api/gw_module.h`) it was written for:

   ```cmake
   gw_connector(memory
       API 1
       KIND gw_kind_memory
       SOURCES src/gw_kind_memory.c
       TESTS tests/test_memory.c)
   ```

   `LIBRARIES` adds libraries, `BRIDGE` the symbol of its bridge, `FUZZ` fuzz targets
   (`tests/fuzz_<name>.c`, seeds in `tests/corpus/<name>`).
2. Describe it in `kind.json`: `id`, `title`, `version`, `capabilities`, `address_syntax` and the
   `config_schema` (`"x-secret": true` marks secrets).
3. Implement it. The functions of the memory connector:

```c
typedef struct {
    gw_conn_ctx *x;
    cJSON *store;
} mem;

/* Gateway thread, a pure function of the config: is this an address? */
static bool mem_validate(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    (void)config, (void)role;
    return *address ? true : gw_invalid_address(err, address, "empty");
}

/* I/O thread: connect. NULL with GW_E_IO is tried again with backoff, with GW_E_PERMANENT it is not. */
static void *mem_start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    mem *m = calloc(1, sizeof *m);
    if (!m) {
        gw_fail(err, GW_E_IO, 0, "out of memory");
        return NULL;
    }
    m->x = x;
    m->store = cJSON_Duplicate(cJSON_GetObjectItem(config, "initial"), true);
    if (!m->store) m->store = cJSON_CreateObject();
    return m;
}

static void mem_stop(void *d) {
    mem *m = d;
    cJSON_Delete(m->store);
    free(m);
}

static bool mem_write(void *d, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    (void)options, (void)err;
    mem *m = d;
    cJSON_DeleteItemFromObjectCaseSensitive(m->store, address);
    cJSON_AddItemToObject(m->store, address, v->value ? cJSON_Duplicate(v->value, true) : cJSON_CreateNull());
    return true;
}

static bool mem_read(void *d, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    (void)err;
    mem *m = d;
    for (size_t i = 0; i < n; i++) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(m->store, addresses[i]);
        gw_value_set(&out[i], v ? cJSON_Duplicate(v, true) : NULL);
        out[i].quality = v ? GW_Q_GOOD : GW_Q_BAD;
        gw_value_stamp(&out[i]);
    }
    return true;
}

const gw_conn_kind gw_kind_memory = {
    .kind = "memory",
    .validate_address = mem_validate,
    .start = mem_start,
    .stop = mem_stop,
    .read = mem_read,
    .write = mem_write,
};
```

4. Build the server with it: `-DOPCUA_EXTRA_CONNECTORS=/path/to/connector-memory`, or put the
   directory into `server/connectors`. There is no list to add it to. Then
   `ctest --test-dir build -R connector_` runs the unit tests of all modules.
5. For a connector in this repository: its docs page and its line in `ci/connector_docs.py`, an
   end-to-end scenario, and `python3 ci/connector_schemas.py` when it has a bridge.

Subscriptions report values with `gw_conn_deliver(x, key, address, &value)`
from any thread; a lost connection is reported with `gw_conn_lost(x, ...)`,
after which the runtime calls `stop` and `start` again with backoff. A kind
must never block the gateway thread: everything slow happens on its I/O
thread (`gw_conn_ctx_loop(x)` gives its timer loop).

A kind for a PLC or another device sets `.device = true`. The runtime then adds `write_policy` to
its config and puts the write guard (`gw_write_guard.c`: policy, rates, freeze, audit) in front of
`write` and `call`; the kind has nothing to do for it. Two more fields are optional:

- `plc_state(d)` asks the PLC for its state now and returns 0 or `GW_PLC_*` bits (-1: no answer).
  With it the policy accepts `refuse_when`. It is called right before a write.
- `call_writes(method)` says whether a method changes the device. Without it all methods do.

Two optional hooks let a kind change its config while it runs:

- **Live keys** (`live_keys`, `reconfigure`). A config change that touches only these keys is
  handed to `reconfigure(d, config)` on the I/O thread, instead of a stop and start. `s7` uses
  this for `udts`.
- **Config resources** (`resources`, `resource`). The kind serves part of its config at
  `/connectors/{id}/{resource}[/{item}]` (see [REST API](rest-api.md#connector-config-resources)).
  `resource()` answers `GET` itself; for `PUT` and `DELETE` it returns the new config. The runtime
  validates that config, checks every route and bridge against it, and stores it.
