# Spec Delta

## ADDED Requirements

### Requirement: Write policy per PLC connector
Every PLC and device connector (`modbus`, `s7`, `s7plus`, `ads`, `fins`, `melsec`, `cip`, `pccc`, `bacnet`) SHALL accept a `write_policy` with `mode` (`read_only`, `allowlist`, `open`), `allow` and `deny` address patterns. The runtime SHALL check the policy for every write before the kind sends anything to the PLC, whatever the path (API, route, bridge, edge command). `deny` SHALL win over `allow`.

#### Scenario: An address outside the allowlist
- **WHEN** connector `press1` has `mode: allowlist` and `allow: ["DB10.*"]` and the API writes `DB20.DBW0`
- **THEN** the write is refused with 403, nothing is sent to the PLC, and the audit names the policy

#### Scenario: A read-only connector behind a route
- **WHEN** a route writes tag `Line1/Out` to `press1:DB10.DBW0`, `press1` has `mode: read_only` and an OPC UA client writes `Line1/Out`
- **THEN** nothing is sent to the PLC, the route reports the error and the audit names the OPC UA user and the route

#### Scenario: Bridge points the policy forbids
- **WHEN** a bridge point with `writable: true` has an address the policy forbids
- **THEN** its OPC UA node is read-only and the bridge logs why

### Requirement: Address patterns
Patterns SHALL know `*` and `?`, ignore case and match the address as written.

#### Scenario: An array index
- **WHEN** `allow` is `["MAIN.a[1]"]` and a client writes `main.a[1]`
- **THEN** the pattern matches, and `MAIN.a1` does not

### Requirement: Connectors without a policy
A connector without a `write_policy` SHALL accept every write, and the server SHALL log a warning at start that names it.

#### Scenario: An existing configuration
- **WHEN** the server starts with a `modbus` connector that has no `write_policy`
- **THEN** writes work as before, the log names the connector, and `GET /api/v1/writes` lists it in `without_policy`

### Requirement: Live policy changes
A changed policy SHALL take effect without a reconnect.

#### Scenario: Taking a point out of the allowlist
- **WHEN** an address is removed from `allow` while a bridge has a writable point for it
- **THEN** the point becomes a read-only node and the connection to the PLC stays up

### Requirement: Methods that change a device
A connector method that changes the device SHALL, once the connector has a write policy, be refused with 403 unless `allow` has a matching `call:<method>` entry; `*` SHALL NOT cover methods. Methods that only read SHALL not be affected.

#### Scenario: A raw request under an open policy
- **WHEN** a `modbus` connector has `mode: open` and a client calls `raw_request`
- **THEN** the call is refused with 403 and audited

### Requirement: Value limits
A write policy SHALL accept limits per address pattern: `min`, `max`, `max_step` (largest change from the value in the PLC, read just before the write) and `values` (allowed values). A value outside a limit SHALL be refused with 422. When the present value for `max_step` cannot be read, nothing SHALL be written. A bridge point whose write is refused SHALL show the PLC's value again.

#### Scenario: A step too large
- **WHEN** `Motor1.Setpoint` reads 1000, its limit has `max_step: 200`, and a client writes 1400
- **THEN** the write is refused with 422 and the message names the limit

### Requirement: Rate limits
A write policy SHALL accept `rate.per_second` per connector and `rate.per_address_ms` per address. Writes beyond them SHALL be refused with 429, not queued.

#### Scenario: A client writing in a loop
- **WHEN** a client writes the same address every 10 ms and `per_address_ms` is 250
- **THEN** at most four writes per second reach the PLC and the others are refused with 429

### Requirement: PLC state interlock
`refuse_when` SHALL accept `program`, `fault` and `unknown` for kinds that can read the state of the PLC. The state SHALL be read from the PLC right before each write. In a listed state the write SHALL be refused with 409; when the PLC does not answer, nothing SHALL be written.

#### Scenario: A Logix controller in PROGRAM mode
- **WHEN** a `cip` connector has `refuse_when: ["program"]` and the controller is in PROGRAM mode
- **THEN** writes are refused with 409 until it is back in RUN, also when nothing else reads from the connector

### Requirement: Verified writes
With `verify: true` the runtime SHALL read the address back after a successful write and report a mismatch as a failed write in the response and the audit.

#### Scenario: The PLC program overwrites the value
- **WHEN** a write sets `DB10.DBW0` to 5 and the read-back returns 0
- **THEN** the write reports a mismatch with both values

### Requirement: OPC UA write rights
`auth.writes` SHALL decide which OPC UA sessions may write variables and call methods outside namespace 0: `anyone` (the default), `authenticated` (not anonymous) or `role` (users with role `operator` or `hub`). With `auth.writes_need_encryption` only sessions over SignAndEncrypt SHALL be allowed to. The refusal SHALL be the status of the write or call, and `UserAccessLevel` SHALL show it.

#### Scenario: An anonymous session
- **WHEN** `auth.writes` is `authenticated` and an anonymous session writes a writable tag
- **THEN** the write is refused with `BadUserAccessDenied` and the tag keeps its value

#### Scenario: A signed but not encrypted session
- **WHEN** `auth.writes_need_encryption` is on and an operator writes over an endpoint with mode Sign
- **THEN** the write is refused with `BadUserAccessDenied`

### Requirement: Tags a user may write
A user SHALL accept `write_tags`, patterns of the only tags and gateway methods the user may write and call.

#### Scenario: A panel for one line
- **WHEN** user `hmi-line1` has `write_tags: ["Line1/*"]` and writes `Line2/Setpoint`
- **THEN** the write is refused with `BadUserAccessDenied`

### Requirement: Token scopes
An operator token SHALL accept `scopes` with `connectors` and `tags` patterns. A direct write or call outside them SHALL be refused with 403. A value written to a tag SHALL NOT reach a device through a route or bridge when `connectors` is given and does not include that connector. A scoped token whose name is not unique SHALL stop the start.

#### Scenario: A token for one line
- **WHEN** token `line1-hmi` has `scopes.connectors: ["line1*"]` and writes to `press2`
- **THEN** the write is refused with 403

#### Scenario: Through a route
- **WHEN** that token may write tag `To2`, which a route writes to `press2`
- **THEN** nothing is sent to `press2` and the audit has the refusal with the token's name

### Requirement: Write audit
Every write attempt to a PLC SHALL be recorded with time, connector, address, value, previous value if it was read, origin (token name, OPC UA user, source address of a connector, gateway method), the route or bridge that carried it, and result. Recording SHALL never block or fail a write.

#### Scenario: Who changed the setpoint
- **WHEN** OPC UA user `alice` writes 1200 to bridge point `Line1/Motor/Setpoint`
- **THEN** the audit holds a record with user `alice`, the connector, the PLC address, 1200, the bridge and `written`, and with `record_previous` the previous value

### Requirement: Audit outputs
Audit records SHALL be logged as JSON lines and kept in a bounded ring buffer readable at `GET /api/v1/audit/writes` (role `admin`, paged, filtered by connector, address pattern, origin and time). A rotated file and OPC UA `AuditWriteUpdateEventType` events SHALL be optional outputs.

#### Scenario: Reading the audit
- **WHEN** an admin asks for `GET /api/v1/audit/writes?connector=press1&limit=50`
- **THEN** the newest 50 records of `press1` come back with a cursor for the next page

### Requirement: Write freeze
`POST /api/v1/writes/freeze` (role `admin`, with a reason) SHALL refuse every PLC write until `POST /api/v1/writes/unfreeze`. The state SHALL survive a restart when `hub.persist` is on, and show in `/healthz` and the health nodes.

#### Scenario: Freeze during an incident
- **WHEN** an admin freezes writes and an OPC UA client writes a bridge point
- **THEN** the client gets `BadUserAccessDenied`, nothing is sent to the PLC, the point keeps the PLC's value, and after a restart writes are still frozen

### Requirement: Four-eyes writes
A limit with `four_eyes: true` SHALL hold an API write and answer 202 with a hold id and expiry. Only a different token with role `operator` SHALL be able to confirm it; an expired or rejected hold SHALL not be written.

#### Scenario: Confirmed by a second person
- **WHEN** token `op-a` writes `Recipe.Mode` = 2 and token `op-b` confirms the hold within 60 s
- **THEN** the value is written once and the audit names both tokens

#### Scenario: Confirming one's own write
- **WHEN** token `op-a` tries to confirm its own hold
- **THEN** the confirmation is refused with 403

#### Scenario: Nobody confirms
- **WHEN** a hold is not confirmed before `expires_at`
- **THEN** nothing is written, the audit has a record `expired`, and a later confirmation is refused with 404

### Requirement: Checks around a four-eyes write
Everything the write policy, the freeze and the token scopes ask SHALL be checked again at the confirmation, which SHALL be usable once and SHALL not put the write into an offline queue.

#### Scenario: Frozen meanwhile
- **WHEN** writes are frozen after a write was put on hold, and a second token confirms it
- **THEN** the confirmation is refused with `writes_frozen` and nothing is written

### Requirement: No other way to a four-eyes address
Writes to such addresses by any other way (OPC UA, routes, bridges, methods) SHALL be refused, and bridge points of such addresses SHALL be read-only.

#### Scenario: Another way to the address
- **WHEN** a route writes a four-eyes address
- **THEN** the write is refused with `needs_confirmation` and audited
