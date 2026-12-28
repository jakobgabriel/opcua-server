# Spec Delta

## Purpose

Several OPC UA variables from one JSON message.

## ADDED Requirements

### Requirement: Fields of a message
A topic entry with `fields` SHALL give one tag per field and topic, named `<topic>/<field>`. A message SHALL be parsed once, however many fields there are. `fields` and `extract` in one entry SHALL be refused.

#### Scenario: State of a vehicle
- **WHEN** `vda5050/v3/KIT/0001/state` arrives and three fields are configured
- **THEN** three tags below that topic hold their values

### Requirement: Missing fields
A field that a message lacks SHALL make its tag bad, unless it is `optional`: then the tag SHALL keep its last value, and SHALL NOT be created before the field is first seen.

#### Scenario: A vehicle without position
- **WHEN** no message has `/mobileRobotPosition/x` and the field is optional
- **THEN** no tag `X` exists and the other fields are good

### Requirement: Source time
With `timestamp` configured, the source timestamp of all fields SHALL be the message's own ISO 8601 time. A time that cannot be parsed SHALL be replaced by the time of arrival and counted.

#### Scenario: Late message
- **WHEN** a message arrives ten seconds after its `timestamp`
- **THEN** the variables carry the message's time

### Requirement: Limits
The number of fields per entry SHALL be limited, and `max_items` SHALL count every field.

#### Scenario: Too many vehicles
- **WHEN** new topics would exceed `max_items`
- **THEN** their fields are skipped and counted, and the bridge is degraded
