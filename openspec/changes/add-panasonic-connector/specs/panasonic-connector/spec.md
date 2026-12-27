# Spec Delta

## Purpose

Panasonic FP controllers over MEWTOCOL-COM: typed device addresses, batched reads, writes and their state, without a foreign library.

## ADDED Requirements

### Requirement: MEWTOCOL-COM connection
The `panasonic` connector kind SHALL speak MEWTOCOL-COM over TCP or UDP, by default on port 9094 to station 1. It SHALL degrade while commands time out, and reconnect after `reconnect_after_timeouts` timeouts in a row.

#### Scenario: Connect
- **WHEN** a `panasonic` connector is created with only a `host`
- **THEN** it connects to port 9094 over TCP and reads the PLC's status

### Requirement: Frame length
With `frame: "auto"` the connector SHALL use expansion frames when the PLC answers them, else standard frames.

#### Scenario: A PLC without expansion frames
- **WHEN** the PLC does not answer an expansion frame at connect
- **THEN** the connector runs, and reads 100 words with several standard frames

### Requirement: Checked replies
A reply with a wrong checksum, another station or command, or another number of values than asked for SHALL NOT give a good value. A reply that arrives after its command timed out SHALL NOT be used as the answer to another command.

#### Scenario: A slow PLC over UDP
- **WHEN** every reply comes later than `timeout_ms` and different addresses are read one after the other
- **THEN** no address gets the value of another one

### Requirement: Typed device addresses
Addresses SHALL be `<device><number>[.<bit>][:<type>[:<order>]]` in the PLC's notation. An address that does not fit its device SHALL be refused with 422 before anything is sent.

#### Scenario: Relays
- **WHEN** `R10A` and `R10A:int16` are read
- **THEN** the first is relay A of word 10 and the second is refused

### Requirement: Batched reads
Neighbouring addresses of a device SHALL be read with one command. When the PLC refuses it, the addresses SHALL be read one by one, so that only those the PLC refuses are bad.

#### Scenario: One bad address
- **WHEN** a read has `DT0`, `DT1` and an address past the end of the memory
- **THEN** `DT0` and `DT1` are good and the third is bad with the PLC's reason

### Requirement: Writes
Outputs, relays and words SHALL be writable; inputs, contacts and bits of words SHALL be refused with 422. A value of several words SHALL be written with one command.

#### Scenario: A float
- **WHEN** a client writes -2.5 to `DT10:float32`
- **THEN** DT10 and DT11 change with one command, the low word in DT10

### Requirement: Mode and errors
The connector SHALL read the operating mode and the self-diagnostic error every `status_interval_ms`. In PROG it SHALL be degraded and values uncertain. With an error it SHALL be degraded with the number, and values stay good.

#### Scenario: PROG
- **WHEN** the PLC is switched to PROG and back to RUN
- **THEN** values are uncertain in between and good again after

### Requirement: FP point bridge
The `panasonic-to-opcua` bridge SHALL make a list of declared points into OPC UA variables, polled at their rates, with scaling and write-back of `writable` points.

#### Scenario: A setpoint
- **WHEN** an OPC UA client writes 4 to a point with `scale: 0.1` on `DT201`
- **THEN** DT201 holds 40
