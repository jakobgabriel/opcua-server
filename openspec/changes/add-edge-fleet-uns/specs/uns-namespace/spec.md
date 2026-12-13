# Spec Delta

## ADDED Requirements

### Requirement: One OPC UA namespace by UNS path
The central part SHALL place the metrics of every registered edge in one namespace, `urn:opcua-server:uns`, at the edge's UNS path, with string NodeIds built from that path, independent of the Sparkplug group, the container and the aliases.

#### Scenario: A machine moves to another Sparkplug group
- **WHEN** an edge is redeployed in another Sparkplug group with the same UNS path
- **THEN** its variables keep their NodeIds and OPC UA subscriptions keep receiving values

#### Scenario: Browsing the plant
- **WHEN** a client browses `Objects/Hub/UNS`
- **THEN** it finds folders by site, area, line and cell, and below each machine its variables with type, unit and range from the BIRTH

### Requirement: Reads from memory, writes to the PLC
The central part SHALL answer OPC UA reads from its last received values. An OPC UA write to a writable variable SHALL be sent to the edge as a Sparkplug command and SHALL be answered when the written value comes back, or with `BadTimeout` after `write_timeout_ms`.

#### Scenario: A setpoint
- **WHEN** a client writes 55.0 to a writable setpoint and the edge writes it to the PLC
- **THEN** the write succeeds when DDATA with 55.0 arrives

#### Scenario: An offline edge
- **WHEN** a client writes to a variable of an edge whose node is dead
- **THEN** the write fails at once and no command is queued

### Requirement: Quality of an edge's data
Values of an edge SHALL become `UncertainLastUsableValue` when its node or device dies or its status goes offline, and good again with its next BIRTH.

#### Scenario: An edge container stops
- **WHEN** an edge's container is stopped and its NDEATH arrives
- **THEN** its variables keep their last values with quality `UncertainLastUsableValue`
