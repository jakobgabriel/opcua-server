# Spec Delta

## Purpose

Unitronics Vision and Samba controllers over PCOM/TCP: typed addresses, batched reads and writes, without a foreign library.

## ADDED Requirements

### Requirement: PCOM connection
The `unitronics` connector kind SHALL speak PCOM over TCP, by default on port 20256, and SHALL ask for the PLC's identification when it connects. It SHALL degrade while requests time out, and reconnect after `reconnect_after_timeouts` timeouts in a row.

#### Scenario: A wrong unit id
- **WHEN** no PLC with the configured `unit_id` answers
- **THEN** the connector does not run, and its error names the unit id

#### Scenario: A closed connection
- **WHEN** the PLC closed the connection while it was idle and an address is read
- **THEN** the connector connects again and the read is good

### Requirement: Checked replies
A reply with another message id SHALL be dropped. A reply with a wrong checksum, unit, command or number of values SHALL NOT give a good value. Bytes that are no PCOM message SHALL end the connection.

#### Scenario: A slow PLC
- **WHEN** every reply comes later than `timeout_ms` and different addresses are read one after the other
- **THEN** no address gets the value of another one, and none is put in quarantine

### Requirement: Typed addresses
Addresses SHALL be `<operand><number>[.preset][:<type>]`. An address or type that does not fit its operand SHALL be refused with 422 before anything is sent.

#### Scenario: Floating point
- **WHEN** MF0 holds 12.5 and is read
- **THEN** the value is 12.5

### Requirement: Batched reads
Neighbouring addresses of an operand SHALL be read with one request of at most 120 16-bit units or 255 bits. When the PLC does not serve it, the addresses SHALL be read one by one, so that only those it does not serve are bad.

#### Scenario: An operand the PLC does not have
- **WHEN** a read has two operands the PLC has and one it does not have, and the PLC leaves such requests unanswered
- **THEN** the two are good, the third is bad and put in quarantine, and the connector keeps running

### Requirement: Writes
Bits, outputs, integers, longs, double words and memory floats SHALL be writable; inputs, timers, counters and system floats SHALL be refused with 422. A value the type cannot hold SHALL be refused with 422. A write SHALL be sent once and SHALL fail when it is not confirmed.

#### Scenario: A value out of range
- **WHEN** a client writes 40000 to `MI1`
- **THEN** the write is refused and nothing is sent

### Requirement: PLC point bridge
The `unitronics-to-opcua` bridge SHALL make a list of declared points into OPC UA variables, polled at their rates, with scaling and write-back of `writable` points.

#### Scenario: A setpoint
- **WHEN** an OPC UA client writes 4 to a point with `scale: 0.1` on `MI201`
- **THEN** MI201 holds 40
