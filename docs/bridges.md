# Protocol bridges

A **bridge** mirrors a whole part of one protocol into another and keeps it in sync: a folder of
OPC UA variables as an MQTT topic tree, an MQTT topic tree as OPC UA nodes, Sparkplug B edge nodes
as OPC UA nodes, OPC UA variables as Sparkplug B metrics, either direction over WebSocket, or a list of
Modbus registers as OPC UA variables. Routes connect single values; a bridge
discovers its items by itself and follows when items appear or go away.

| Type | Source | Target | Items come from |
|---|---|---|---|
| `opcua-to-mqtt` | `opcua` connector (also `local`) | `mqtt` connector | Browsing below `roots` |
| `mqtt-to-opcua` | `mqtt` connector | the hub's server (tags), or a remote `opcua` connector with `map` | Messages on `topics` (retained ones included) |
| `sparkplug-to-opcua` | `sparkplug` connector, role `host`/`both` | the hub's server (tags) | NBIRTH/DBIRTH certificates |
| `opcua-to-sparkplug` | `opcua` connector (also `local`) | `sparkplug` connector, role `edge`/`both` | Browsing below `roots` |
| `opcua-to-websocket` | `opcua` connector (also `local`) | `websocket` connector | Browsing below `roots` |
| `websocket-to-opcua` | `websocket` connector | the hub's server (tags), or a remote `opcua` connector with `map` | Messages on `topics` |
| `modbus-to-opcua` | `modbus` connector | the hub's server (tags) | The declared `points` (Modbus cannot be browsed) |
| `s7-to-opcua`, `s7plus-to-opcua` | `s7` / `s7plus` connector | the hub's server (tags) | The declared `points`, as for Modbus; `expand: true` makes a struct, UDT or array point one variable per member; see [Siemens S7](siemens-s7.md#structs-arrays-and-udts-in-opc-ua) |
| `ads-to-opcua` | `ads` connector | the hub's server (tags) | The declared `points`, on change by ADS device notifications; structures and arrays as one variable per member with `expand`; see [Beckhoff ADS](beckhoff-ads.md#the-ads-to-opcua-bridge) |
| `fins-to-opcua` | `fins` connector | the hub's server (tags) | The declared `points` of an Omron PLC, polled with one batched read, with `scale`/`offset` and write-back; see [Omron FINS](omron-fins.md#the-fins-to-opcua-bridge) |
| `melsec-to-opcua` | `melsec` connector | the hub's server (tags) | The declared `points` of a Mitsubishi PLC, polled with one batched read, with `scale`/`offset` and write-back; see [Mitsubishi MELSEC](mitsubishi-melsec.md#the-melsec-to-opcua-bridge) |
| `keyence-to-opcua` | `keyence` connector | the hub's server (tags) | The declared `points` of a Keyence KV, polled with batched reads, with `scale`/`offset` and write-back; see [Keyence KV](keyence-kv.md#the-keyence-to-opcua-bridge) |
| `panasonic-to-opcua` | `panasonic` connector | the hub's server (tags) | The declared `points` of a Panasonic FP, polled with batched reads, with `scale`/`offset` and write-back; see [Panasonic FP](panasonic-fp.md#the-panasonic-to-opcua-bridge) |
| `saia-to-opcua` | `saia` connector | the hub's server (tags) | The declared `points` of a Saia PCD, polled with batched reads, with `scale`/`offset` and write-back; see [Saia PCD](saia-pcd.md#the-saia-to-opcua-bridge) |
| `unitronics-to-opcua` | `unitronics` connector | the hub's server (tags) | The declared `points` of a Unitronics PLC, polled with batched reads, with `scale`/`offset` and write-back; see [Unitronics](unitronics.md#the-unitronics-to-opcua-bridge) |
| `bacnet-to-opcua` | `bacnet` connector | the hub's server (tags) | The declared `points` of a BACnet device (objects and properties), polled with ReadPropertyMultiple, with `scale`/`offset` and write-back at a priority; see [BACnet/IP](bacnet.md#the-bacnet-to-opcua-bridge) |
| `pccc-to-opcua` | `pccc` connector | the hub's server (tags) | The declared `points` of an SLC 500 or MicroLogix (data file elements, timer, counter and control members, bits), polled with batched typed reads, with `scale`/`offset` and write-back; see [Allen-Bradley SLC 500 / MicroLogix](allen-bradley-pccc.md#the-pccc-to-opcua-bridge) |
| `cip-to-opcua` | `cip` connector | the hub's server (tags) | The declared `points` of a Logix controller (tags, members, elements, bits), polled with one read packed into Multiple Service Packets, with `scale`/`offset` and write-back; see [Allen-Bradley / EtherNet/IP](allen-bradley-cip.md#the-cip-to-opcua-bridge) |

[protocols.md](protocols.md) shows which protocol pairs these cover; [methods.md](methods.md)
describes method calls over every bridge in detail.

Bridges are configured in `hub.bridges[]` of the config file or through the API
(`/api/v1/bridges`, see [rest-api.md](rest-api.md)). Their connectors must exist first.

## Concepts

**Items.** Every bridged variable, topic or metric is an item with a *source name* and a *target
name*. Source names are what `include`, `exclude` and `write_back.allow` globs match (`*` also
matches across `/`):

| Type | Source name |
|---|---|
| `opcua-to-mqtt`, `opcua-to-websocket`, `opcua-to-sparkplug` | Browse path including the root's BrowseName, e.g. `Demo/Sine` |
| `mqtt-to-opcua`, `websocket-to-opcua` | The topic (channel), e.g. `acme/plant1/l1/speed` |
| `sparkplug-to-opcua` | `{group}/{node}[/{device}]/{metric}`, e.g. `G1/E1/D1/Motor/Speed` |

`GET /api/v1/bridges/{id}/items` lists items (paginated, with `prefix`), with their target name,
state, forwarded count, last value and metadata (`$meta`).

**Discovery and removal.** Browsing bridges rescan every `options.rescan_interval_s` (default 300,
0 = only on demand) and when the source reports a model change; a bridge reading the hub's own
server (`local`) also rescans when tags are created or deleted. `POST /bridges/{id}/resync` forces a
rescan. An item that disappears is first marked bad and removed after `options.remove_grace_s`
(default 60); if it comes back within the grace period it is kept. MQTT topics cannot be listed, so
`mqtt-to-opcua` keeps silent topics unless `options.expire_silent` is true. At most
`options.max_items` (default 10000) items are bridged; further ones are counted in `items_skipped`
and the bridge is `degraded` until there is room.

**State and statistics.** `GET /bridges/{id}` shows `state` (`starting`, `running`, `degraded`,
`stopped`, `failed`) with a `reason`, the counters `items`, `items_skipped`, `forwarded`, `dropped`,
`writes_forwarded`, `writes_rejected`, the time of the last rescan, and the last 20 warnings
(`max_items`, `name_collision`, `write_failed`, `write_rejected`, `forward_failed`, ...). State
changes and warnings are also sent as `bridge` events on `GET /api/v1/stream`. A bridge is
`degraded` while one of its connectors is not running.

**Data path.** Each item has its own pipeline: `options.deadband` (`absolute` or `percent`) drops
small changes of numeric values, and `options.min_interval_ms` limits the rate (the latest value
wins). Values keep their quality and source timestamp end to end.

## Name mapping

A bridge expands its `target.name_template`, then cleans every segment for the target, then
resolves collisions:

| Target | Allowed in a segment | Replaced by `_` |
|---|---|---|
| MQTT topic | everything except | `+`, `#`, NUL |
| Sparkplug id/metric | everything except | `/` inside a segment, `+`, `#` |
| Tag (OPC UA node) | `A-Z a-z 0-9 _ -` | everything else |

For tags the original names are kept as BrowseName/DisplayName (the tag's `display_path`), so
`Line 1/Temp#1` becomes the tag `Line_1/Temp_1` and still shows as `Line 1` / `Temp#1` in OPC UA
clients, and the Sparkplug metric `Node Control/Rebirth` becomes the node `Node_Control/Rebirth`
in a folder shown as `Node Control`.

When two items map to the same name, the one whose source name sorts first keeps it and the others
get `_2`, `_3`, ... A `name_collision` warning names them. Suffixes are remembered in the hub state
file, so an item keeps its name after a restart even if items show up in another order.

Placeholders per type:

| Type | Default template | Placeholders |
|---|---|---|
| `opcua-to-mqtt`, `opcua-to-websocket` | `{prefix}/{path}` | `prefix`, `path`, `root`, `rel` (path below the root), `name` (last segment) |
| `mqtt-to-opcua`, `websocket-to-opcua` | `{root}/{topic}` | `root`, `topic` |
| `sparkplug-to-opcua` | `{root}/{group}/{node}/{device}/{metric}` | `root`, `group`, `node`, `device` (empty for node metrics), `metric`, `uns` (the edge's UNS path from the [edge registry](edge-fleet.md); `<target.unregistered>/<group>/<node>` for nodes it does not know, default `Unregistered`) |

## Tag ownership

Bridges into OPC UA create **bridge-owned tags** (`origin: bridge:<id>`). They cannot be changed or
deleted through `/tags` (`409 managed_by_bridge`) and are not saved in the state file: the bridge
recreates them. Deleting the bridge deletes its tags; replacing it (`PUT`) starts from scratch.
Deleting a connector that a bridge uses is refused (`409 in_use`) unless `?cascade=true`.

## Write-back

`options.write_back` turns on writes in the reverse direction:

```json
{"write_back": {"enabled": true, "allow": ["*/Setpoint", "*/cmd/*"], "timeout_ms": 5000}}
```

Only items whose source name matches `allow` are writable; others stay read-only (for bridges into
OPC UA their nodes have no write access, so clients get `BadUserAccessDenied`).

**Into OPC UA, writes are asynchronous.** When an OPC UA client writes a bridge-owned node the
server accepts the write at once (Good) and the bridge then delivers it: `mqtt-to-opcua` publishes
to the topic (or `<topic>/set` with `topic_suffix: "/set"`) with retain off; `sparkplug-to-opcua`
sends an NCMD/DCMD with the metric's name, alias and datatype. If delivery fails or is not
confirmed within `timeout_ms` (broker down, edge node offline, ...) the node is **restored** to its
last value from the source and a `write_failed` warning is recorded. Clients that need to know
whether a command arrived should read the value back. Sparkplug commands are confirmations of
*sending*: the actual value arrives later in DATA. With `"confirm": true` (`sparkplug-to-opcua`)
a write completes only when DATA brings the written metric back; if none arrives within
`timeout_ms`, the write fails and the node is restored.

For bridges from PLCs and other devices (`writable: true` on a point) the connector's
[write policy](plc-writes.md) decides as well. A writable point it forbids is a read-only node, with
a `read_only` warning in the bridge; a value outside its limits is not written and the node goes
back to the PLC's value.

**Out of OPC UA, writes are synchronous.** `opcua-to-mqtt` accepts `<topic>/set` (a JSON value, an
envelope `{"value": ...}` or text) for allow-listed items, writes the node converted to its
DataType, and answers on `<topic>/set/result` with `{"ok": true|false, "status": "<StatusCode>"}`.
`opcua-to-sparkplug` writes DCMD/NCMD metrics of allow-listed, writable variables; others are
counted in `writes_rejected`. `Node Control/Rebirth` is always honoured.

## opcua-to-mqtt

<!-- example: opcua-to-mqtt -->
```json
{
  "id": "line1-uns",
  "type": "opcua-to-mqtt",
  "source": {
    "connector": "plc1",
    "roots": ["nsu=urn:opcua-server:demo;s=Demo"],
    "max_depth": 5,
    "exclude": ["*Random*"]
  },
  "target": {"connector": "broker1", "prefix": "acme/plant1/line1", "format": "json", "qos": 1, "retain": true},
  "options": {"deadband": {"absolute": 0.01}, "write_back": {"enabled": true, "allow": ["Demo/Setpoint"]}}
}
```

- Values are published on data change as `{"value", "quality", "timestamp"}` (plus `"status"` with
  the StatusCode name when not good), or the bare value with `format: raw`.
- With `options.metadata` (default true) `<topic>/$meta` holds, retained, `node_id`, `datatype`,
  `access` and when present `unit`, `description`, `eu_range`, `value_rank`.
- `<prefix>/$status` is `online` (retained) while the bridge runs. The bridge keeps an MQTT session
  of its own whose last-will sets it to `offline`, so consumers notice a dead hub.

## mqtt-to-opcua

<!-- example: mqtt-to-opcua -->
```json
{
  "id": "uns-in",
  "type": "mqtt-to-opcua",
  "source": {
    "connector": "broker1",
    "topics": ["acme/plant1/#", {"filter": "vendor/+/telemetry", "extract": "/data/value"}],
    "exclude": ["acme/plant1/debug/#"],
    "format": "auto",
    "types": {"*/count": "uint32"}
  },
  "target": {"root": "UNS"},
  "options": {"stale_after_s": 30, "write_back": {"enabled": true, "allow": ["*/cmd/*"]}}
}
```

- Every matching topic becomes the tag `UNS/<topic levels>`. Topics ending in `/$meta`, `/$status`,
  `/set`, `/set/result` are ignored unless a filter names that level.
- Payloads: `json` (a value or an envelope with `value`/`quality`/`timestamp`), `raw` (text), or
  `auto` (JSON if it parses, else text). `extract` is a JSON pointer into the payload.
- The datatype is the first `types` glob that matches, else inferred from the first value (bool,
  int64, double, string, json). It is fixed afterwards: later values that do not convert are
  dropped and counted.
- With `stale_after_s`, a silent topic's node shows `UncertainLastUsableValue` until the next message.

To write into existing nodes of another OPC UA server instead of creating tags, name an `opcua`
connector and map topics to NodeIds:

<!-- example: mqtt-to-opcua-map -->
```json
{
  "id": "setpoints-to-plc",
  "type": "mqtt-to-opcua",
  "source": {"connector": "broker1", "topics": ["acme/plant1/l1/setpoint"]},
  "target": {"connector": "plc1", "map": {"acme/plant1/l1/setpoint": "ns=3;s=Line1.Setpoint"}}
}
```

## opcua-to-websocket

<!-- example: opcua-to-websocket -->
```json
{
  "id": "hub-to-dashboard",
  "type": "opcua-to-websocket",
  "source": {"connector": "local", "roots": ["nsu=urn:opcua-server:hub;s=folder:"]},
  "target": {"connector": "ws-dash", "prefix": "plant"},
  "options": {"write_back": {"enabled": true, "allow": ["Hub/Line1/*"]}, "methods": {"allow": ["Demo/*"]}}
}
```

The WebSocket twin of `opcua-to-mqtt`, on a `websocket` connector in either mode: `client` sends
to an external WebSocket server, `server` sends to every peer connected at
`/api/v1/connectors/{id}/ws`.

- Each message is a JSON envelope `{"topic", "value", "quality", "timestamp"}`; `<topic>/$meta`,
  `<prefix>/$status` (`online`/`offline`), `<topic>/$method` and `$events` carry their documents as
  `value`.
- WebSocket has no retained messages: `$meta`, `$status` and `$method` are sent when they change
  (and when the bridge starts), not kept for later peers, and nothing needs clearing when an item
  goes away.
- Writes: a peer sends `{"topic": "<topic>/set", "value": ...}` and gets
  `{"topic": "<topic>/set/result", "value": {"ok": true, "status": "Good"}}`.
- Methods: `{"topic": "<topic>/$call", "id": 1, "args": {...}}`, answered on `<topic>/$call/result`
  (see [methods.md](methods.md#5-websocket-call-opcua-to-websocket)).

## websocket-to-opcua

<!-- example: websocket-to-opcua -->
```json
{
  "id": "dashboard-in",
  "type": "websocket-to-opcua",
  "source": {"connector": "ws-dash", "topics": ["devices/#"], "types": {"*/count": "int32"}},
  "target": {"root": "WebSocket"},
  "options": {"stale_after_s": 60, "write_back": {"enabled": true, "allow": ["devices/*/setpoint"]}}
}
```

The WebSocket twin of `mqtt-to-opcua`: messages `{"topic": ..., "value": ...}` (or envelopes with
`quality`/`timestamp`, or the connector's `topic_pointer`/`value_pointer`) become tags below
`root` (default `WebSocket`). Topic filters, `exclude`, `types`, `extract`, `stale_after_s`,
`expire_silent`, `map` and `commands` work as for MQTT. Write-back sends
`{"topic": "<topic><topic_suffix>", "value": ...}` to the peer(s).

## sparkplug-to-opcua

<!-- example: sparkplug-to-opcua -->
```json
{
  "id": "edges",
  "type": "sparkplug-to-opcua",
  "source": {"connector": "spb", "include": ["Plant1/*"]},
  "target": {"root": "Sparkplug"},
  "options": {"include_control": true, "write_back": {"enabled": true, "allow": ["*/Setpoint"]}}
}
```

- Items come from BIRTH certificates only. Metric names with `/` become folders.
  `Node Control/*` and `Device Control/*` are left out unless `include_control`.
- DataTypes follow the [Sparkplug mapping](sparkplug.md#datatype-mapping). Properties: `engUnit` (name set
  by `options.eng_unit_property`) → EngineeringUnits, `engLow`/`engHigh` → EURange, `description` →
  Description, `readOnly` → read-only node. Others appear under `$meta` of the items.
- DATA updates values with the metric timestamp as SourceTimestamp. Historical metrics go into the
  node's history only (needs `historizing` on the server). NDEATH/DDEATH set the nodes to
  `UncertainLastUsableValue`; a new BIRTH restores them and re-syncs definitions (metrics missing
  from it follow the removal grace period).
- Each edge node and device folder has `_Online` (Boolean) and `_LastBirth` (DateTime).
- With `include_control`, writing `true` to `.../Node_Control/Rebirth` requests a rebirth.

## opcua-to-sparkplug

<!-- example: opcua-to-sparkplug -->
```json
{
  "id": "lines-to-scada",
  "type": "opcua-to-sparkplug",
  "source": {"connector": "local", "roots": ["nsu=urn:opcua-server:hub;s=folder:Line1",
                                             "nsu=urn:opcua-server:hub;s=folder:Line2"]},
  "target": {"connector": "spb", "devices": "per_root"},
  "options": {"batch_ms": 100, "write_back": {"enabled": true, "allow": ["Line1/Setpoint"]}}
}
```

- `devices`: `per_root` (one device per root, named by its BrowseName), `{"per_folder": n}` (the
  folder at depth `n` below the root is the device), or a list `[{"device_id", "include": [globs]}]`.
  Variables that match no device become node metrics.
- Metric names are the browse path below the device; aliases are assigned once and kept in the hub
  state, so they survive restarts. Datatypes are the inverse of the Sparkplug mapping; structures
  are sent as String JSON (with a `lossy_type` warning). Properties `engUnit`, `engLow`/`engHigh`,
  `description` and `readOnly` come from the node.
- Values are reported by exception, batched per device for `batch_ms`, by alias. Bad → property
  `Quality = 0`, uncertain → 500, good again → 192.
- While the source connector is down every device is dead (DDEATH); it is born again on recovery.
  A rescan that adds or removes variables republishes the device's DBIRTH.

## modbus-to-opcua

<!-- example: modbus-to-opcua -->
```json
{
  "id": "press1-points",
  "type": "modbus-to-opcua",
  "source": {
    "connector": "press1",
    "poll_interval_ms": 500,
    "points": [
      {"name": "Barrel/Zone1/Temp", "address": "hr/100", "scale": 0.1, "unit": "°C"},
      {"name": "Barrel/Zone1/Setpoint", "address": "hr/101", "scale": 0.1, "unit": "°C", "writable": true},
      {"name": "Screw/Speed", "address": "hr/110:float32", "unit": "rpm", "eu_range": {"low": 0, "high": 300}},
      {"name": "Running", "address": "di/0"},
      {"name": "Heating", "address": "coil/0", "writable": true}
    ]
  },
  "target": {"root": "Modbus"},
  "options": {"deadband": {"absolute": 0.1}}
}
```

- Modbus has no browsing, so the items are the declared `points`. Each point becomes a tag named
  by `target.name_template` (default `{root}/{connector}/{name}`; placeholders `root`,
  `connector`, `name`). A `/` in a point name makes folders: the example creates
  `Objects/Hub/Modbus/press1/Barrel/Zone1/Temp`.
- Every `poll_interval_ms` (the source's; otherwise the connector's `poll_interval_ms`; otherwise
  1000) the bridge reads **all points with one connector read**. The `modbus` kind batches it:
  the example's three holding-register points 100, 101 and 110–111 take two requests with
  `max_gap: 0` and one with `max_gap: 8`.
- **Datatype:** `datatype` if given, else from the register type (`float32` → Float, `uint32` →
  UInt32, coils and inputs → Boolean, `string<n>` → String). A point with `scale` or `offset` is a
  Double: `value = raw × scale + offset`.
- `unit`, `description` and `eu_range` set EngineeringUnits, Description and EURange.
- **Writes:** points with `writable: true` (coils and holding registers only) are read-write
  nodes. A write is transformed back (`raw = (value − offset) / scale`, rounded for integer
  registers), written, and the points are polled again at once, so the node shows what the
  device took.
- **Quality:** a Modbus exception or timeout makes that point `Bad` with the reason; while the
  connector is reconnecting all points are `UncertainLastUsableValue`.
- `options.deadband` and `options.min_interval_ms` limit node updates; `remove_grace_s` applies when
  a point is removed from the list.
- Refused with 422: duplicate names, invalid addresses, a `writable` discrete input or input
  register, `scale`/`offset` on a string or Boolean point.

## Poll rates

Machines mix fast values (positions), normal ones and slow ones (counters, settings). In the bridges
from a PLC (`modbus-`, `s7-`, `s7plus-`, `ads-`, `fins-`, `melsec-`, `keyence-`, `panasonic-`, `saia-`, `unitronics-`, `cip-`, `pccc-` and
`bacnet-to-opcua`) each point can have its own rate:

```json
"source": {
  "connector": "press1",
  "poll_interval_ms": 1000,
  "rates": {"fast": 100, "slow": 10000},
  "points": [
    {"name": "Position", "address": "hr/10", "rate": "fast"},
    {"name": "Temp", "address": "hr/20"},
    {"name": "PartsTotal", "address": "hr/30:uint32", "rate": "slow"}
  ]
}
```

- `rates` names up to 32 intervals in ms. A point without `rate` is read every `poll_interval_ms`.
- Each rate is read on its own, batched as usual.
- **A large slow group does not hold up a fast one.** The device answers one read after the other, so
  the slower groups are read in parts that take about as long as the fastest interval (at least 100 ms).
  The fast group goes in between and may come late by one part.
- A written point is read back at once, whatever its rate. The points without a `rate` are polled
  again then, so that a state that follows from a command shows at once.
- In `ads-to-opcua` a rate is the notification cycle in place of `cycle_time_ms`: TwinCAT sends changes
  at most that often.
- A point with `expand` gives its rate to all its members.

`GET /api/v1/bridges/{id}` shows under `polling` whether the device keeps up (not for `ads-to-opcua`):

```json
"polling": [
  {"rate": "default", "interval_ms": 1000, "points": 1, "polls": 3600, "errors": 0, "overruns": 0, "last_ms": 12},
  {"rate": "fast", "interval_ms": 100, "points": 1, "polls": 35990, "errors": 0, "overruns": 10, "last_ms": 9}
]
```

`overruns` counts the times a poll was due while the one before was still running; it is then left out.
If the number keeps growing, choose a longer interval or fewer points.

## Methods and events

### OPC UA methods over MQTT and WebSocket (`opcua-to-mqtt`, `opcua-to-websocket`)

<!-- example: opcua-to-mqtt-methods -->
```json
{
  "id": "plant-methods",
  "type": "opcua-to-mqtt",
  "source": {"connector": "plc1", "roots": ["ns=3;s=Line1"]},
  "target": {"connector": "broker1", "prefix": "acme/plant1"},
  "options": {
    "methods": {"allow": ["Line1/Mixer/*"], "timeout_ms": 10000, "max_concurrent": 4},
    "events": {"notifiers": ["i=2253"]}
  }
}
```

- No method is exposed unless `methods.allow` (browse-path globs) matches it. For each allowed
  method the bridge publishes the retained signature `<topic>/$method`
  (`{"inputs": [{"name", "datatype"}], "outputs": [...]}`).
- Call by publishing `{"id": 7, "args": {"a": 1, "b": 2}}` (or `"args": [1, 2]`) to `<topic>/$call`.
  - MQTT 5: the reply goes to the request's Response Topic with its Correlation Data.
  - MQTT 3.1.1: the reply goes to `<topic>/$call/result` and echoes `id`.
  - Reply: `{"id": 7, "status": "Good", "outputs": {"sum": 3}, "output_list": [3]}`, or a `Bad…`
    status such as
    `BadNotSupported` (not allow-listed), `BadTooManyOperations` (over `max_concurrent`),
    `BadTimeout` or `BadTypeMismatch`.
- Events of the `events.notifiers` are published, not retained, to
  `<prefix>/<notifier BrowseName>/$events` as a JSON object of the event fields: `EventId`,
  `EventType`, `SourceNode`, `SourceName`, `Time`, `ReceiveTime`, `Message`, `Severity`, or the
  browse paths listed in `events.fields`. `events.min_severity` filters by `Severity`.
  When the broker is down, events wait in a bounded queue. Overflow is counted in the bridge
  status as `events_dropped`.

### OPC UA methods as Sparkplug commands (`opcua-to-sparkplug`)

<!-- example: opcua-to-sparkplug-methods -->
```json
{
  "id": "plant-sp-methods",
  "type": "opcua-to-sparkplug",
  "source": {"connector": "plc1", "roots": ["ns=3;s=Line1"]},
  "target": {"connector": "edge1"},
  "options": {
    "methods": {"allow": ["Line1/Mixer/Start"]},
    "events": {"notifiers": ["i=2253"], "device": "Events"}
  }
}
```

- Sparkplug B has no request/response, so each allowed method becomes metrics of its device:
  `Methods/<name>/In/<arg>`, `Execute`, `CallId`, `Out/<arg>`, `Status` and `Busy`.
- A host writes the `In/*` metrics and `CallId`, then sets `Execute` to true. The result arrives
  as DDATA of `Out/*` and `Status` with the same `CallId`.
- `Execute` while `Busy` is true is refused with `Status = BadTooManyOperations`.
- Events become String metrics `Events/<notifier>` (the JSON field object as above) of the device named by
  `events.device` (default `Events`). A device of their own keeps event bursts out of value DDATA.

### MQTT, WebSocket and Sparkplug commands as OPC UA methods

`mqtt-to-opcua`, `websocket-to-opcua` and `sparkplug-to-opcua` create methods on the server that
the gateway implements in the same process (asynchronous OPC UA methods, see
[methods.md](methods.md#gateway-methods)).

<!-- example: mqtt-to-opcua-commands -->
```json
{
  "id": "mixer-commands",
  "type": "mqtt-to-opcua",
  "source": {"connector": "broker1", "topics": ["line1/state/#"]},
  "target": {"root": "MQTT"},
  "options": {
    "commands": [
      {"name": "Line1/Mixer/Start",
       "inputs": [{"name": "speed", "datatype": "double"}],
       "outputs": [{"name": "accepted", "datatype": "bool"}],
       "request_topic": "line1/mixer/cmd/start",
       "response_topic": "line1/mixer/cmd/start/ack",
       "timeout_ms": 5000},
      {"name": "Line1/Mixer/Stop", "request_topic": "line1/mixer/cmd/stop"}
    ]
  }
}
```

- Each command is a method `<root>/<name>`, here `Objects/Hub/MQTT/Line1/Mixer/Start(speed)`.
- A call publishes `{"id": <n>, "args": {"speed": 120}}` to `request_topic`.
- With a `response_topic`, the call waits for `{"id": <n>, "status": "Good", "outputs": {...}}`
  (`outputs` may also be a list). A `Bad…` status is returned to the OPC UA client as is. Without
  an answer within `timeout_ms`, the call returns `BadTimeout`.
- Without a `response_topic`, the call returns Good once the request is published.
- `sparkplug-to-opcua` gives each edge node and device object a `Rebirth()` method. It sends an
  NCMD with `Node Control/Rebirth = true` to the edge node, which is the device's edge node for
  a device object.
- `websocket-to-opcua` does the same with `{"topic": "<request_topic>", "id", "args"}` messages
  to its peers and replies on `response_topic`.
- The methods exist while the bridge runs. When the request cannot be sent (broker or peers
  gone), calls return `BadNotConnected`.
