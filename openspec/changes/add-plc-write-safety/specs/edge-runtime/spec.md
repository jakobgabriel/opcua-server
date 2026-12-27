# Spec Delta

## ADDED Requirements

### Requirement: Signed write commands
The central server SHALL sign every write command it sends to an edge with the fleet key, over the topic (group, edge id, device), timestamp, nonce and payload.

#### Scenario: A write at the central server
- **WHEN** an OPC UA client writes an edge's writable point at the central server
- **THEN** the DCMD has the metric `$cmd_sig` and the edge writes the value

### Requirement: Verification of write commands
An edge SHALL execute a command only when the signature verifies with the central public key, the timestamp is within `hub.edge.command_max_age_ms` of its clock, it was not signed before the edge started and the nonce was not seen before. Rebirth requests need no signature. Refused commands SHALL be reported in the edge status and audited at the edge.

#### Scenario: A forged DCMD on the broker
- **WHEN** a client with broker access publishes a DCMD for edge `cell1-ads` without a valid signature
- **THEN** the edge writes nothing to its PLC and its status reports the refused command

#### Scenario: A replayed command
- **WHEN** a correctly signed command is published a second time
- **THEN** the edge refuses the second copy

#### Scenario: A flood of forged commands
- **WHEN** many forged commands arrive within a second
- **THEN** the edge writes one audit record with their number

### Requirement: Unsigned commands during migration
An edge SHALL accept unsigned write commands only with `hub.edge.accept_unsigned_commands: true` in its local config, and SHALL log a warning at start while it is set.

#### Scenario: An edge waiting for the central upgrade
- **WHEN** an edge has `accept_unsigned_commands: true` and receives an unsigned DCMD
- **THEN** it writes the value and its status says unsigned commands are accepted

### Requirement: Local write ceiling at the edge
An edge's local config SHALL accept `hub.edge.writes: "off"` and `hub.edge.write_policy`. A write SHALL have to pass both that policy and the one from the central server. A config from the central server SHALL never make an edge writable that is locally read-only.

#### Scenario: A read-only edge
- **WHEN** an edge's local file has `writes: "off"` and the central config marks a point writable
- **THEN** the point is read-only at the central server and writes to it are refused

#### Scenario: Limits set by the plant
- **WHEN** an edge's local policy limits an address to 180 and the central config allows 500
- **THEN** a write of 200 from the central server is refused at the edge
