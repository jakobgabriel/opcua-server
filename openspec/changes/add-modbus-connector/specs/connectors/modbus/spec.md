# Spec Delta

## Purpose

Connects the hub to Modbus TCP and RTU devices, so registers and coils can feed tags and tags
can write registers and coils.

## ADDED Requirements

### Requirement: Modbus connector kind
The gateway SHALL provide a connector kind `modbus` with the capabilities `read` and `write`. In `mode: tcp` (the default) it SHALL connect to `host`:`port` (default 502). In `mode: rtu` it SHALL use the serial `device` with `baud`, `parity`, `data_bits` and `stop_bits`. The kind's schema SHALL require `host` in TCP mode and `device` in RTU mode.

#### Scenario: Kind is listed
- **WHEN** a client calls `GET /api/v1/connector-kinds`
- **THEN** the list contains `modbus` with capabilities `read` and `write` and its config schema

#### Scenario: Incomplete RTU connector
- **WHEN** a configuration has a `modbus` connector with `mode: rtu` and no `device`
- **THEN** `--validate` reports `/hub/connectors/<n>/config/device` and exits 1

### Requirement: Modbus addresses
A `modbus` address SHALL be `[<unit>/]<table>/<offset>[:<type>[:<order>]]`:
- `unit` is 0–255 and defaults to the connector's `unit_id`;
- `table` is `coil`, `di`, `ir` or `hr`;
- `offset` counts from the connector's `address_base` (0 or 1);
- `type` is `bool` for coils and discrete inputs; for registers it is `int16`, `uint16` (the default), `int32`, `uint32`, `int64`, `uint64`, `float32`, `float64` or `string<n>` with n bytes;
- `order` is `abcd`, `cdab`, `badc` or `dcba` and defaults to the connector's `byte_order`.

An invalid address SHALL be refused with 422 `invalid_address`. Discrete inputs and input registers SHALL be refused as write targets.

#### Scenario: Word-swapped float
- **WHEN** holding registers 10–11 hold `0x0000 0x41AC` and a route reads `1/hr/10:float32:cdab`
- **THEN** the target tag receives 21.5

#### Scenario: Read-only table as target
- **WHEN** a client creates a route whose target is `plc:1/di/2`
- **THEN** the request fails with 422

### Requirement: Batched polling
Routes from a `modbus` source SHALL poll it at their `poll_interval_ms`. A read of several addresses SHALL merge addresses of the same unit and table that are at most `max_gap` registers apart into one request of at most `max_registers` registers or `max_bits` bits. When a merged request draws a Modbus exception, its addresses SHALL be read one at a time.

#### Scenario: One bad address in a batch
- **WHEN** a client reads `1/hr/98`, `1/hr/99` and `1/hr/100` from a device whose holding registers end at 99
- **THEN** the first two values are `good` and the third is `bad`

### Requirement: Writes
Writes SHALL go to coils and holding registers: one coil or register with function 5 or 6 (15 or 16 when `single_write` is false), wider values with function 16. A value that does not fit the address's type SHALL be refused with 422 before anything is sent.

#### Scenario: Tag drives a setpoint
- **WHEN** a route goes from tag `MB/Setpoint` to `mb:1/hr/40:float32:cdab` and the tag is written with 12.5
- **THEN** holding registers 40–41 become `0x0000 0x4148`

#### Scenario: Out of range
- **WHEN** a client writes 40000 to `hr/50:int16`
- **THEN** the request fails with 422 and nothing is sent

### Requirement: Error handling
A Modbus exception, a CRC error or a timeout SHALL make the affected values `bad` and SHALL fail a write with 502, without dropping the connection. Any other communication error SHALL move the connector to `reconnecting`. Writes made while reconnecting SHALL fail with 503 unless `max_queue` is above 0.

#### Scenario: Device restarts
- **WHEN** the Modbus server goes away and comes back
- **THEN** the connector leaves `running`, writes in between fail with 503, and polling resumes once it reconnects
