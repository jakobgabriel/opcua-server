# Siemens S7

The gateway talks to Siemens SIMATIC controllers directly. It has two connector kinds and a bridge.

| | `s7` | `s7plus` |
|---|---|---|
| Protocol | S7comm (ISO-on-TCP, port 102), the "PUT/GET" protocol | S7CommPlus, the protocol of TIA Portal and HMIs |
| CPUs | S7-300, S7-400, ET 200 CPUs, LOGO! 0BA7 and later, S7-1200/1500 with PUT/GET | S7-1200 and S7-1500 |
| Addressing | absolute: `DB1.DBD4:real`, `M10.3`, `QW2:int` | symbolic: `"Motor_DB".speed` |
| Optimized data blocks | no: the data block must have optimized block access turned off | yes |
| Security | none (S7comm has no encryption); optional protection-level password | TLS 1.3 when the CPU offers it; PLC access password |
| Library | [snap7](https://snap7.sourceforge.net/) (LGPL-3.0), loaded at run time | own C implementation |

**Which one?**

- If the CPU has an OPC UA server and you have the license for it, connect with the `opcua` kind.
  That gives you subscriptions, types and security.
- Use `s7plus` for S7-1200/1500 when you want symbolic names and optimized blocks.
- Use `s7` for S7-300/400 and LOGO!. Also use it for S7-1200/1500 projects that already expose
  non-optimized data blocks over PUT/GET.

## The `s7` connector

```json
{"id": "press1", "kind": "s7", "config": {
  "host": "192.168.0.10", "rack": 0, "slot": 1, "poll_interval_ms": 500}}
```

```json
{"id": "logo", "kind": "s7", "config": {
  "host": "192.168.0.20", "local_tsap": "01.00", "remote_tsap": "02.00"}}
```

| Key | Default | Meaning |
|---|---|---|
| `host` | — | The CPU, or the CP it is reached through. |
| `port` | 102 | ISO-on-TCP port. |
| `rack`, `slot` | 0, 1 | Where the CPU sits. Use slot 1 for S7-1200/1500 and ET 200SP, slot 2 for S7-300. For S7-400, use the slot from the hardware configuration. |
| `local_tsap`, `remote_tsap` | — | Explicit TSAPs (`"01.00"`, hex) instead of rack and slot: LOGO!, S7-200, CPs. Both or neither. |
| `connection_type` | `pg` | Connection resource the CPU assigns: `pg` (programming device), `op` (HMI) or `basic`. |
| `password` | — | Protection-level password (S7-300/400), at most 8 characters. Masked in the API. |
| `timeout_ms` | 2000 | Timeout for connect, send and reply. |
| `pdu_size` | 960 | PDU size to request. The CPU may grant less: 240 for an S7-300, 480 for an S7-1200. |
| `max_gap` | 16 | Unused bytes a batched read may span to join two addresses. |
| `cpu_state_check_ms` | 5000 | How often to check RUN/STOP while polling (0: never). |
| `poll_interval_ms` | 1000 | Poll interval of the routes and bridges from this connector that set none. |
| `max_queue` | 0 | Writes held while reconnecting; with 0 they fail with 503. |

### Addresses

Use Siemens notation, with an optional type after `:`. Case is ignored. The German mnemonics
`E` (inputs), `A` (outputs) and `Z` (counters) work as well.

| Address | Area | Without a type |
|---|---|---|
| `DB<n>.DBX<byte>.<bit>` | data block, bit | `bool` |
| `DB<n>.DBB<byte>` / `DBW` / `DBD` | data block, byte / word / double word | `byte` / `word` / `dword` |
| `I`, `Q`, `M` + `X<byte>.<bit>`, `B`, `W`, `D<byte>` | inputs, outputs, bit memory (`IX0.1`, `QB4`, `MW10`, `MD20`) | as above |
| `I<byte>.<bit>`, `Q…`, `M…` | the short bit form (`I0.1`, `M10.7`) | `bool` |
| `T<n>` | timer | `s5time`, in milliseconds |
| `C<n>` | counter | 0–999 |

The **types** are:

- `bool`
- `byte`, `sint`, `usint`, `char`
- `word`, `int`, `uint`
- `dword`, `dint`, `udint`, `real`
- `lword`, `lint`, `ulint`, `lreal`
- `time`, `tod`, `s5time`
- `date`, `dt` (DATE_AND_TIME), `dtl`
- `string[n]`, `wstring[n]`

How a type combines with the address:

- `W` takes a 2-byte type and `D` a 4-byte type.
- `B` is the start byte of any type, so use it for the larger ones: `DB1.DBB0:lreal`, `DB1.DBB20:string[16]`, `DB1.DBB40:dtl`.
- `string` without a length is `string[254]`.

How values are represented:

- **Numbers** are numbers.
- **`time`, `s5time`, `tod`** are milliseconds.
- **`date`, `dt`, `dtl`** are RFC 3339 timestamps. The PLC clock is taken as UTC.
- **`string`** is Latin-1 in the PLC and **`wstring`** is UTF-16; both are UTF-8 here.
- **Writing a string** sets the maximum length and the current length. A character that
  `string` cannot hold is refused.

### Reading and writing

- **Reads are batched.** First, addresses in the same area and data block are joined into ranges.
  Two addresses join when they touch or are at most `max_gap` bytes apart. Then up to 20 ranges go
  into one request, as far as the negotiated PDU allows.
  - A larger value, such as a long `wstring`, is read in several PDUs.
  - A range the CPU refuses is read again address by address. One bad address does not fail
    its neighbours.
- **Writes** go to one address at a time.
  - A `bool` is written as a single bit, so the other bits of the byte are kept.
  - Inputs (`I`/`E`) cannot be written.
- **Browse** lists the data blocks with their size, plus the I, Q and M areas. S7comm carries no
  symbols, so a data block has no children.
- **Describe** (`GET /connectors/{id}/node?address=…`) shows how an address is read. It also
  returns the CPU: order code, firmware, module name, serial number, RUN/STOP and PDU size.

### Errors and quality

| Situation | Result |
|---|---|
| The address is outside the data block, or the data block does not exist | That value is `bad`, with the reason. |
| PUT/GET is disabled, or the data block is optimized | That value is `bad`: "enable Permit access with PUT/GET communication and turn off optimized block access…". |
| The PLC holds a value the type cannot represent (bad BCD, an invalid date) | That value is `bad`. |
| The CPU is in STOP | The connector is `degraded`. Values are `uncertain` (`UncertainLastUsableValue`): the process image is frozen. |
| No reply within `timeout_ms`, connection reset | The connection is closed and opened again with backoff. Route targets become `uncertain`, or what the route's `source_loss` says. |

snap7 does not match replies to requests. A late reply could be taken for the answer to the
next request, so after a timeout the connector always reconnects instead of carrying on.

### PLC settings (TIA Portal, S7-1200/1500)

1. Open the CPU properties, then **Protection & Security → Connection mechanisms**. Tick
   **Permit access with PUT/GET communication from remote partner**.
2. For each data block to read, open **Properties → Attributes** and clear **Optimized block access**.
   Then compile and download. The offsets are in the block's **Offset** column.
3. Give the gateway a protection level that allows reading. To write, it needs a level that
   allows writing.

## The `s7plus` connector

<!-- S7PLUS-SECTION -->

## The `s7-to-opcua` bridge

This bridge declares a list of S7 points and turns each one into an OPC UA variable. It works like
[`modbus-to-opcua`](bridges.md#modbus-to-opcua): one batched read per poll, an optional linear
`scale`/`offset`, and write-back for points with `writable: true`.

<!-- example: s7-to-opcua -->
```json
{
  "id": "press1-points",
  "type": "s7-to-opcua",
  "source": {
    "connector": "press1",
    "poll_interval_ms": 500,
    "points": [
      {"name": "Barrel/Zone1/Temp", "address": "DB10.DBD0:real", "unit": "°C"},
      {"name": "Barrel/Zone1/Setpoint", "address": "DB10.DBD4:real", "unit": "°C", "writable": true},
      {"name": "Screw/Speed", "address": "DB10.DBW8:int", "scale": 0.1, "unit": "rpm"},
      {"name": "Recipe", "address": "DB10.DBB10:string[20]", "writable": true},
      {"name": "Running", "address": "I0.0"},
      {"name": "Heating", "address": "Q0.1", "writable": true}
    ]
  },
  "target": {"root": "S7"},
  "options": {"deadband": {"absolute": 0.1}}
}
```

- **Datatype.** The `datatype` if given. Otherwise it follows the S7 type:
  - `real` is Float and `lreal` is Double;
  - `int` is Int16 and `dint` is Int32; `word` is UInt16;
  - `bool` is Boolean, `string` is String;
  - `date`, `dt` and `dtl` are DateTime;
  - `time`, `s5time` and `tod` are milliseconds.

  A point with `scale` or `offset` is a Double.
- **Writes.** A write to a scaled point is transformed back and rounded for integer types. The
  points are then read again at once. Inputs cannot be writable.
- **Quality** works as in the [connector](#errors-and-quality): an address the PLC refuses is
  `Bad`, values read in STOP are `Uncertain`, and while reconnecting all points are
  `UncertainLastUsableValue`.

## Testing without a PLC

The end-to-end suite (`server/tests/test_e2e.c`, scenario `test_s7`) runs a snap7 server as an
emulated CPU. That server holds data blocks, I/Q/M areas and the RUN/STOP state. The gateway is
tested against it for:

- batching and per-address errors;
- bit, string and DTL encoding;
- CPU STOP;
- loss of the PLC and reconnection.

To build snap7 for a local build: `ci/build-snap7.sh /opt/snap7`. The server finds it in
`/opt/snap7/lib` or on the library path, or from `OPCUA_SNAP7_LIB`.
