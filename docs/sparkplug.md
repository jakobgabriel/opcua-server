# Sparkplug B connector

The `sparkplug` connector kind speaks [Eclipse Sparkplug B 3.0](https://sparkplug.eclipse.org/)
over MQTT. One connector can be a **host application**, an **edge node**, or **both**.

| Role | What the hub does | Typical use |
|---|---|---|
| `host` | Consumes edge nodes: tracks BIRTH/DEATH, aliases, `bdSeq` and `seq`; sends NCMD/DCMD | Mirror plant edge gateways into OPC UA (`sparkplug-to-opcua` bridge) |
| `edge` | Is an edge node: NBIRTH/DBIRTH, report-by-exception DATA, NDEATH will | Publish OPC UA variables to SCADA/UNS consumers (`opcua-to-sparkplug` bridge) |
| `both` | Both, over **two** MQTT sessions (each session has one last-will: STATE vs NDEATH) | A hub that bridges in both directions |

## Configuration

```json
{
  "id": "spb",
  "kind": "sparkplug",
  "config": {
    "broker_url": "mqtt://mosquitto:1883",
    "role": "both",
    "host_id": "opcua-hub",
    "groups": ["Plant1"],
    "group_id": "OPCUA",
    "edge_node_id": "Hub1",
    "primary_host_id": "scada1"
  }
}
```

| Key | Role | Meaning |
|---|---|---|
| `broker_url`, `username`, `password`, `tls`, `keepalive_s`, `connect_timeout_s` | all | Broker settings, same as the `mqtt` kind |
| `protocol_version` | all | `3.1.1` (default) or `5` |
| `role` | all | `host`, `edge` or `both` |
| `host_id` | host | Host application id: STATE topic `spBv1.0/STATE/{host_id}` |
| `groups` | host | Groups to consume (default: all) |
| `reorder_timeout_ms` | host | How long a `seq` gap may stay open before a rebirth is requested (default 2000) |
| `rebirth_min_interval_ms` | host | At most one rebirth request per edge node in this interval (default 5000) |
| `quality_property` | host | Metric property carrying quality (default `Quality`) |
| `group_id`, `edge_node_id` | edge | Identity of the hub's edge node |
| `primary_host_id` | edge | Publish NBIRTH only while this host's STATE is online |

The connector uses its own MQTT session(s), separate from any `mqtt` connector.

## Host behaviour

- **Connect:** subscribes `spBv1.0/{group}/#` for each group and its own STATE topic, then publishes
  retained, QoS 1 `{"online": true, "timestamp": …}` on `spBv1.0/STATE/{host_id}`. The last-will is
  the same message with `online: false`. If something overwrites the STATE with `online: false`
  while the hub is connected, the hub publishes `online: true` again.
- **Births:** NBIRTH defines the node's metrics, aliases and `bdSeq`; each DBIRTH defines one
  device. Values that arrive in DATA by alias only are resolved through the alias table.
- **Deaths:** an NDEATH whose `bdSeq` matches the current session, or a DDEATH, marks the metrics
  `uncertain` with `status_detail: "stale"` and keeps the last values. An NDEATH from an older
  session is ignored.
- **Rebirth requests** (NCMD `Node Control/Rebirth = true`) are sent when:
  - DATA arrives from a node before its NBIRTH;
  - DATA names an unknown alias or metric;
  - a `seq` gap is still open after `reorder_timeout_ms`. Messages that arrive out of order
    inside that window are reordered.
- **Commands:** writing a metric sends NCMD/DCMD with the metric's name, alias and datatype from its
  BIRTH, at QoS 1. Writing to an offline node or device fails with HTTP 503, code `target_offline`.

## Edge behaviour

- **Connect:** increments `bdSeq` and registers an NDEATH last-will carrying it, then subscribes
  to its NCMD/DCMD topics.
- **Births:** NBIRTH (`seq` 0, with `bdSeq` and `Node Control/Rebirth`) first, then one DBIRTH
  per device. `seq` increases on every message and wraps at 256.
- **Persistence:** `bdSeq` and aliases survive restarts, because they are kept in the hub state
  file (`extra.connector_state`). An alias is assigned once per (device, metric) and never reused.
- **Rebirth:** NCMD `Node Control/Rebirth = true` republishes NBIRTH and every DBIRTH with current
  values, with `seq` starting again at 0.
- **Primary host:** with `primary_host_id`, the edge waits for that host's STATE `online: true`
  (newer than the last one seen) before NBIRTH. While it waits, the connector is `degraded`.
  - When the primary host goes offline, the edge publishes NDEATH and disconnects.
  - It then reconnects with the next `bdSeq` and waits again.
- **Data:** DATA is published by alias only. A metric whose quality is not good carries a
  `Quality` property: 0 for bad, 500 for uncertain. When it becomes good again, the next DATA
  carries 192.

## One container per PLC

For many PLCs, each PLC can get its own small edge container that publishes Sparkplug B, while a
central server keeps the tag tables and places every edge at its UNS path in one OPC UA namespace
(`{uns}` in the `sparkplug-to-opcua` template, confirmed writes with `write_back.confirm`). See
[Edge fleet](edge-fleet.md).

## Addresses (routes and the connector API)

`<group>/<edge node>[/<device>]:<metric>`, e.g. `Plant1/Edge1/Press3:Hydraulics/Pressure`.

In source addresses:
- `+` replaces a group, node or device id;
- the metric may be `#` (all metrics) or end in `/#` (a metric folder).

What an address does depends on whether it names the hub's own edge node:

| | Another edge node (host role) | The hub's own edge node (edge role) |
|---|---|---|
| Read / subscribe | Latest value from the last BIRTH/DATA | Commands sent to that metric |
| Write | Sends an NCMD/DCMD | Publishes the value as DATA; a new metric is born first (DBIRTH) |

`GET /connectors/{id}/browse` walks groups → edge nodes → devices → metrics (with Sparkplug datatype,
alias and properties).

## Datatype mapping

One table is used in both directions (`gw_sp_tag_datatype` and
`gw_sp_type_for_tag` in `server/src/gw/gw_sp_codec.c`).

| Sparkplug datatype | Tag datatype |
|---|---|
| Unknown | ignored (warning) |
| Int8 | int8 |
| Int16 | int16 |
| Int32 | int32 |
| Int64 | int64 |
| UInt8 | uint8 |
| UInt16 | uint16 |
| UInt32 | uint32 |
| UInt64 | uint64 |
| Float | float |
| Double | double |
| Boolean | bool |
| String | string |
| DateTime | datetime |
| Text | string |
| UUID | guid |
| DataSet | json |
| Bytes | bytes |
| File | ignored (warning) |
| Template | json |
| PropertySet | ignored (warning) |
| PropertySetList | ignored (warning) |
| Int8Array | int8[] |
| Int16Array | int16[] |
| Int32Array | int32[] |
| Int64Array | int64[] |
| UInt8Array | uint8[] |
| UInt16Array | uint16[] |
| UInt32Array | uint32[] |
| UInt64Array | uint64[] |
| FloatArray | float[] |
| DoubleArray | double[] |
| BooleanArray | bool[] |
| StringArray | string[] |
| DateTimeArray | datetime[] |

Notes:
- **Tag → Sparkplug:** `string` becomes `String`, and `json` (and arrays of `guid`, `bytes` or
  `json`) is sent as a `String` holding JSON, with a warning.
- **Encoding:**
  - Signed integers are sent two's-complement in the unsigned protobuf fields; both 32-bit and
    native-width wrapping are accepted on input.
  - Arrays are packed little-endian in `bytes_value`, as Sparkplug 3.0 specifies. A
    `BooleanArray` is a 4-byte count followed by bits, MSB first.
- **DataSet** ↔ `{"columns": [...], "types": [...], "rows": [[...]]}`; **Template** ↔ an object of
  member values.

## Quality mapping

| Sparkplug | Tag quality |
|---|---|
| `is_null` | value `null`, `uncertain` |
| property `Quality` = 192 (or absent) | `good` |
| property `Quality` = 500 | `uncertain` |
| any other `Quality` | `bad` |
| metric of a dead node/device | `uncertain`, `status_detail: "stale"` |

## Interoperability notes

- **Commands at QoS 1:** NCMD/DCMD that write values are sent at QoS 1, so a bridge write-back can
  wait for the broker's acknowledgement. Rebirth requests use QoS 0.
- **Ignition** and other hosts use `engUnit`, `engLow`/`engHigh`, `description` and `readOnly`
  properties. The bridges read and write these names; the engineering-unit property name can be
  changed per bridge.
- **Unsupported:** `File`, `PropertySet` and `PropertySetList` metrics are ignored with a
  warning. Sparkplug B 2.2 hosts (STATE as a plain `ONLINE`/`OFFLINE` string) are not supported.
- **Payload encoding:** the server encodes and decodes Sparkplug B payloads with its own protobuf
  code, written from the field numbers of the Sparkplug B 3.0 specification. No `.proto` file,
  generated code or protobuf library is used. As in Google's protobuf, unknown fields and known
  fields with the wrong wire type are skipped. Nesting deeper than 32 levels, truncated fields
  and keys longer than 32 bits are refused.
