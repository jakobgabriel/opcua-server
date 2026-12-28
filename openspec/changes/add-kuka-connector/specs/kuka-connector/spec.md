# Spec Delta

## Purpose

Variables of KUKA robot controllers without an OPC UA option, as tags and OPC UA variables.

## ADDED Requirements

### Requirement: Reading KRL variables
The connector SHALL read variables by name and match each reply to its request by the message id. A reply with an error tail SHALL make that address bad and SHALL NOT affect others.

#### Scenario: Unknown variable
- **WHEN** one of three addresses names a variable the robot does not have
- **THEN** that one is bad and the other two are good

### Requirement: Structures read once
All points that name members of the same variable SHALL be filled from one request per poll.

#### Scenario: Axis values
- **WHEN** `$AXIS_ACT.A1` to `$AXIS_ACT.A6` are polled
- **THEN** one request is sent and the six values belong to the same moment

### Requirement: No writes by default
Writes SHALL be refused unless a write policy allows the address. The connector SHALL NOT offer to start, stop or select programs.

#### Scenario: Write without a policy
- **WHEN** a client writes `$OV_PRO` and no write policy allows it
- **THEN** the write is refused and nothing is sent to the robot

### Requirement: Untrusted replies
Lengths in a reply SHALL be checked against the bytes received and a fixed limit. Text that is no KRL value SHALL make the address bad.

#### Scenario: A length beyond the message
- **WHEN** a reply announces a value longer than its content
- **THEN** the connection is closed and opened again, and no byte outside the message is read
