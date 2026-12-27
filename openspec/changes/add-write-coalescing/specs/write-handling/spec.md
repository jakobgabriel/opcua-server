# Spec Delta

## Purpose

What happens to a burst of writes to a PLC is defined and visible: by default each is sent in order; on request only the newest value of an address, without losing a pulse or a value that a trigger needs.

## ADDED Requirements

### Requirement: Write bursts
With `writes.coalesce` on, a write SHALL drop the one that still waits for the same address. The writes that reach the device SHALL be a part of those made, in the same order. It SHALL be off by default.

#### Scenario: A slider dragged
- **WHEN** an operator sends 100 setpoint writes in 50 ms to a PLC that answers in 20 ms
- **THEN** the PLC receives at most 4 writes and ends with the last value

### Requirement: Pulses and triggers
Writes of Booleans, 0 and 1, writes to `writes.ordered` addresses and method calls SHALL always be sent, and no write made before them SHALL be dropped for one made after them. Writes with a `max_step` and confirmed four-eyes writes SHALL always be sent.

#### Scenario: Recipe and start bit
- **WHEN** a client writes recipe 5, start, recipe 6, start while the PLC is busy
- **THEN** all four writes arrive in this order

### Requirement: Dropped writes are visible
A dropped write SHALL be answered over REST with `superseded: true`, be in the write audit with the result `superseded`, and count in `writes_coalesced` of the connector status.

#### Scenario: Two clients
- **WHEN** a write over REST waits and an OPC UA client writes the same address
- **THEN** the REST client gets 200 with `superseded: true` and the audit names both writes

### Requirement: Writes before reads
With `writes.priority` `writes`, waiting writes and calls SHALL go before the next read, but SHALL hold up one read for at most about 1 s. With `fair` they SHALL take turns in the order of arrival.

#### Scenario: A write behind a waiting read
- **WHEN** the device is busy, a read waits and a write comes after it
- **THEN** with `writes` the device gets the write first, with `fair` the read
