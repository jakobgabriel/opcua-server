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
A `modbus` address SHALL be `[<unit>/]<table>/<offset>[:<type>[:<order>]]`, as listed in the connector docs: `unit` defaults to `unit_id`, `table` is `coil`, `di`, `ir` or `hr`, `offset` counts from `address_base`, `type` defaults to `bool` or `uint16`, and `order` defaults to `byte_order`. An invalid address SHALL be refused with 422 `invalid_address`.

#### Scenario: Word-swapped float
- **WHEN** holding registers 10–11 hold `0x0000 0x41AC` and a route reads `1/hr/10:float32:cdab`
- **THEN** the target tag receives 21.5

#### Scenario: Read-only table as target
- **WHEN** a client creates a route whose target is `plc:1/di/2`
- **THEN** the request fails with 422

### Requirement: Unit ids per mode
TCP connectors SHALL accept units 0–247 and 255. RTU connectors SHALL accept units 0–247, with unit 0 (broadcast) as a write target only. An RTU broadcast write SHALL succeed without waiting for a reply.

#### Scenario: Unit out of range
- **WHEN** a client reads `250/hr/1` from a TCP connector
- **THEN** the request fails with 422

#### Scenario: Broadcast
- **WHEN** a client writes 42 to `0/hr/5` on an RTU connector
- **THEN** the request succeeds and the device has register 5 = 42

### Requirement: Batched polling
Routes from a `modbus` source SHALL poll it at their `poll_interval_ms`, defaulting to the connector's `poll_interval_ms`. A read of several addresses SHALL merge addresses of the same unit and table that are at most `max_gap` registers apart into one request of at most `max_registers` registers or `max_bits` bits. When a merged request draws a Modbus exception, its addresses SHALL be read one at a time.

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
A Modbus exception, a CRC error or a timeout SHALL make the affected values `bad` and fail a write with 502. While requests time out the connector SHALL be `degraded`. After `reconnect_after_timeouts` timeouts in a row (default 3 on TCP, 0 = never on RTU) it SHALL reconnect. Any other communication error SHALL move the connector to `reconnecting`. Writes made while reconnecting SHALL fail with 503 unless `max_queue` is above 0.

#### Scenario: Device stops answering
- **WHEN** a TCP device keeps the connection open but stops answering
- **THEN** the connector becomes `degraded`, its values `bad`, then `reconnecting`, and `running` again once the device answers

#### Scenario: Device restarts
- **WHEN** the Modbus server goes away and comes back
- **THEN** the connector leaves `running`, writes in between fail with 503, and polling resumes once it reconnects

### Requirement: modbus-to-opcua bridge
A bridge of type `modbus-to-opcua` SHALL make every point of `source.points` a bridge-owned tag named by `target.name_template` (default `{root}/{connector}/{name}`). It SHALL read all points with one connector read every `poll_interval_ms` (the bridge's, else the connector's, else 1000). A point's datatype SHALL follow its register type unless `datatype`, `scale` or `offset` is given. `writable` points on coils and holding registers SHALL accept OPC UA writes, transformed back by `scale`/`offset`. Duplicate names, invalid addresses, `writable` read-only tables and a transform on a string or boolean point SHALL be refused with 422.

#### Scenario: Points in one batch
- **WHEN** a bridge declares holding registers 0, 1 and 2–3, a coil, a discrete input and an unmapped register
- **THEN** each poll sends four requests, and the unmapped point's tag is `bad`

#### Scenario: Scaled setpoint
- **WHEN** an OPC UA client writes 22.5 to a point at `hr/1` with `scale: 0.1` and `writable: true`
- **THEN** holding register 1 becomes 225 and the points are read again

#### Scenario: Connection lost
- **WHEN** the connector loses its connection
- **THEN** the bridge's tags become `uncertain` and turn `good` again after it reconnects
