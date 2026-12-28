# Spec Delta

## Purpose

Saia PCD controllers over Ether-S-Bus: typed addresses, batched reads, writes and their state, without a foreign library.

## ADDED Requirements

### Requirement: Ether-S-Bus connection
The `saia` connector kind SHALL speak Ether-S-Bus over UDP, by default on port 5050. It SHALL degrade while requests time out, and reconnect after `reconnect_after_timeouts` timeouts in a row.

#### Scenario: Connect
- **WHEN** a `saia` connector is created with only a `host`
- **THEN** it asks the PCD for its station number and uses that number from then on

#### Scenario: A wrong station number
- **WHEN** `station` is not the number of a PCD that can be reached
- **THEN** the connector does not run, and its error names the station number

### Requirement: Checked replies
A datagram with a wrong length, checksum or sequence number SHALL be dropped. A reply with another number of elements than asked for SHALL NOT give a good value.

#### Scenario: A slow PLC
- **WHEN** every reply comes later than `timeout_ms` and different addresses are read one after the other
- **THEN** no address gets the value of another one

### Requirement: Lost datagrams
A read without an answer SHALL be sent again up to `retries` times. A write SHALL be sent once and SHALL fail when it is not confirmed.

#### Scenario: A lost write
- **WHEN** the datagram of a write is lost
- **THEN** the write fails, says that the PLC may have done it, and is not sent again

### Requirement: Typed addresses
Addresses SHALL be `<medium><number>[:<type>]` or `DB<block>.<element>[:<type>]`. An address or type that does not fit its medium SHALL be refused with 422 before anything is sent.

#### Scenario: Floating point
- **WHEN** a register holds 0xC8000044 and is read as `R100:ffp`
- **THEN** the value is 12.5

### Requirement: Batched reads
Neighbouring addresses of a medium SHALL be read with one request of at most 32 words or 128 bits. When the PLC refuses it, the addresses SHALL be read one by one, so that only those the PLC refuses are bad.

#### Scenario: One bad address
- **WHEN** a read has `R0`, `R1` and a register the PLC does not have
- **THEN** `R0` and `R1` are good and the third is bad with the PLC's reason

### Requirement: Writes
Registers, flags, outputs, timers and counters SHALL be writable; inputs and data blocks SHALL be refused with 422. A value the type cannot hold SHALL be refused with 422.

#### Scenario: A value out of range
- **WHEN** a client writes 1e30 to `R1:ffp`
- **THEN** the write is refused and nothing is sent

### Requirement: CPU status
The connector SHALL read the CPU's status every `status_interval_ms`. In STOP and HALT it SHALL be degraded and values uncertain.

#### Scenario: STOP
- **WHEN** the CPU is stopped and started again
- **THEN** values are uncertain in between and good again after

### Requirement: PCD point bridge
The `saia-to-opcua` bridge SHALL make a list of declared points into OPC UA variables, polled at their rates, with scaling and write-back of `writable` points.

#### Scenario: A setpoint
- **WHEN** an OPC UA client writes 4 to a point with `scale: 0.1` on `R201`
- **THEN** R201 holds 40
