# Siemens S7

The gateway talks to Siemens SIMATIC controllers directly. It has two connector kinds and a bridge.

| | `s7` | `s7plus` |
|---|---|---|
| Protocol | S7comm (ISO-on-TCP, port 102), the "PUT/GET" protocol | S7CommPlus, the protocol of TIA Portal and HMIs |
| CPUs | S7-300, S7-400, ET 200 CPUs, LOGO! 0BA7 and later, S7-1200/1500 with PUT/GET | S7-1200 and S7-1500 |
| Addressing | absolute: `DB1.DBD4:real`, `M10.3`, `QW2:int` | symbolic: `"Motor_DB".speed` |
| Optimized data blocks | no: the data block must have optimized block access turned off | yes |
| Security | none (S7comm has no encryption); optional protection-level password | TLS 1.3 when the CPU offers it; PLC access password |
| Implementation | own C implementation (no library) | own C implementation |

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
| `allow_plc_control` | false | Allow the [methods](#plc-services-as-methods) that change the PLC: start, stop, set the clock, download, delete and fill blocks, copy RAM to ROM, compress, raw PDUs. Without it they answer 403. |
| `timeout_ms` | 2000 | Timeout for connect, send and reply. |
| `pdu_size` | 960 | PDU size to request. The CPU may grant less: 240 for an S7-300, 480 for an S7-1200. |
| `max_gap` | 16 | Unused bytes a batched read may span to join two addresses. |
| `cpu_state_check_ms` | 5000 | How often to check RUN/STOP while polling (0: never). |
| `poll_interval_ms` | 1000 | Poll interval of the routes and bridges from this connector that set none. |
| `quarantine_s` | 60 | How long an address the device refuses is left out of the polls; doubles up to an hour. 0: never. See [Addresses a device refuses](connectors.md#addresses-a-device-refuses). |
| `max_queue` | 0 | Writes held while reconnecting; with 0 they fail with 503. |
| `udts` | — | UDT layouts for addresses typed with a UDT: `files` (TIA Portal sources), `sources` (source text by UDT name, as stored by the REST endpoints) and/or `types` (explicit members). Changes apply without a reconnect. See [Arrays and UDTs](#arrays-and-udts). |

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

### Arrays and UDTs

An address can name a whole array or UDT. It is read in one range and returned as one JSON
value: a JSON array, or a JSON object with the UDT's member names.

| Address | Value |
|---|---|
| `DB1.DBB0:real[10]` | 10 `real` back to back: `[21.5, 22.0, …]` |
| `DB1.DBX4.0:bool[16]` | 16 bits from DBX4.0: `[true, false, …]` |
| `DB1.DBB20:string[16][4]` | 4 strings of 18 bytes: `["M1", "M2", "", ""]` |
| `DB10.DBB0:UDT_Motor` | `{"speed": 21.5, "running": true, "fault": false, "count": 7, "name": "M1"}` |
| `DB10.DBB0:UDT_Motor[4]` | 4 motors back to back: `[{…}, {…}, {…}, {…}]` |

- `[n]` after a type is a count of elements. For `string[n]`, the first `[n]` is still the length.
- Arrays and UDTs start at a byte address (`DBB`, `MB`); a `bool` array at a bit address.
- A UDT name may be quoted, as in TIA Portal: `DB10.DBB0:"UDT_Motor"`.
- Single members stay addressable as before: `DB10.DBD0:real`, `DB10.DBX4.0`.
- A whole array or UDT is read only. Write its members one by one; a whole write is refused with 422.
- A member the PLC holds in a form the type cannot represent (an unset `dt`) is `null`. The rest
  of the value stays good.

S7comm carries no symbols, so the connector needs the UDT's layout. Declare it under `udts`, in
either of two ways, or both; types may refer to each other.

**1. TIA Portal sources.** In the project tree, right-click the PLC data type and choose
**Generate source from blocks**. Copy the `.udt` file to the gateway and list it:

```json
{"id": "press1", "kind": "s7", "config": {
  "host": "192.168.0.10",
  "udts": {"files": ["/etc/opcua-server/udt/UDT_Motor.udt"]}}}
```

```text
TYPE "UDT_Motor"
VERSION : 0.1
   STRUCT
      speed : Real;                // 0.0
      running : Bool;              // 4.0
      fault : Bool;                // 4.1
      count : Int := 5;            // 6.0
      name : String[16];           // 8.0
      axis : "UDT_Axis";           // 26.0 (declared in this or another file)
      vals : Array[1..3] of Int;
      st : Struct
         a : Bool;
         b : Int;
      END_STRUCT;
   END_STRUCT;
END_TYPE
```

- One file may hold several `TYPE … END_TYPE` blocks. STEP 7 classic sources (`TYPE UDT 17`) work too.
- The parser skips comments (`//`, `(* *)`), attributes (`{ … }`), `TITLE`/`VERSION` lines and
  initial values (`:= …`).
- Supported:
  - every type in the table above, also spelt `Date_And_Time` and `Time_Of_Day`;
  - nested `Struct`;
  - `Array[a..b, c..d] of …` with up to 6 dimensions;
  - other UDTs.
- Not supported: `LTime`, `LTOD`, `LDT`, `WChar`, and array bounds given by constants. These
  give an error naming the file and line.

**2. Explicit layouts**, with the offsets from the block's **Offset** column in TIA Portal:

```json
"udts": {"types": {"UDT_Valve": {
  "members": [
    {"name": "open", "type": "bool", "offset": 0.1},
    {"name": "pos", "type": "int", "offset": 2},
    {"name": "hist", "type": "real[3]", "offset": 4}],
  "size": 20}}}
```

- `offset` is `<byte>` or `<byte>.<bit>`, as a number or a string (`"4.1"`).
- Leave out every offset and the members are laid out by the same rules as a source.
- `size` is optional. Give it when the UDT is larger than its members, so arrays of it step correctly.

**The layout rules** are those of blocks without optimized access, as TIA Portal shows them in
the **Offset** column:

- `bool`s pack into consecutive bits.
- `byte`, `char`, `sint` and `usint` take the next byte.
- Everything larger starts at an even byte.
- Arrays, structs and UDTs start at an even byte and take an even number of bytes.
  - In an array, `bool`s pack into bits. Elements larger than a byte start at even bytes.
- `string[n]` takes n + 2 bytes; `wstring[n]` takes 2n + 4.

The layouts load when the connector starts. The config check fails, naming the file and line, on:

- a source that does not parse;
- an unknown type;
- a UDT that contains itself.

**Describe** of a UDT address lists its members, each with its own absolute address. Use these to
create single-member tags:

```text
GET /connectors/press1/node?address=DB10.DBB0:UDT_Motor
→ {"type": "UDT_Motor", "size": 26, "datatype": "json",
   "members": [{"name": "speed", "address": "DB10.DBB0:real", "offset": 0}, …,
               {"name": "fault", "address": "DB10.DBX4.1", "offset": 4, "bit": 1}, …]}
```

Before relying on a layout, compare it with TIA Portal's **Offset** column. Also compare the size
that describe shows with the data block's size (`db_size` in describe of `DB10.DBB0`).

#### Managing UDTs over REST

UDTs can also be declared, changed and removed through the API, without files on the gateway and
without restarting the connector:

| Request | What it does |
|---|---|
| `GET /connectors/{id}/udts` | Lists the UDTs: `name`, `size`, `origin` (`file`, `source` or `layout`) and `declared_at`. |
| `GET /connectors/{id}/udts/{name}` | One UDT: its members with `offset` (and `bit`), plus its source or layout. |
| `PUT /connectors/{id}/udts/{name}` | Creates (201) or replaces (200) a UDT. The body is either a TIA Portal source as `text/plain` (or `{"source": "..."}`), which must declare `TYPE "{name}"`, or a layout `{"members": [...]}`. |
| `DELETE /connectors/{id}/udts/{name}` | Removes it (204). |

```bash
curl -X PUT -H "Authorization: Bearer $TOKEN" -H "Content-Type: text/plain" \
     --data-binary @UDT_Motor.udt http://gateway:8080/api/v1/connectors/press1/udts/UDT_Motor
```

- **Storage.** The connector config stores what you send, under `udts.sources` or `udts.types`.
  It is kept like any other change made through the API.
- **No reconnect.** The new layouts apply to the running connection at once.
- **Checks.** Each change is checked before it is stored:
  - A source with a mistake gives 422, naming the line: `sources/UDT_Motor:4: expected ; …`.
  - A UDT declared in a file listed under `udts.files` cannot be replaced or deleted through the
    API (422 and 409). Change the file instead.
  - A change that would break a route or bridge using the connector is refused with 409, naming
    it. This covers deleting a UDT still in use, and changing one another UDT needs.
- **Access.** `GET` needs the viewer role; `PUT` and `DELETE` need admin.

### Reading and writing

- **Reads are batched.** First, addresses in the same area and data block are joined into ranges.
  Two addresses join when they touch or are at most `max_gap` bytes apart. Then up to 20 ranges go
  into one request, as far as the negotiated PDU allows.
  - **Requests are pipelined.** When connecting, the connector asks for up to 8 parallel jobs and
    keeps as many requests in flight as the CPU grants. An S7-300 usually grants 1, newer CPUs
    more. The log line `connected to … (PDU 480 bytes, 3 parallel jobs)` shows what was agreed.
    Replies are matched to requests by their PDU reference.
  - A larger value, such as a long `wstring`, is read in several PDUs.
  - A range the CPU refuses is read again address by address, in one pipelined batch. One bad
    address does not fail its neighbours.
- **Writes** go to one address at a time. A value larger than one PDU goes out in parts, and
  the parts are pipelined like reads.
  - A `bool` is written as a single bit, so the other bits of the byte are kept.
  - Inputs (`I`/`E`) cannot be written.
- **Browse** lists the data blocks with their size, plus the I, Q and M areas. S7comm carries no
  symbols, so a data block has no children.
- **Describe** (`GET /connectors/{id}/node?address=…`) shows how an address is read. It also
  returns the CPU: order code, firmware, module name, serial number, RUN/STOP and PDU size.

### PLC services as methods

`POST /connectors/{id}/call` runs a PLC service. Arguments go by name (`"args": {"db": 1}`) or by
position (`"args": [1]`). The answer is `{outputs, output_list, status}` as for any method
([REST API](rest-api.md#connectors)).

```bash
curl -X POST localhost:8080/api/v1/connectors/press1/call -H 'content-type: application/json' \
  -d '{"method":"block_info","args":{"type":"DB","number":3}}'
```

Services that only read are always there:

| Method | Arguments | Outputs |
|---|---|---|
| `get_clock` | — | `time`: the PLC's clock, `YYYY-MM-DDThh:mm:ss.mmm` |
| `read_szl` | `id`, `index` (0) | `id`, `index`, `data`: the system status list, base64 |
| `szl_list` | — | `ids`: the system status lists the CPU has |
| `list_blocks` | `type` (optional: OB, DB, SDB, FC, SFC, FB, SFB) | without `type`: `counts` per block type; with it: `numbers` |
| `block_info` | `type`, `number` | `block`: sizes, language, author, family, name, version, checksum, dates |
| `upload_block` | `type`, `number`, `full` (false) | `data`: the MC7 code (or with `full`, the whole block image as `download_block` takes it), base64 |
| `db_get` | `db` | `size`, `data`: the whole data block, base64 |
| `get_protection` | — | `protection`: the protection level, key switch and mode settings |
| `get_cp_info` | — | `cp`: PDU size, connections, MPI and bus rate |
| `set_session_password`, `clear_session_password` | `password` / — | — |

Services that change the PLC need `allow_plc_control` and are logged:

| Method | Arguments | What it does |
|---|---|---|
| `set_clock` | `time`: `"now"` (the gateway's local time) or `YYYY-MM-DDThh:mm:ss[.mmm]`, 1990 to 2089 | Sets the PLC's clock |
| `plc_stop`, `plc_hot_start`, `plc_cold_start` | — | Stop or start the CPU. A CPU already in that state answers with `already: true` |
| `copy_ram_to_rom`, `compress` | `timeout_ms` (60000) | Copy the program to load memory; compress the memory |
| `download_block` | `data` (a block image, base64), `number` (optional: under another number) | Downloads and inserts the block |
| `delete_block` | `type`, `number` | Deletes the block |
| `db_fill` | `db`, `value` (0) | Fills a data block with one byte value |
| `exchange` | `pdu`: an S7 PDU (starting 0x32), base64 | Sends it as it is; `reply`: the answer, base64 |

A bad argument answers 422 with `/args/<name>`, a service the PLC refuses 502 `method_failed`, a
lost connection reconnects as for reads.

### Errors and quality

| Situation | Result |
|---|---|
| The address is outside the data block, or the data block does not exist | That value is `bad`, with the reason. |
| PUT/GET is disabled, or the data block is optimized | That value is `bad`: "enable Permit access with PUT/GET communication and turn off optimized block access…". |
| The PLC holds a value the type cannot represent (bad BCD, an invalid date) | That value is `bad`. |
| The CPU is in STOP | The connector is `degraded`. Values are `uncertain` (`UncertainLastUsableValue`): the process image is frozen. |
| No reply within `timeout_ms`, connection reset, or a reply that does not match its request | The connection is closed and opened again with backoff. Route targets become `uncertain`, or what the route's `source_loss` says. |

Every reply is checked against its request before a byte of it is used: PDU reference, function,
item count, return codes, transport sizes, and lengths against what was asked and against what
arrived. A late reply (one whose request was given up) is dropped, never taken for another. Still,
after a timeout or a reply that fails a check, the connector reconnects instead of carrying on:
a PLC that answers wrong is not trusted to be in step.

### PLC settings (TIA Portal, S7-1200/1500)

1. Open the CPU properties, then **Protection & Security → Connection mechanisms**. Tick
   **Permit access with PUT/GET communication from remote partner**.
2. For each data block to read, open **Properties → Attributes** and clear **Optimized block access**.
   Then compile and download. The offsets are in the block's **Offset** column.
3. Give the gateway a protection level that allows reading. To write, it needs a level that
   allows writing.

## The `s7plus` connector

```json
{"id": "line1", "kind": "s7plus", "config": {"host": "192.168.0.11", "tls": true, "password": "${PLC_PASSWORD}"}}
```

S7-1200 and S7-1500 over S7CommPlus, the protocol TIA Portal and HMIs use. The gateway reads and
writes **symbols** of optimized data blocks, so the PLC project needs no PUT/GET and no fixed byte
offsets. This is an own C implementation. Siemens does not document the protocol, so the
implementation follows the open-source analyses of it.

| Key | Default | Meaning |
|---|---|---|
| `host` | — | The CPU. |
| `port` | 102 | ISO-on-TCP port. |
| `tls` | `auto` | TLS 1.3 inside the ISO-on-TCP connection, as TIA Portal does it. S7-1500 from firmware V2.9 and S7-1200 from V4.5 support it. `auto` tries TLS and goes on in clear when the PLC does not offer it; with a `password` set, it never goes on in clear. `true` requires TLS; `false` never uses it. |
| `password` | — | Password of the CPU's access level (protection), sent over TLS only. Masked in the API. |
| `timeout_ms` | 2000 | Timeout for connect, send and reply. Loading the type information may take five times this. |
| `poll_interval_ms` | 1000 | Poll interval of the routes and bridges from this connector that set none. |
| `quarantine_s` | 60 | How long an address the device refuses is left out of the polls; doubles up to an hour. 0: never. See [Addresses a device refuses](connectors.md#addresses-a-device-refuses). |
| `max_queue` | 0 | Writes held while reconnecting; with 0 they fail with 503. |

### Addresses

Write symbols the way TIA Portal writes them: `<data block>.<member>`, followed by more members or
array indexes.

- `"Data".temperature`, or without quotes: `Data.temperature`
- `"Motor_DB".speed[2]`: an array element. The index uses the array's own lower bound.
- `Recipe.steps[1,3].time`: a member of a multi-dimensional array of structs
- `"My DB"."set.point"`: quotes are needed around names with spaces, `.`, `[`, `]` or `"`. Write
  a quote inside a name as `""`.

Names are matched exactly first, then without regard to case.

Types:
- Bool, Byte, Word, DWord, LWord;
- SInt, USInt, Int, UInt, DInt, UDInt, LInt, ULInt;
- Real, LReal;
- Char, WChar, String, WString;
- Time, LTime, Date, TOD, LTOD, DT, LDT, DTL.

A DTL reads and writes as one timestamp.

**Whole structs and arrays** read as one JSON value. This works for reads, routes (to a `json`
tag) and bridge points with `datatype: json`:

| Address | Value |
|---|---|
| `"Data".motor` (a struct) | `{"rpm": 1500, "on": false}` |
| `"Data".levels` (`Array[1..3] of Int`) | `[7, 8, 9]` |
| `"Data".grid` (`Array[0..1, 1..3] of Int`) | `[[1, 2, 3], [4, 5, 6]]`: one level per dimension, in declared order |
| `"Data".pumps` (`Array[1..2] of` a struct) | `[{"rpm": 100, "on": false}, {"rpm": 200, "on": true}]` |

- The connector takes the layout from the catalog in memory and reads all members and elements in
  the same batched requests as single symbols.
- If one part is `bad`, the whole value is `bad`. Its detail names the part and the reason.
- At most 2000 values fit in one struct or array. Read a larger one in parts, by member or
  element.
- Writes take single members and elements. A whole struct or array is refused with 422.

### How it works

- **Connecting.** When it connects, the connector loads the PLC's type information: the data
  blocks, their types and the ids of their members. Symbols are resolved against it and cached.
  - An unknown name reloads the catalog, at most every 30 s. A download from TIA Portal is then
    picked up without a reconnect. While reloads find nothing new, the wait doubles up to
    10 minutes, so a misspelt symbol does not hold up the polling of a big PLC.
- **Reads are batched:** at most 50 symbols or 900 bytes per request. A symbol the PLC does not
  have, or refuses, makes only that value `bad`. A request the PLC refuses as a whole is retried
  symbol by symbol.
- **Browse** lists:
  - at the root: the data blocks;
  - below a data block: its members;
  - below an array: its elements (the first 10,000).

  Each item carries its datatype. Browse is answered from the loaded catalog, without a request
  to the PLC.
- **Describe** returns the symbol's type and datatype, the data block, and whether TLS is in use.
- **Errors.** A timeout, a broken connection or a malformed reply closes the connection, and it is
  reconnected with backoff. These fail at once, with no retries:
  - a refused password;
  - a PLC that needs the legacy authentication (below).

### Limits

- **Legacy authentication.** PLCs that protect access without TLS use the older session-key
  authentication. The connector does not support it, and says so when it connects. Turn on TLS
  ("secure PG/HMI communication") in TIA Portal, or use the `s7` kind with PUT/GET.
- **The PLC certificate is not verified.** TIA projects sign it themselves, and there is nothing
  to check it against. Treat the TLS as protection against eavesdropping, not as proof of the
  PLC's identity.
- **Not supported:** alarms, subscriptions, block upload, I/Q/M symbols and system types. Routes
  and bridges poll.
- **Tested only against an emulator.** The connector is tested against the `s7commplus`
  emulator, in clear and over TLS. A real S7-1200/1500 has not been tested yet.
  - Password legitimation is covered by unit tests only.
  - The date and time types are covered by unit tests only.

  Please report what you see on real hardware.

### PLC settings (TIA Portal)

- **Protection & Security → Connection mechanisms.** PUT/GET is **not** needed.
- **TLS.** For TLS, the CPU needs a PLC communication certificate. Use firmware S7-1500 ≥ V2.9 or
  S7-1200 ≥ V4.5, with "secure PG/HMI communication".
- **Access level.** If the CPU has access protection, give the gateway the password of a level that
  allows reading. To write, the level must allow writing.

## The `s7-to-opcua` and `s7plus-to-opcua` bridges

This bridge declares a list of S7 points and turns each one into an OPC UA variable. It behaves like
[`modbus-to-opcua`](bridges.md#modbus-to-opcua), but it is a separate module with its own code, as
every connector and bridge is: one batched read per poll, an optional linear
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

Points can have rates of their own: see [Poll rates](bridges.md#poll-rates).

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

`s7plus-to-opcua` works the same way with symbols as addresses. A symbol's type is only known
once the gateway is connected to the PLC, so a point's `datatype` defaults to `double`. Set it for
points that are not numbers, such as `bool`, `string` or `datetime`. Which writes the PLC accepts
is up to the PLC.

<!-- example: s7plus-to-opcua -->
```json
{
  "id": "line1-symbols",
  "type": "s7plus-to-opcua",
  "source": {
    "connector": "line1",
    "points": [
      {"name": "Oven/Temp", "address": "\"Oven_DB\".actualTemp", "unit": "°C"},
      {"name": "Oven/Setpoint", "address": "\"Oven_DB\".setTemp", "unit": "°C", "writable": true},
      {"name": "Oven/On", "address": "\"Oven_DB\".heating", "datatype": "bool"},
      {"name": "Conveyor/Speed", "address": "\"Conveyor\".speed[1]", "datatype": "int16", "scale": 0.1}
    ]
  },
  "target": {"root": "S7"}
}
```

### Structs, arrays and UDTs in OPC UA

A whole struct, array or UDT becomes **one OPC UA variable of DataType `String`**. Its value is
the JSON text, such as `{"speed":21.5,"running":true,…}`.

- In `s7-to-opcua`, a point with an array or UDT address gets `datatype: json` by itself. In
  `s7plus-to-opcua`, and on route target tags, set `datatype: json`.
- Clients see one consistent snapshot: all members come from the same read. Every change of any
  member publishes the whole value again.
- The JSON passes unchanged to MQTT (`opcua-to-mqtt`) and the REST and WebSocket APIs. There it
  is a real JSON object, not a string.

A generic OPC UA client (UaExpert, a SCADA, a historian) cannot browse into a JSON string or
trend one member of it. For those clients, set **`expand: true`** on the point. The point then
becomes a folder with one typed variable per member:

```json
"points": [
  {"name": "Motor1", "address": "DB10.DBB0:UDT_Motor", "expand": true, "writable": true},
  {"name": "Speeds", "address": "DB10.DBB100:real[4]", "expand": true}
]
```

```text
S7/press1/Motor1/speed     Float
S7/press1/Motor1/running   Boolean
S7/press1/Motor1/fault     Boolean
S7/press1/Motor1/count     Int16
S7/press1/Motor1/name      String
S7/press1/Motor1/axis/pos  Double      (nested UDT: one folder per level)
S7/press1/Speeds/0 … /3    Float       (array elements; grid[0,1] -> grid/0/1)
```

- Each member is read at its own absolute address. Neighbouring members join the same batched
  ranges, so the read costs the same as the JSON form.
- With `writable: true`, each member can be written from OPC UA on its own. Inputs cannot be
  writable.
- `description` applies to every member. `unit`, `eu_range` and `datatype` do not: the types come
  from the layout.
- `scale` and `offset` cannot be combined with `expand`.
- In `s7-to-opcua`, the members come from the connector's UDT layouts, so no PLC connection is
  needed. They follow changes made through `PUT /connectors/{id}/udts/…`. A member that a new
  layout drops turns bad, then goes away.
- In `s7plus-to-opcua`, the members and their types come from the PLC, by browsing the connector
  once it is connected. They are browsed again after every reconnect, so a download from TIA
  Portal is picked up. Until the first connection, the point has no variables.
- At most 10,000 members per point; the bridge warns about the rest.

You can also pick single members by hand. **Describe** of a UDT address lists every member with
its absolute address and type. Copy them into the points:

```json
"points": [
  {"name": "Motor1/Speed",   "address": "DB10.DBB0:real", "unit": "rpm"},
  {"name": "Motor1/Running", "address": "DB10.DBX4.0"},
  {"name": "Motor1/Fault",   "address": "DB10.DBX4.1"},
  {"name": "Motor1/Count",   "address": "DB10.DBB6:int"}
]
```

The points sit next to each other, so the batched read still fetches them in one range. The JSON
value and the member variables can run side by side: the JSON for MQTT and applications, the
member variables for OPC UA clients.

## From the PLC to MQTT

The S7 points are ordinary OPC UA variables. An OPC UA client can browse, read and subscribe to them
under `Objects/Hub/S7/<connector>/…` in the namespace `urn:opcua-server:hub`. Tags fed by
[routes](rest-api.md#routes) appear under their own names in the same folder tree.

To get them onto MQTT as well, add an [`opcua-to-mqtt`](bridges.md#opcua-to-mqtt) bridge. Use the
server itself (`local`) as its source and the `S7` folder as its root:

<!-- example: s7-to-mqtt -->
```json
{
  "id": "s7-uns",
  "type": "opcua-to-mqtt",
  "source": {"connector": "local", "roots": ["nsu=urn:opcua-server:hub;s=folder:S7"]},
  "target": {"connector": "broker1", "prefix": "acme/plant1", "retain": true}
}
```

The point `Barrel/Zone1/Temp` of the connector `press1` is then published on
`acme/plant1/S7/press1/Barrel/Zone1/Temp` as `{"value": 21.5, "quality": "good", "timestamp": …}`.
Its unit and datatype go to `…/$meta`.

How the values flow:

1. The connector reads the PLC every `poll_interval_ms`. S7comm and S7CommPlus have no subscriptions,
   so polling is the only way.
2. A changed value updates the OPC UA variable. OPC UA subscriptions get a data change
   notification, with the PLC timestamp and quality.
3. The bridge publishes each change on MQTT. A value that does not change is not sent again. With
   `retain: true` the broker keeps the last value for new subscribers. A quality change, such as
   CPU STOP or a lost connection, is published as well.

The end-to-end test covers this chain: it changes a value in the emulated PLC and checks that the
new value is published on MQTT.

## Large PLCs

A big S7-1500 program can have 100,000 symbols and more. The connectors keep listing them fast and
keep the polling going:

- **One request for the `s7` root.** Browse lists all data blocks with a single request. A
  block's size costs a request of its own, so it is only in `describe` (`db_size`).
- **The `s7plus` catalog is loaded once per connection.** Browse and symbol lookups use it in
  memory. Reloads are rare (see [How it works](#how-it-works)).
- **Browse pages.** `GET /connectors/{id}/browse` returns at most `limit` items (default 1000,
  at most 10,000), starting at `offset`, plus `total` and `next_offset`. The `s7plus` connector
  builds only the items of the page, so a data block with 50,000 members answers as fast as a
  small one.
- **Browse filters.** `filter` keeps the items whose name contains the text, ignoring case, so
  a client can search instead of listing everything.
- **Other connectors and the OPC UA server are not affected.** Each connector has its own
  thread. A browse holds up the polling of its own PLC only for as long as it takes.

```bash
# the first 1000 members of a data block, then the next page
curl -s "$HUB/api/v1/connectors/line1/browse?node=%22Oven_DB%22" -H "$AUTH"
curl -s "$HUB/api/v1/connectors/line1/browse?node=%22Oven_DB%22&offset=1000" -H "$AUTH"
# search the data blocks
curl -s "$HUB/api/v1/connectors/line1/browse?filter=oven" -H "$AUTH"
```

Measured against an emulated S7-1500 on the same machine, with the gateway build from this
repository:

| Program | Catalog loaded | Browse root | Browse one data block |
|---|---|---|---|
| 500 data blocks with 200 members each (100,000 symbols, 2.3 MB of type information) | 58 ms | 8 ms | 8 ms |
| 2 data blocks with 50,000 members each | under 130 ms | 7 ms | a page of 1000 in 10 ms, a search over all 50,000 in 11 ms (before paging: 7.6 MB in 131 ms) |

A real PLC sends the type information more slowly than the emulator: expect a few seconds when
connecting to a big program.

## Testing without a PLC

The end-to-end suite (`server/tests/test_e2e.c`) has two Siemens scenarios:

- `test_s7plus` runs the S7CommPlus emulator of the `s7commplus` Python package, driven by
  `server/connectors/s7plus/tests/s7plus_emulator.py`. It runs once in clear and once over TLS with a
  self-signed certificate. Set `S7PLUS_PYTHON` to a Python that has the package.
- `test_s7` runs a snap7 server as an emulated CPU, with data blocks, I/Q/M areas and the
  RUN/STOP state. It covers batching and per-address errors, bit, string and DTL encoding, CPU
  STOP, and loss of the PLC with reconnection. snap7 is an independent S7 implementation here:
  the connector itself does not use it.

Both scenarios also run the bridges. Without snap7 or the emulator, the scenario is skipped.

To build snap7 for the tests: `ci/build-snap7.sh /opt/snap7`, then set
`OPCUA_SNAP7_LIB=/opt/snap7/lib/libsnap7.so.1` for `test_e2e`.

### The S7comm client

The `s7` connector speaks S7comm itself (`server/connectors/s7/src/gw_s7comm*.c`, no library): ISO-on-TCP
(RFC 1006 and COTP class 0), setup communication, read and write var (also many items in one
request), and every client service snap7 has: system status lists, CPU and CP information,
protection, the clock, the session password, block lists and block info, upload, download and
delete of blocks, whole data blocks, start, stop, copy RAM to ROM, compress and raw PDUs. Earlier
versions used snap7 (LGPL-3.0), loaded at run time; `OPCUA_SNAP7_LIB` is no longer read by the
server. What snap7 has and this client has not: the asynchronous calls (the connector runs each
client on its own thread, so it needs none) and the server and partner roles (a gateway is a
client; snap7's server stays as the test peer).

- **Safe with any peer.** No length from the network is used before it is checked against the
  request and the bytes received. The parsers have a libFuzzer target (`fuzz_s7comm`) that also
  drives the whole client over a socket pair, and unit tests on exact bytes.
- **Faster.** Reads and the parts of large writes are pipelined up to the parallel jobs the CPU
  grants, where snap7 sent one request at a time and waited between them. Measured against a
  snap7 server, CPU grants 8 jobs, median of each operation (both clients on one machine):

  | Operation | Local: snap7 | Local: own | 1 ms each way: snap7 | 1 ms each way: own |
  |---|---|---|---|---|
  | Read 8 bytes | 1.11 ms | 0.037 ms | 3.30 ms | 2.39 ms |
  | Read 200 ranges | 11.1 ms | 0.16 ms | 33.4 ms | 4.9 ms |
  | Read 60 KB | 71 ms | 0.81 ms | 210 ms | 18.6 ms |
  | Write 8 KB | 9.9 ms | 0.13 ms | 29.5 ms | 4.7 ms |

  CPU time per operation was 2 to 10 times lower. How much a real CPU gains depends on the jobs
  it grants; an S7-300 with 1 job gains only the lower overhead.
- **Safer than snap7.** snap7 copies as many bytes as a reply claims into the caller's buffer
  (read, multi-read, SZL, block list), so a faulty or hostile peer can write past it; earlier
  versions of this project had to patch snap7 for that. The block services have more of the
  same: an upload copies each slice without checking the room left, block info reads 70 bytes of
  a reply after checking 40, word fields are read as double words, and a block image shorter than
  its 56-byte footer is read before its start. This client checks each of them, and the fuzz
  target drives every service with a valid request and a hostile reply.
- **Leaner.** About 15 KB of machine code, no run-time loading, nothing extra in the image.

### Source files

`s7` and `s7plus` are two separate [connector modules](connector-modules.md), `server/connectors/s7` and
`server/connectors/s7plus`, and share no code. No file has more than 500 lines (`ci/module_size.py`). Each group has an
internal header (`*_int.h`) for what its files share; nothing outside the group includes it.

| Files | What |
|---|---|
| `gw_s7.c`, `gw_s7_value.c`, `gw_s7_udt.c`, `gw_s7_scl.c` (`gw_s7.h`) | S7 addresses and types; decoding and encoding values; UDT layouts; the SCL source parser for `.udt` files |
| `gw_s7comm.c`, `gw_s7comm_rw.c`, `gw_s7comm_ud.c`, `gw_s7comm_ctl.c`, `gw_s7comm_blocks.c` (`gw_s7comm.h`) | The S7comm client: connection and framing; read and write var, raw PDUs; user data (SZL, CPU, password); start, stop, clock, protection; block lists, info, upload, download, delete |
| `gw_kind_s7.c`, `gw_kind_s7_info.c`, `gw_kind_s7_call.c`, `gw_kind_s7_udts.c` | The `s7` kind: config, connection, reads and writes; browse and describe; the PLC services as methods; UDTs over REST |
| `gw_bridge_s7_in.c` | The `s7-to-opcua` bridge |
| `gw_s7plus.c`, `gw_s7plus_req.c`, `gw_s7plus_resp.c`, `gw_s7plus_types.c`, `gw_s7plus_names.c`, `gw_s7plus_value.c`, `gw_s7plus_plain.c` (`gw_s7plus.h`) | The S7CommPlus codec: encoding primitives and PValues; frames and requests; responses; program and type info; symbol names; values and legitimation; the elementary S7 data types |
| `gw_s7plus_conn.c`, `gw_s7plus_session.c` (`gw_s7plus_conn.h`) | S7CommPlus transport (TCP, COTP, TLS, the frame stream) and the session |
| `gw_kind_s7plus.c`, `gw_kind_s7plus_rw.c`, `gw_kind_s7plus_browse.c` | The `s7plus` kind: config, catalog and symbol resolution; reads and writes; structs as JSON, browse and describe |
| `gw_bridge_s7plus_in.c`, `gw_bridge_s7plus_in_expand.c` | The `s7plus-to-opcua` bridge and its `expand` |

The robustness run (`ci/chaos.sh`) runs both connectors against misbehaving peers: an S7comm
device that answers wrong, short, oversized, late or not at all, and corrupted S7CommPlus replies.
