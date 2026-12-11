# Spec Delta

## Purpose

Mirrors an MQTT topic tree into the OPC UA server as a node tree, so OPC UA clients (SCADA, MES,
historians) can read and subscribe to broker data.

## ADDED Requirements

### Requirement: Source selection by topic filters
The source SHALL name an `mqtt` connector and one or more `topics` filters (MQTT wildcards allowed) with optional `exclude` filters. Every distinct concrete topic that receives a message and matches SHALL become an item. Topics ending in `/$meta`, `/$status`, `/set` and `/set/result` SHALL be ignored unless explicitly included.

#### Scenario: Wildcard discovery
- **WHEN** the filter is `acme/plant1/#` and messages arrive on `acme/plant1/l1/speed` and `acme/plant1/l2/speed`
- **THEN** two items are created

#### Scenario: Retained topics discovered at start
- **WHEN** the broker holds retained messages under the filter when the bridge starts
- **THEN** items for those topics are created immediately

### Requirement: Topic items are kept unless expiry is enabled
Because MQTT cannot list topics, items SHALL NOT be removed for silence unless `options.expire_silent` is true; then a topic silent for `rescan_interval_s` plus `remove_grace_s` SHALL be removed under the common removal rule.

#### Scenario: Silent topic kept by default
- **WHEN** a topic stops receiving messages for an hour and `expire_silent` is false
- **THEN** its node remains with its last value

### Requirement: Node mapping
Each item SHALL become a tag (and thus a node under `Objects/Hub`) named by `target.name_template` (default `{root}/{topic}` with `root` from `target.root`, topic levels as path segments). Alternatively `target.connector` MAY name a remote `opcua` connector with an explicit `map` of topic → NodeId, writing into existing nodes instead of creating tags.

#### Scenario: Default node path
- **WHEN** `root` is `UNS` and topic `acme/plant1/l1/speed` is mapped
- **THEN** the node `ns=<hub-ns>;s=UNS/acme/plant1/l1/speed` exists under folders `UNS/acme/plant1/l1`

#### Scenario: Write into an existing remote node
- **WHEN** `target.connector` is `plc1` and `map` holds `acme/plant1/l1/setpoint → ns=3;s=Line1.Setpoint`
- **THEN** each message on that topic is written to `ns=3;s=Line1.Setpoint` on `plc1`

### Requirement: Payload decoding and datatype
Payloads SHALL be decoded as `json` (bare value or envelope with `value`/`quality`/`timestamp`), `raw`, or `auto` (default: JSON if parseable, else raw string). An optional `extract` JSON pointer per filter SHALL select the value. Datatype SHALL come from a `types` map (glob → datatype) if one matches, else be inferred from the first value (bool → `bool`, integer → `int64`, other number → `double`, string → `string`, object/array → `json`).

#### Scenario: Inference
- **WHEN** the first message on a topic is `21.5`
- **THEN** the node DataType is Double

#### Scenario: Explicit type
- **WHEN** `types` maps `*/count` to `uint32` and `"17"` arrives on `l1/count`
- **THEN** the node DataType is UInt32 with value 17

### Requirement: Datatype is fixed after creation
Once an item's node exists, its datatype SHALL NOT change; a later value that cannot be coerced to it SHALL be dropped and counted in `dropped`.

#### Scenario: Incompatible later value
- **WHEN** a Double item later receives `"n/a"`
- **THEN** the value is dropped, `dropped` increases, and the node keeps its last value

### Requirement: Staleness
When `options.stale_after_s` is set and an item receives no message for that long, its node status SHALL become `UncertainLastUsableValue`; the next message restores `Good`.

#### Scenario: Stale topic
- **WHEN** `stale_after_s` is 30 and a topic is silent for 31 s
- **THEN** OPC UA clients see status `UncertainLastUsableValue`

### Requirement: Write-back from OPC UA to MQTT
With write-back enabled, allow-listed nodes SHALL be writable by OPC UA clients; a write SHALL publish to `<topic>` (or `<topic>/set` when `options.write_back.topic_suffix` is `/set`) in the item's payload format with `retain` false. Delivery follows the shared asynchronous write-back rule.

#### Scenario: Command from SCADA
- **WHEN** write-back allows `*/cmd/*` and an OPC UA client writes `true` to the node for `acme/plant1/l1/cmd/start`
- **THEN** the OPC UA write returns Good and `true` is published to `acme/plant1/l1/cmd/start`
