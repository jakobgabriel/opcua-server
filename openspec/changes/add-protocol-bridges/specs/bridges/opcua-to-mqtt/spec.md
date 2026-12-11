# Spec Delta

## Purpose

Publishes a selected part of an OPC UA address space (a remote server or the local one) as an MQTT
topic tree, e.g. to feed a Unified Namespace.

## ADDED Requirements

### Requirement: Source selection by browse
The source SHALL name an `opcua` connector (including `local`), one or more `roots` (NodeId or `nsu=` form), `max_depth` (default 10), and optional `include`/`exclude` glob patterns on the browse path relative to the root. Only Variable nodes SHALL become items; Objects and Folders SHALL only form the path.

#### Scenario: Folder with filter
- **WHEN** root is `nsu=urn:opcua-server:demo;s=Demo` with `exclude: ["*Random*"]`
- **THEN** items exist for Sine, Ramp and Counter but not Random

### Requirement: Topic mapping
Each item SHALL be published to `target.name_template` (default `{prefix}/{path}`, with `prefix` from `target.prefix`) where `{path}` is the browse path of BrowseNames joined by `/`, without namespace prefixes. `target.connector` SHALL be an `mqtt` connector.

#### Scenario: Default topic
- **WHEN** `prefix` is `acme/plant1/line1` and the item browse path is `Demo/Sine`
- **THEN** values are published to `acme/plant1/line1/Demo/Sine`

### Requirement: Payload and publish behaviour
Values SHALL be published on data change (OPC UA monitored items) honouring the bridge's `sampling_interval_ms`, `deadband` and `min_interval_ms`. Payload `format` SHALL be `json` (default; `{"value", "quality", "timestamp"}` with the OPC UA SourceTimestamp) or `raw` (value only). `qos` (default 1) and `retain` (default true) SHALL apply to every item.

#### Scenario: JSON envelope
- **WHEN** the Sine variable changes to `0.5` with status Good
- **THEN** the message is `{"value": 0.5, "quality": "good", "timestamp": "<SourceTimestamp>"}`, retained

#### Scenario: Bad status
- **WHEN** the source variable's status becomes `BadNoCommunication`
- **THEN** a message with `"quality": "bad"` and `"status": "BadNoCommunication"` is published

### Requirement: Metadata topics
When `options.metadata` is true (default), the bridge SHALL publish once per item, retained, to `<topic>/$meta` a JSON object with `node_id`, `datatype`, `unit` (from EngineeringUnits), `description`, `access` and `eu_range` when present, and republish it when they change.

#### Scenario: Metadata
- **WHEN** an item with EngineeringUnits `°C` is first bridged
- **THEN** `<topic>/$meta` holds `"unit": "°C"` and the OPC UA datatype name

### Requirement: Bridge status topic
The bridge SHALL publish retained `online` to `<prefix>/$status` when running and register an MQTT last-will of `offline` on the same topic, so consumers can detect stale data.

#### Scenario: Hub dies
- **WHEN** the hub process is killed
- **THEN** the broker publishes `offline` on `<prefix>/$status`

### Requirement: Write-back from MQTT to OPC UA
With write-back enabled, the bridge SHALL subscribe to `<topic>/set` for allow-listed items and write received values (JSON value or envelope) to the OPC UA node, converted to the node's DataType. The outcome SHALL be published to `<topic>/set/result` as `{"ok": bool, "status": "<StatusCode name>"}`.

#### Scenario: Setpoint write
- **WHEN** `42` is published to `acme/plant1/line1/Setpoint/set` and the item is allow-listed
- **THEN** the OPC UA node `Setpoint` is written with 42 and `{"ok": true, "status": "Good"}` is published to `…/set/result`

#### Scenario: Server rejects write
- **WHEN** the OPC UA server answers `BadUserAccessDenied`
- **THEN** `…/set/result` holds `{"ok": false, "status": "BadUserAccessDenied"}`
