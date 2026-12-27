# Beckhoff ADS

The gateway talks to Beckhoff TwinCAT controllers over ADS, the protocol of TwinCAT's engineering
tools and HMIs. The `ads` connector kind and the `ads-to-opcua` bridge do this. The gateway has its
own implementation of ADS in C. It needs no TwinCAT installation and no ADS router on the gateway's
machine, so it runs on Linux, in a container or in Kubernetes.

| | |
|---|---|
| Protocol | ADS over AMS/TCP (port 48898); routes over UDP 48899 |
| Controllers | TwinCAT 3 (PLC runtimes on AMS port 851, 852, …) and TwinCAT 2 (port 801) |
| Addressing | symbolic: `MAIN.counter`, `GVL.motor.speed`, `GVL.grid[1,2]`; raw: `ig=0x4020,io=4:DINT` |
| Values | change-driven: the controller sends a value when it changes (device notifications) |
| Types | all IEC 61131-3 elementary types, enums, aliases; structures and arrays as JSON |

**When to use it.** If the controller runs the TwinCAT OPC UA Server (TF6100) and you have the
license, you can connect with the `opcua` kind. ADS needs no license on the controller and
reaches every symbol of the PLC program.

## The `ads` connector

```json
{"id": "line2", "kind": "ads", "config": {
  "host": "192.168.0.30", "ams_net_id": "5.12.34.56.1.1",
  "route": {"username": "Administrator", "password": "${CX_PASSWORD}"}}}
```

| Key | Default | Meaning |
|---|---|---|
| `host` | — | The controller's address. |
| `port` | 48898 | AMS/TCP port of the controller's AMS router. |
| `ams_net_id` | `<host>.1.1` | The controller's AMS NetId. Set it when the NetId differs from the IP address, or when `host` is a name. |
| `ams_port` | 851 | The runtime's AMS port: 851 for the first TwinCAT 3 PLC (852, … for more), 801 for TwinCAT 2. |
| `local_ams_net_id` | `<gateway IP>.1.1` | This gateway's AMS NetId, which the controller's route must name. Give each gateway that talks to the same controller its own NetId. |
| `local_ams_port` | 32905 | This gateway's AMS port. |
| `route` | — | Add a route for this gateway on the controller before connecting, as TwinCAT's *Add Route* dialog does: `username` and `password` of an administrator of the controller, optional `name` (default: this machine's host name), `address` (default: the gateway's IP towards `host`), `temporary`, `port` (48899). The password is masked in the API. |
| `timeout_ms` | 2000 | Connect and reply timeout. A reply that does not come in time ends the connection. |
| `cycle_time_ms` | 100 | How often the controller checks a subscribed variable for a change. `cycle_time_ms` on a route overrides it; `ads_mode: "poll"` on a route polls it instead. |
| `max_delay_ms` | 0 | How long the controller may collect changes before it sends them. |
| `max_notifications` | 500 | Device notifications per connection. Further subscriptions are polled with sum reads. |
| `max_sum` | 500 | Variables per sum request. |
| `poll_interval_ms` | 1000 | Poll interval of polled routes and bridges, and of subscriptions beyond `max_notifications`. |
| `quarantine_s` | 60 | How long an address the device refuses is left out of the polls; doubles up to an hour. 0: never. See [Addresses a device refuses](connectors.md#addresses-a-device-refuses). |
| `state_check_ms` | 2000 | How often the runtime state (RUN, STOP, CONFIG) is checked; 0 never. |
| `max_queue` | 0 | Writes held while reconnecting; with 0 they fail with 503. |

### Routes

A TwinCAT controller only answers AMS peers it has a route for. There are two ways to add one:

- **With `route` in the config.** The gateway sends the *Add Route* request over UDP 48899 before
  each connect, with the credentials given. A failure is logged as a warning. The gateway still
  connects, because the route may already exist.
- **On the controller.** In TwinCAT XAE, under *SYSTEM → Routes → Add Route*, or in
  `TwinCAT\3.1\Target\StaticRoutes.xml`, add a route with the gateway's `local_ams_net_id` and IP
  address.

Each AMS NetId may only be used by one peer of a controller at a time. Two gateways, or the gateway
and an engineering PC, need different NetIds.

### Addresses

| Address | Meaning |
|---|---|
| `MAIN.counter` | A variable of a program |
| `GVL.motor` | A structure, as a JSON object |
| `GVL.motor.speed` | A member of a structure |
| `GVL.levels[3]` | An array element, with the array's own bounds (`ARRAY [1..10]` starts at 1) |
| `GVL.grid[1,2]` | An element of a two-dimensional array |
| `GVL.motors[2].speed` | A member of an element |
| `.bGlobal` | A TwinCAT 2 global |
| `ig=0x4020,io=4:DINT` | An index group and offset with an IEC type, for memory without a symbol |

Symbol names are not case-sensitive, as in TwinCAT.

| PLC type | Value | Tag datatype |
|---|---|---|
| `BOOL` | `true`/`false` | `bool` |
| `SINT`, `INT`, `DINT`, `LINT`, `USINT`, `UINT`, `UDINT`, `ULINT`, `BYTE`, `WORD`, `DWORD`, `LWORD` | number | `int8` … `uint64` |
| `REAL`, `LREAL` | number | `float`, `double` |
| `STRING(n)`, `WSTRING(n)` | text (Windows-1252 and UTF-16 in the PLC) | `string` |
| `TIME`, `TOD` | milliseconds | `uint32` |
| `LTIME`, `LTOD` | milliseconds with fractions | `double` |
| `DATE`, `DT`, `LDATE`, `LDT` | RFC 3339 time | `datetime` |
| an enum, an alias | as its base type | as its base type |
| a structure, an array | JSON object, JSON array (nested per dimension) | `json` |

Writes take elementary values, enums and aliases. A structure is written member by member. Values
out of range for the type, and strings longer than declared, are refused with 422.

### How it works

- **Symbols are loaded once per connection.** The gateway uploads the symbol and datatype tables
  when it connects. Browse and the resolution of whole symbols use them in memory, without a
  request to the PLC. Member and element paths are resolved by the PLC in batches of `max_sum`
  per request, and kept.
- **Subscriptions are device notifications.** Each route registers an ADS notification "on
  change". The controller checks the variable every `cycle_time_ms` and sends it only when it
  changed. Beyond `max_notifications` (and when the controller has no handles left), the
  remaining subscriptions are polled with one sum read per `max_sum` variables and delivered when
  their bytes change.
- **Reads and writes are batched.** A read of many addresses goes out as sum reads of up to
  `max_sum` variables.
- **Online changes.** The gateway watches the symbol version. When a download or online change
  changes it, the connector reconnects, loads the symbols again and registers its subscriptions
  again.
- **Runtime state.** While the PLC is not in RUN the connector is `degraded` and its values are
  `Uncertain`. Subscribed values are sent again with the new quality when the state changes, because
  a stopped PLC sends no notifications.
- **Errors.** An address the PLC does not know is `Bad` with the reason (`symbol not found`). The
  gateway asks the PLC about it again after 30 seconds. A lost connection makes the values
  `UncertainLastUsableValue`, or `Bad` with `source_loss: bad`. The connector then reconnects with
  backoff and adds the route again.

## The `ads-to-opcua` bridge

This bridge declares a list of ADS symbols and turns each one into an OPC UA variable. It is a
module of its own, like every connector and bridge. Unlike the S7 bridges it does not poll: every
point is a subscription on the connector, so the PLC sends a value only when it changes. Points can
have an optional linear `scale`/`offset`, and points with `writable: true` are written back to the
PLC.

<!-- example: ads-to-opcua -->
```json
{
  "id": "line2-symbols",
  "type": "ads-to-opcua",
  "source": {
    "connector": "line2",
    "cycle_time_ms": 50,
    "points": [
      {"name": "Oven/Temp", "address": "GVL.oven.actualTemp", "unit": "°C"},
      {"name": "Oven/Setpoint", "address": "GVL.oven.setTemp", "unit": "°C", "writable": true},
      {"name": "Oven/On", "address": "GVL.oven.heating", "datatype": "bool"},
      {"name": "Conveyor/Speed", "address": "MAIN.speeds[1]", "datatype": "int16", "scale": 0.1},
      {"name": "Recipe", "address": "MAIN.recipe", "datatype": "string", "writable": true}
    ]
  },
  "target": {"root": "ADS"},
  "options": {"deadband": {"absolute": 0.1}}
}
```

Points can have rates of their own: see [Poll rates](bridges.md#poll-rates).

- **Datatype.** The bridge is configured before the PLC is reached, so a point's `datatype`
  defaults to `double`. Set it for points that are not numbers: `bool`, `string`, `datetime`,
  `json` for a structure.
- **`source.mode`.** `notification` (the default) or `poll`, which reads the points cyclically
  with sum reads at the connector's `poll_interval_ms`.
- **Writes.** A write to a scaled point is transformed back and rounded for integer types. The new
  value comes back as a notification.
- **Quality** follows the connector: `Uncertain` while the PLC is not in RUN,
  `UncertainLastUsableValue` while reconnecting, `Bad` for a symbol the PLC does not know.

### Structures and arrays as variables (`expand`)

Without options, a structure or array symbol is one `json` variable. With `expand: true` the point
becomes a folder of typed variables instead, one per member, each its own device notification:

```json
{"name": "Motor", "address": "GVL.motor", "expand": true, "writable": true},
{"name": "Grid", "address": "GVL.grid", "expand": true},
{"name": "Motors", "address": "GVL.motors", "expand": true}
```

| Symbol | Variables |
|---|---|
| `GVL.motor : ST_Motor` (`speed REAL`, `running BOOL`, `name STRING(20)`) | `Motor/speed` (Float), `Motor/running` (Boolean), `Motor/name` (String) |
| `GVL.grid : ARRAY [0..1,0..2] OF REAL` | `Grid/0/0` … `Grid/1/2` |
| `GVL.motors : ARRAY [1..2] OF ST_Motor` | `Motors/1/speed`, `Motors/1/running`, … `Motors/2/name` |

- **Members come from the PLC.** The bridge browses the connector (its symbol and datatype tables,
  already in memory) once the connector is connected, down to the leaves of nested structures
  and arrays. Until then the point has no variables.
- **Online changes.** A new symbol version makes the connector reconnect and load the tables
  again; the bridge then browses again. Members that are gone are deleted, new ones are added,
  and a member whose type changed is subscribed again with its new type.
- **Writable** applies to every member: a write goes to that member only.
- **Not with** `scale`/`offset`, or with a raw `ig=…` address (it has no members to browse).
  `datatype`, `unit` and `eu_range` of the point are ignored: each member takes its own type.
- **Limits.** At most 10,000 members per bridge; the bridge warns and leaves the rest out.

The variables appear under `Objects/Hub/ADS/<connector>/…` in the namespace
`urn:opcua-server:hub`. To publish them on MQTT, add an
[`opcua-to-mqtt`](bridges.md#opcua-to-mqtt) bridge with the root
`nsu=urn:opcua-server:hub;s=folder:ADS`, as for [Siemens S7](siemens-s7.md#from-the-plc-to-mqtt).

## Robustness

The connector reads frames from the network with lengths it checks against what it received:
AMS/TCP and AMS lengths, read results, notification stamps and samples, and the symbol and
datatype tables. The codec is fuzzed (`ci/fuzz.sh ads`), and the chaos run
(`ci/chaos.sh`) puts two misbehaving PLCs in front of the connector under the sanitizers:

- a proxy in front of the ADS emulator that corrupts the PLC's answers: lengths that lie, error
  codes, answers to nobody, truncated, split and duplicated frames, corrupted symbol tables,
  stalls and resets. Each connection gets its own share of corrupted frames, so some run long
  enough to subscribe and expand. Online changes, STOP/RUN and restarts of the PLC happen at
  the same time;
- a PLC that answers every request with random frames.

A connection that breaks makes the connector reconnect, including one that breaks while the
connector is still starting.

## Large programs

A TwinCAT program can have 100,000 symbols and more. Browsing them keeps the OPC UA server and the
other connectors responsive:

- **The symbol table is in memory.** Browse answers from it without a request to the PLC. The
  root lists the namespaces (`MAIN`, `GVL`, …), and a namespace lists its symbols. A structure lists
  its members and an array its elements.
- **Browse pages and filters** as for every connector: `limit` (default 1000, at most 10,000),
  `offset`, `total`, `next_offset`, and `filter` (case-insensitive substring). Only the items of
  the requested page are built.
- **Each connector has its own thread.** A browse or a symbol upload never blocks the OPC UA
  server or another PLC.

```bash
# the namespaces, then the first 1000 symbols of GVL, then a search
curl -s "$HUB/api/v1/connectors/line2/browse" -H "$AUTH"
curl -s "$HUB/api/v1/connectors/line2/browse?node=GVL" -H "$AUTH"
curl -s "$HUB/api/v1/connectors/line2/browse?node=GVL&filter=temp" -H "$AUTH"
```

Measured against the emulator on the same machine, with 100,014 symbols in one namespace:

| Step | Time |
|---|---|
| Upload and index of the symbol and datatype tables when connecting | 124 ms |
| Browse the root | 3 ms |
| Browse a page of 1000 symbols (also at offset 99,000) | 6 ms |
| Browse with a filter over all 100,000 symbols | 5 ms |
| Browse a page of 10,000 symbols | 29 ms |
| Read 1000 symbols (two sum requests) | 22 ms the first time, then 5.5 ms |

A real controller sends a large symbol table more slowly than the emulator, so expect a second or
two when connecting to a big program.

## Testing without a controller

`server/connectors/ads/tests/ads_emulator.py` emulates a TwinCAT 3 runtime with the Python standard
library only. It supports:

- the symbol and datatype upload, reads, writes and sum commands;
- device notifications over TCP;
- the RUN/STOP state and online changes (a new symbol version);
- route registration over UDP.

The end-to-end scenario `test_ads` in `server/tests/test_e2e.c` covers:

- all value types;
- structures and arrays;
- notifications and polling beyond the notification limit;
- writes and the bridge;
- the chain PLC → OPC UA → MQTT;
- STOP, online changes, and loss of the controller with reconnection.

To try the connector by hand:

```bash
python3 server/connectors/ads/tests/ads_emulator.py 48898 /tmp/ads --udp 48899
# with 100,000 extra symbols in the namespace Big:
python3 server/connectors/ads/tests/ads_emulator.py 48898 /tmp/ads --bulk Big 100000
```
