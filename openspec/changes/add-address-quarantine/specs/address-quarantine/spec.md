# Spec Delta

## Purpose

An address a PLC refuses must not cost requests in every poll: without this, one wrong address makes the connector read its whole batch address by address each time.

## ADDED Requirements

### Requirement: Refused addresses leave the polls
An address the device refuses SHALL be left out of the polls of routes and bridges for `quarantine_s` (default 60 s), twice as long each time it is refused again, up to 1 h. It SHALL keep `bad` quality with the reason and be logged once per period. A timeout, a busy device or a hardware fault SHALL NOT count as a refusal. `quarantine_s` 0 SHALL switch the quarantine off.

#### Scenario: One wrong address
- **WHEN** 1 of 1000 polled addresses does not exist in the device
- **THEN** each poll sends as many requests as without it, none for that address, and the other 999 values keep updating

#### Scenario: Everything is refused
- **WHEN** all addresses of a poll are in quarantine
- **THEN** one of them is still asked, so that a lost connection is noticed

### Requirement: What ends a quarantine
A reconnect, a config change, a successful write to the address, a good answer to it, and a program or mode change the connector can see SHALL end the quarantine. A read that is not a poll SHALL always ask the device.

#### Scenario: The PLC restarts
- **WHEN** an S7 CPU goes to STOP and back to RUN
- **THEN** the next poll asks for the quarantined addresses again

#### Scenario: Asked over the API
- **WHEN** the device now has a quarantined address and a client reads it over the REST API
- **THEN** the read returns its value and the polls include the address again

### Requirement: Visible in the status
The connector status SHALL give the number of quarantined addresses and the first 20 with the reason and the time of the next try.

#### Scenario: Status of a connector
- **WHEN** one address is in quarantine
- **THEN** `GET /api/v1/connectors/{id}/status` has `quarantined: 1` and names the address, the reason and `retry_at`

### Requirement: Modbus batches do not span missing registers
The `modbus` connector SHALL NOT join addresses across registers the device refused, or across unused registers that made it refuse a batch whose addresses it answers one by one.

#### Scenario: A gap in the register map
- **WHEN** `max_gap` is 4 and the device lacks one register between two polled ones
- **THEN** after the first poll the two are read by separate requests and no request is refused
