# Spec Delta

## Purpose

Speaks Eclipse Sparkplug B 3.0 over MQTT, as a host application, as an edge node, or both, so the
hub can consume and produce Sparkplug data with correct session state.

## ADDED Requirements

### Requirement: Sparkplug connector configuration
The `sparkplug` kind SHALL accept the `mqtt` kind's broker settings (URL, TLS, credentials) plus `role` (`host`, `edge` or `both`), `host_id` (host role), `group_id` and `edge_node_id` (edge role), `primary_host_id` (edge role, optional) and `groups` (host role, list of group ids, default all). It SHALL declare `subscribe`, `write` and `browse`, plus `publish` when the role includes `edge`. It SHALL use its own MQTT session, separate from any `mqtt` connector.

#### Scenario: Edge role without ids
- **WHEN** a `sparkplug` connector has `role: edge` and no `edge_node_id`
- **THEN** creation fails with code `invalid_config`

### Requirement: Topic namespace and payload encoding
The connector SHALL use the namespace `spBv1.0/{group_id}/{message_type}/{edge_node_id}[/{device_id}]` for NBIRTH, NDEATH, DBIRTH, DDEATH, NDATA, DDATA, NCMD and DCMD, and `spBv1.0/STATE/{host_id}` for host state. NBIRTH, NDEATH, DBIRTH, DDEATH, NDATA, DDATA, NCMD and DCMD payloads SHALL be Sparkplug B protobuf; STATE payloads SHALL be JSON `{"online": bool, "timestamp": <ms>}`.

#### Scenario: Decode DDATA
- **WHEN** a protobuf DDATA message arrives on `spBv1.0/G1/DDATA/E1/D1`
- **THEN** the connector delivers each metric value with its Sparkplug timestamp as `source_ts`

### Requirement: Host application session
In the host role the connector SHALL, on connect, subscribe to `spBv1.0/{group}/#` for each configured group and to `spBv1.0/STATE/{host_id}`, then publish retained, QoS 1, `{"online": true}` to its STATE topic, with a last-will of retained `{"online": false}` on the same topic.

#### Scenario: Host goes offline
- **WHEN** the hub loses its broker connection unexpectedly
- **THEN** the broker publishes `{"online": false, …}` retained on `spBv1.0/STATE/{host_id}`

### Requirement: Host tracks edge node state
In the host role the connector SHALL keep, per edge node, the metric set and alias table from the last NBIRTH/DBIRTH, its `bdSeq`, and the expected `seq` (0–255, wrapping). DATA metrics given only by alias SHALL be resolved through the alias table. An NDEATH whose `bdSeq` matches the current session, or a DDEATH, SHALL mark all the node's (or device's) metrics stale.

#### Scenario: Alias resolution
- **WHEN** NBIRTH defined metric `Temp` with alias 7 and NDATA carries alias 7 without a name
- **THEN** the value is delivered for metric `Temp`

#### Scenario: Stale NDEATH ignored
- **WHEN** an NDEATH arrives with a `bdSeq` from an older session
- **THEN** metric state is unchanged

### Requirement: Host requests rebirth when out of sync
In the host role the connector SHALL send NCMD `Node Control/Rebirth = true` to an edge node when it receives DATA before any BIRTH from that node, when a DATA message references an unknown alias or metric, or when a `seq` gap persists longer than `reorder_timeout_ms` (default 2000). Rebirth requests SHALL be rate-limited to one per node per `rebirth_min_interval_ms` (default 5000).

#### Scenario: Sequence gap
- **WHEN** an edge node's messages jump from seq 10 to 13 and 11–12 do not arrive within 2 s
- **THEN** the connector publishes a rebirth NCMD to that node once

### Requirement: Edge node session
In the edge role the connector SHALL register an NDEATH last-will carrying `bdSeq` and increment `bdSeq` per MQTT session. It SHALL publish NBIRTH (with the `Node Control/Rebirth` metric and all node metrics), then a DBIRTH per device, before any DATA; `seq` SHALL start at 0 on NBIRTH and increment on every following message.

#### Scenario: Birth order after connect
- **WHEN** the edge connects with two devices configured
- **THEN** it publishes NBIRTH with `seq` 0, then two DBIRTHs with `seq` 1 and 2, before any DDATA

#### Scenario: Rebirth on command
- **WHEN** the edge receives NCMD `Node Control/Rebirth = true`
- **THEN** it republishes NBIRTH and all DBIRTHs with current values and `seq` restarting at 0

### Requirement: Edge node follows the primary host
If `primary_host_id` is set, the edge SHALL publish NBIRTH only after that host's STATE reads `online: true` with a timestamp not older than the last seen. When the primary host goes offline, the edge SHALL publish NDEATH and disconnect, and reconnect when it is back online.

#### Scenario: Wait for primary host
- **WHEN** `primary_host_id` is `scada1` and its STATE is `online: false`
- **THEN** no NBIRTH is published until STATE becomes `online: true`

### Requirement: Datatype mapping
The connector SHALL map Sparkplug datatypes to tag datatypes losslessly: Int8/16/32/64 → `int8`/`int16`/`int32`/`int64`, UInt8/16/32/64 → `uint8`/`uint16`/`uint32`/`uint64`, Float → `float`, Double → `double`, Boolean → `bool`, String and Text → `string`, DateTime → `datetime`, UUID → `guid`, Bytes → `bytes`, DataSet and Template → `json`, and array types to arrays of the element type. File metrics SHALL be ignored with a warning.

#### Scenario: Template metric
- **WHEN** a BIRTH defines a Template metric with members `a: Int32` and `b: String`
- **THEN** it is delivered as `json` `{"a": …, "b": …}`

### Requirement: Quality mapping
A metric with `is_null` SHALL be delivered with value null and quality `uncertain`. A metric property `Quality` (Int32) SHALL map 192 → `good`, 500 → `uncertain`, anything else → `bad`; absent property means `good`. Metrics of a dead edge node or device SHALL be `uncertain` with `status_detail` `stale`.

#### Scenario: Quality property
- **WHEN** a metric arrives with property `Quality = 0`
- **THEN** it is delivered with quality `bad`
