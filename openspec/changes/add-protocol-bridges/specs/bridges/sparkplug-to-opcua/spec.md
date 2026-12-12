# Spec Delta

## Purpose

Mirrors Sparkplug B edge nodes, devices and metrics into the OPC UA server as a typed node tree,
with the hub acting as a Sparkplug host application.

## ADDED Requirements

### Requirement: Source selection
The source SHALL name a `sparkplug` connector with role `host` or `both`, plus optional `include`/`exclude` globs on `{group}/{node}[/{device}]/{metric}`. Items SHALL be created from BIRTH certificates only, never from DATA alone.

#### Scenario: Filter by group
- **WHEN** `include` is `["Plant1/*"]` and BIRTHs arrive from groups `Plant1` and `Plant2`
- **THEN** only `Plant1` metrics become items

### Requirement: Node tree mapping
Each metric SHALL become a tag named by `target.name_template` (default `{root}/{group}/{node}/{device}/{metric}`, with the `{device}` segment omitted for node-level metrics and `/` inside metric names kept as folder levels). Folders SHALL be created for group, edge node and device. `Node Control/*` and `Device Control/*` metrics SHALL be excluded unless `options.include_control` is true.

#### Scenario: Device metric path
- **WHEN** `root` is `Sparkplug` and DBIRTH from group `G1`, node `E1`, device `D1` defines `Motor/Speed`
- **THEN** a node `Sparkplug/G1/E1/D1/Motor/Speed` exists with folders `G1`, `E1`, `D1`, `Motor`

### Requirement: Datatypes and properties carried over
The OPC UA node SHALL get the DataType that matches the metric's Sparkplug datatype (via the sparkplug connector mapping), and metric properties SHALL be mapped: an engineering-unit property (name configurable, default `engUnit`) → EngineeringUnits, `engLow`/`engHigh` → EURange, `description` → Description, `readOnly` → AccessLevel read only. Other properties SHALL be shown under `$meta` of `GET /bridges/{id}/items`.

#### Scenario: Engineering unit
- **WHEN** a metric's BIRTH has property `engUnit = "rpm"`
- **THEN** the OPC UA node has EngineeringUnits `rpm`

### Requirement: Values, timestamps and state
NDATA/DDATA SHALL update node values with the metric timestamp as SourceTimestamp. NDEATH/DDEATH SHALL set the affected nodes' status to `UncertainLastUsableValue` (values kept). A following BIRTH SHALL restore status and re-sync metric definitions (adding new metrics; metrics missing from the new BIRTH follow the removal grace period). Historical metrics (`is_historical`) SHALL go to tag history only and not change the current value.

#### Scenario: Edge node dies
- **WHEN** the edge node `E1` publishes NDEATH (or its last-will fires)
- **THEN** all nodes under `Sparkplug/G1/E1` show `UncertainLastUsableValue`

#### Scenario: Historical value
- **WHEN** a DDATA metric has `is_historical: true` and an older timestamp
- **THEN** the current node value is unchanged and the value appears in tag history

### Requirement: Node and device status nodes
For every edge node and device the bridge SHALL add a read-only `_Online` Boolean node and a `_LastBirth` DateTime node in its folder.

#### Scenario: Online flag
- **WHEN** device `D1` receives DDEATH
- **THEN** `Sparkplug/G1/E1/D1/_Online` is false

### Requirement: Commands from OPC UA
With write-back enabled, an OPC UA write to an allow-listed, non-readOnly metric node SHALL publish an NCMD (node metric) or DCMD (device metric) carrying the metric's name and alias, Sparkplug datatype and the written value. The actual value change arrives later via DATA. Writes while the edge node is offline SHALL NOT be sent and SHALL count as failed under the shared asynchronous write-back rule.

#### Scenario: Setpoint command
- **WHEN** write-back allows `*/Setpoint` and an OPC UA client writes 55.0 to `Sparkplug/G1/E1/D1/Setpoint`
- **THEN** a DCMD with metric `Setpoint` (Double, 55.0) is published to `spBv1.0/G1/DCMD/E1/D1`

#### Scenario: Offline edge node
- **WHEN** an OPC UA client writes to a metric node of a dead edge node
- **THEN** no command is published, the node is restored to its last Sparkplug value, and a `write_failed` warning is recorded

#### Scenario: Rebirth from OPC UA
- **WHEN** `include_control` is true and an OPC UA client writes `true` to `…/E1/Node_Control/Rebirth` (DisplayName `Rebirth` under folder `Node Control`)
- **THEN** a rebirth NCMD is sent to `E1`
