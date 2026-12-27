# Spec Delta

## Purpose

Keyence KV controllers over Host Link: typed device addresses, batched reads, writes and their state, without a foreign library.

## ADDED Requirements

### Requirement: Host Link connection
The `keyence` connector kind SHALL speak Host Link over TCP or UDP, by default on port 8501. It SHALL degrade while commands time out, and reconnect after `reconnect_after_timeouts` timeouts in a row.

#### Scenario: Connect
- **WHEN** a `keyence` connector is created with only a `host`
- **THEN** it connects to port 8501 over TCP and logs the PLC's model

### Requirement: Late replies are not mixed up
A reply that arrives after its command timed out SHALL NOT be used as the answer to another command.

#### Scenario: A slow PLC over UDP
- **WHEN** every reply comes later than `timeout_ms` and different addresses are read one after the other
- **THEN** no address gets the value of another one

### Requirement: Typed device addresses
Addresses SHALL be `<device><number>[.<bit>][:<type>[:<order>]]` in the PLC's notation. An address that does not fit its device SHALL be refused with 422 before anything is sent.

#### Scenario: Relays
- **WHEN** `MR1015` and `MR1016` are read
- **THEN** the first is relay 15 of channel 10 and the second is refused

### Requirement: Batched reads
Neighbouring addresses of a device SHALL be read with one command. When the PLC refuses it, the addresses SHALL be read one by one, so that only those the PLC refuses are bad.

#### Scenario: One bad address
- **WHEN** a read has `DM0`, `DM1` and an address past the end of the memory
- **THEN** `DM0` and `DM1` are good and the third is bad with the PLC's reason

### Requirement: Writes
Relays, words and 32-bit devices SHALL be writable; contacts, trimmers and bits of words SHALL be refused with 422. A value of several words SHALL be written with one command.

#### Scenario: A float
- **WHEN** a client writes -2.5 to `DM10:float32`
- **THEN** DM10 and DM11 change with one command, the low word in DM10

### Requirement: Mode and errors
The connector SHALL read the operating mode and the error number every `status_interval_ms`. In PROGRAM it SHALL be degraded and values uncertain. With an error it SHALL be degraded with the number, and values stay good.

#### Scenario: PROGRAM
- **WHEN** the PLC is switched to PROGRAM and back to RUN
- **THEN** values are uncertain in between and good again after

### Requirement: KV point bridge
The `keyence-to-opcua` bridge SHALL make a list of declared points into OPC UA variables, polled at their rates, with scaling and write-back of `writable` points.

#### Scenario: A setpoint
- **WHEN** an OPC UA client writes 4 to a point with `scale: 0.1` on `DM201`
- **THEN** DM201 holds 40
