# Spec Delta

## ADDED Requirements

### Requirement: Signed write commands
The central server SHALL sign every write command it sends to an edge with the fleet key, over the edge id, device, timestamp, nonce and the written metrics. An edge SHALL execute a command only when the signature verifies with the central public key, the timestamp is within `hub.edge.command_max_age_ms` of its clock and the nonce was not seen in that window. Refused commands SHALL be reported in the edge status and audited at the edge.

#### Scenario: A forged DCMD on the broker
- **WHEN** a client with broker access publishes a DCMD for edge `cell1-ads` without a valid signature
- **THEN** the edge writes nothing to its PLC and its status reports the refused command

#### Scenario: A replayed command
- **WHEN** a correctly signed command is published a second time
- **THEN** the edge refuses the second copy

### Requirement: Unsigned commands during migration
An edge SHALL accept unsigned write commands only with `hub.edge.accept_unsigned_commands: true` in its local config, and SHALL log a warning at start while it is set.

#### Scenario: An edge waiting for the central upgrade
- **WHEN** an edge has `accept_unsigned_commands: true` and receives an unsigned DCMD
- **THEN** it writes the value and its status says unsigned commands are accepted

### Requirement: Local write ceiling at the edge
An edge's local config SHALL accept `hub.edge.writes: "off"` and a `write_policy`. The effective policy SHALL be the intersection of the local and the central one; a config from the central server SHALL never make an edge writable that is locally read-only.

#### Scenario: A read-only edge
- **WHEN** an edge's local file has `writes: "off"` and the central config marks a point writable
- **THEN** the point is read-only at the central server and writes to it are refused
