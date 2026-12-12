# Spec Delta

## Purpose

Defines bridges: declarative objects that mirror a whole set of items from one protocol's namespace
into another's and keep that mirror in sync, built on the hub's connectors, tags and routes.

## ADDED Requirements

### Requirement: Bridge resource
A bridge SHALL have `id`, `type` (`opcua-to-mqtt`, `mqtt-to-opcua`, `sparkplug-to-opcua`, `opcua-to-sparkplug`), `enabled` (default true), `source` (connector id plus type-specific selection), `target` (connector id plus type-specific mapping) and `options`. The API SHALL provide `GET/POST /api/v1/bridges`, `GET/PUT/DELETE /api/v1/bridges/{id}`, `POST /api/v1/bridges/{id}/resync` and `GET /api/v1/bridges/{id}/items`.

#### Scenario: Create bridge
- **WHEN** an admin posts a valid `opcua-to-mqtt` bridge to `/api/v1/bridges`
- **THEN** the response is 201, the bridge starts, and `GET /api/v1/bridges/{id}` shows `state` and item counts

#### Scenario: Wrong connector kind
- **WHEN** an `mqtt-to-opcua` bridge names a `rest` connector as its source
- **THEN** the request fails with HTTP 422 and code `invalid_bridge`

### Requirement: Bridges own the tags they create
Bridges into OPC UA (`mqtt-to-opcua`, `sparkplug-to-opcua`) SHALL create tags with `origin: bridge:<id>`; bridges out of OPC UA SHALL create no tags. Item mappings SHALL be listed by `GET /bridges/{id}/items`, not as routes. The tag endpoints SHALL refuse to change or delete bridge tags (HTTP 409, code `managed_by_bridge`); their values MAY be written when write-back allows. Deleting a bridge SHALL delete its tags.

#### Scenario: Managed tag protected
- **WHEN** a client deletes a tag whose `origin` is `bridge:uns-in`
- **THEN** the response is HTTP 409 with code `managed_by_bridge`

#### Scenario: Bridge deletion cleans up
- **WHEN** an `mqtt-to-opcua` bridge that created 50 tags is deleted
- **THEN** those tags and their OPC UA nodes are removed, and no other tags are touched

### Requirement: Bridges stay in sync with their source
A bridge SHALL add items that appear in its source selection and remove items that disappear, either on change notifications the source supports or by re-scanning every `options.rescan_interval_s` (default 300, 0 disables). `POST /resync` SHALL force a rescan. Removed items SHALL first be marked `bad` for `options.remove_grace_s` (default 60) before deletion.

#### Scenario: New source item appears
- **WHEN** a new variable appears under a bridged OPC UA folder and the next rescan runs
- **THEN** the bridge creates the matching target item without restart

#### Scenario: Source item disappears
- **WHEN** a bridged OPC UA variable is deleted on its server and the grace period passes
- **THEN** its target item is first marked `bad`, then removed

### Requirement: Bridge size is bounded
A bridge SHALL stop adding items at `options.max_items` (default 10 000), set its state to `degraded`, and report `items_skipped`; existing items keep working.

#### Scenario: Limit reached
- **WHEN** a wildcard MQTT bridge with `max_items: 100` sees 150 distinct topics
- **THEN** 100 items exist, `items_skipped` is 50 and the bridge state is `degraded`

### Requirement: Write-back is opt-in and allow-listed
A bridge SHALL forward values only from source to target unless `options.write_back.enabled` is true. When enabled, only items matching `options.write_back.allow` (glob patterns on the item's source name, default none) SHALL accept writes in the reverse direction; others SHALL reject them and count `writes_rejected`.

#### Scenario: Write-back disabled by default
- **WHEN** an OPC UA client writes to a node created by an `mqtt-to-opcua` bridge without write-back
- **THEN** the write fails with `BadUserAccessDenied` and nothing is published

#### Scenario: Allowed write-back
- **WHEN** write-back is enabled with `allow: ["line1/cmd/*"]` and an OPC UA client writes the node mapped from `line1/cmd/start`
- **THEN** the value is published to the MQTT side

### Requirement: Write-back from OPC UA clients is asynchronous
When an OPC UA client writes a bridge-created node, the server SHALL accept the write first and the bridge SHALL then deliver it to the other protocol. If delivery fails or is not confirmed within `options.write_back.timeout_ms` (default 5000; QoS ≥ 1 broker acknowledgement for MQTT and Sparkplug), the bridge SHALL restore the node to the last value received from the source, record a `write_failed` warning and emit a `bridge` event.

#### Scenario: Broker unreachable during write
- **WHEN** an OPC UA client writes an allow-listed node of an `mqtt-to-opcua` bridge while its broker is down
- **THEN** the write returns Good, and within 5 s the node shows the previous source value again and the bridge lists `write_failed`

### Requirement: Names are mapped by shared rules
A bridge SHALL derive target names from source names by a `name_template` (placeholders per bridge type, e.g. `{path}`, `{group}`, `{node}`, `{device}`, `{metric}`), then replace characters the target forbids in each segment with `_` (MQTT: `+`, `#`, NUL; Sparkplug ids: `/`, `+`, `#`; tag names: outside `[A-Za-z0-9_-]`) and drop empty segments. OPC UA BrowseName and DisplayName SHALL keep the original segment.

#### Scenario: Sanitising an OPC UA browse name
- **WHEN** an OPC UA variable with browse path `Line 1/Temp#1` is bridged to MQTT with template `plant/{path}`
- **THEN** the topic is `plant/Line 1/Temp_1`

#### Scenario: OPC UA display keeps the original name
- **WHEN** a Sparkplug metric `Node Control/Rebirth` becomes a tag
- **THEN** the NodeId uses the sanitised `Node_Control/Rebirth` while the folder's BrowseName and DisplayName stay `Node Control`

### Requirement: Name collisions are resolved deterministically
When two items map to the same target name, the one whose source name sorts later SHALL get a suffix `_2`, `_3`, … and a `name_collision` warning SHALL be recorded. The same inputs SHALL give the same suffixes after a restart.

#### Scenario: Collision
- **WHEN** two items sanitise to the same tag name `Line1/Temp_1`
- **THEN** the second becomes `Line1/Temp_1_2` and the bridge lists a `name_collision` warning

### Requirement: Bridge status and statistics
Each bridge SHALL report `state` (`starting`, `running`, `degraded`, `stopped`, `failed`), `items`, `items_skipped`, `forwarded`, `dropped`, `writes_forwarded`, `writes_rejected`, `last_rescan` and the last 20 warnings, and SHALL emit `bridge` events on `/api/v1/stream` on state change.

#### Scenario: Status after start
- **WHEN** a bridge mirroring 12 variables has run for one rescan
- **THEN** its status shows `state` `running` and `items` 12
