# Spec Delta

## Purpose

Provides the hub's single internal data model — named, typed tags with value, quality and timestamps —
and makes every tag visible as a variable node on the local OPC UA server.

## ADDED Requirements

### Requirement: Tags have a fixed schema
A tag SHALL have `name` (unique, path-like, segments `[A-Za-z0-9_-]+` joined by `/`, max 255 chars), a `datatype`, `access` (`read` or `readwrite`, default `readwrite`), optional `unit`, `description` and `display_path` (original names per path segment, used for OPC UA BrowseName/DisplayName), and a current value record (`value`, `quality`, `source_ts`, `server_ts`).

#### Scenario: Create tag
- **WHEN** a client posts `{"name": "Line1/Speed", "datatype": "double", "unit": "m/min"}` to `/api/v1/tags`
- **THEN** the tag exists with `quality` `uncertain` and `value` null until its first write

#### Scenario: Bad name
- **WHEN** a client creates a tag named `Line1//Speed`
- **THEN** the request fails with HTTP 422 and error code `invalid_name`

#### Scenario: Original names kept for display
- **WHEN** a tag `Line_1/Temp` is created with `display_path: ["Line 1", "Temp"]`
- **THEN** its OPC UA folder has BrowseName and DisplayName `Line 1` while the NodeId uses `Line_1/Temp`

### Requirement: Supported datatypes
Tag `datatype` SHALL be one of `bool`, `int8`, `int16`, `int32`, `int64`, `uint8`, `uint16`, `uint32`, `uint64`, `float`, `double`, `string`, `datetime`, `guid`, `bytes` (base64 in JSON) or `json`, or an array of one of these written `<type>[]`. Each SHALL map to the matching OPC UA built-in DataType (`json` to String).

#### Scenario: Array tag
- **WHEN** a tag is created with datatype `int16[]` and written `[1, 2, 3]`
- **THEN** its OPC UA node has DataType Int16, ValueRank 1 and value `[1, 2, 3]`

#### Scenario: Unknown datatype
- **WHEN** a tag is created with datatype `decimal`
- **THEN** the request fails with HTTP 422 and code `invalid_datatype`

### Requirement: Writes are coerced to the tag datatype
A write to a tag SHALL convert the given value to the tag's datatype when the conversion is lossless or a documented numeric conversion (string-to-number parsing, int-to-float, float-to-int only if integral). Otherwise the write SHALL be rejected and the stored value left unchanged.

#### Scenario: Numeric string accepted
- **WHEN** a client writes `"12.5"` to a `double` tag
- **THEN** the tag value is `12.5`

#### Scenario: Incompatible value rejected
- **WHEN** a client writes `"abc"` to an `int32` tag
- **THEN** the request fails with HTTP 422 and error code `type_mismatch`, and the previous value remains

### Requirement: Tags are exposed on the local OPC UA server
For each tag the local OPC UA server SHALL hold a variable node with NodeId `ns=<hub-ns>;s=<tag name>` under the folder `Objects/Hub`, with intermediate folders for each `/` path segment, the matching OPC UA built-in DataType, and the `EngineeringUnits` property when `unit` is set. The node's value, StatusCode and SourceTimestamp SHALL follow the tag within 100 ms of a change.

#### Scenario: Tag visible to OPC UA clients
- **WHEN** tag `Line1/Speed` is written with `42.0` via the REST API
- **THEN** an OPC UA client reading `ns=<hub-ns>;s=Line1/Speed` gets `42.0` with status `Good`, and an existing subscription on that node receives a data change

#### Scenario: Tag deleted
- **WHEN** a client deletes tag `Line1/Speed`
- **THEN** the node is removed from the OPC UA address space and empty parent folders created for it are removed too

### Requirement: OPC UA client writes reach the tag registry
When a tag's `access` is `readwrite`, a write from an OPC UA client to its node SHALL update the tag and trigger routes that use the tag as a source. When `access` is `read`, OPC UA clients other than the hub SHALL NOT be able to write the node (UserAccessLevel without CurrentWrite), while the hub can still update it.

#### Scenario: OPC UA write triggers route
- **WHEN** an OPC UA client writes `true` to node `ns=<hub-ns>;s=Line1/Start` and a route publishes `Line1/Start` to MQTT
- **THEN** the tag value becomes `true` and the MQTT message is published

#### Scenario: Read-only tag
- **WHEN** an OPC UA client writes to a tag node whose `access` is `read`
- **THEN** the write fails with `BadUserAccessDenied` and the tag is unchanged

### Requirement: Tag history is kept when historizing is on
When the server's `historizing.enabled` is true, every tag value change SHALL be historized on its OPC UA node and SHALL be retrievable through `GET /api/v1/tags/{name}/history?from=&to=&limit=`.

#### Scenario: History query
- **WHEN** historizing is enabled and tag `Line1/Speed` was written 3 times
- **THEN** the history endpoint returns those 3 values in timestamp order

### Requirement: Only the hub manages nodes on the server
The OPC UA server SHALL allow AddNodes, DeleteNodes, AddReferences and DeleteReferences only to sessions authenticated as a user with role `hub`, and only inside the hub namespace. All other sessions SHALL receive `BadUserAccessDenied`, unless the server config sets `auth.allow_node_management_all: true`.

#### Scenario: Ordinary client cannot add nodes
- **WHEN** an anonymous or ordinary user session calls AddNodes on the server
- **THEN** the call fails with `BadUserAccessDenied`

#### Scenario: Hub user limited to its namespace
- **WHEN** the hub session calls DeleteNodes on a demo node in `urn:opcua-server:demo`
- **THEN** the call fails with `BadUserAccessDenied`
