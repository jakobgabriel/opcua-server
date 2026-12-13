# Spec Delta

## Purpose

Reads, writes and subscribes to Beckhoff TwinCAT variables over ADS.

## ADDED Requirements

### Requirement: ADS symbol addresses
The `ads` kind SHALL accept TwinCAT symbol names with members and array indexes (`GVL.motor.speed`, `MAIN.levels[3]`) and raw `ig=<n>,io=<n>:<type>` addresses. An address the PLC does not know SHALL make that value `bad`.

#### Scenario: A member of a structure
- **WHEN** a route reads `plc1:GVL.motor.speed` and the PLC holds 12.5 there
- **THEN** the tag value is 12.5 with quality `good`

### Requirement: Batched reads
A read of several `ads` addresses SHALL use ADS sum read requests of at most 500 variables each, and a variable the PLC refuses SHALL make only that value `bad`.

#### Scenario: Many points, few requests
- **WHEN** 1200 variables are read together
- **THEN** the PLC receives three sum read requests

### Requirement: Device notifications
A subscription SHALL use an ADS device notification on change (`cycle_time_ms`), delivering the PLC timestamp, up to `max_notifications` per connection; subscriptions above it SHALL be polled with sum reads every `poll_interval_ms`.

#### Scenario: A change in the PLC
- **WHEN** a route subscribes `plc1:MAIN.counter` and the PLC changes it
- **THEN** the tag gets the new value without waiting for a poll

### Requirement: Browse of large programs
Browse SHALL list the symbol tree from the uploaded symbol and datatype tables, without a request per item, and SHALL build only the requested page.

#### Scenario: 100,000 symbols
- **WHEN** a client browses a global variable list with 50,000 variables
- **THEN** it receives the first 1000 items, `total` 50000 and `next_offset` 1000

### Requirement: Runtime state
A runtime that is not in RUN SHALL degrade the connector and make read values `uncertain`, and subscribed values SHALL be delivered again as `uncertain` (a stopped PLC sends no notifications); back in RUN the connector SHALL be `running` again and subscribed values `good`. A change of the symbol version (online change, download) SHALL reload the symbols and register the subscriptions again.

#### Scenario: PLC stopped
- **WHEN** the TwinCAT runtime goes to STOP
- **THEN** the connector is `degraded`, and values read and subscribed are `uncertain`

### Requirement: ADS point bridge
`ads-to-opcua` SHALL publish declared points as bridge-owned tags, each a subscription on the connector (device notifications, or polling with `source.mode: poll`), with optional `scale`/`offset` and write-back for points marked `writable`. It SHALL share no code with the other point bridges.

#### Scenario: Write-back
- **WHEN** an OPC UA client writes 40 to a writable point `GVL.setpoint`
- **THEN** the PLC variable is 40
