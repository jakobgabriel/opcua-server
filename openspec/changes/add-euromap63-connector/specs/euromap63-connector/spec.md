# Spec Delta

## Purpose

Injection moulding machines with the file-based EUROMAP 63 interface, as OPC UA variables.

## ADDED Requirements

### Requirement: Sessions
The connector SHALL use only its configured session numbers and SHALL touch only files it made or that answer them. At start it SHALL remove its own leftover files.

#### Scenario: Leftovers
- **WHEN** the gateway was stopped during an exchange and starts again
- **THEN** its old request and job files are gone and other files in the folder are unchanged

### Requirement: Cyclic reports
All subscribed parameters SHALL be read with one cyclic report. A timeout SHALL be configurable beyond the machine's cycle time, and a slow answer SHALL NOT be a lost connection before it.

#### Scenario: An answer at the end of the cycle
- **WHEN** the machine answers after 45 s and `response_timeout_ms` is 120000
- **THEN** the values are good and the connector stays running

### Requirement: Parameter list
`browse` SHALL list the parameters the machine reports, answered from memory after the first request.

#### Scenario: Browse
- **WHEN** a client browses a connected machine
- **THEN** it sees parameter names with type, unit and description

### Requirement: Time and quality
A value's source timestamp SHALL be the machine's time of the row. Without a new row for `stale_after_s` values SHALL be uncertain.

#### Scenario: The machine stands still
- **WHEN** no row arrives for longer than `stale_after_s`
- **THEN** values keep their last value and time, with uncertain quality

### Requirement: Writes are off by default
A parameter SHALL be written only when a write policy allows it.

#### Scenario: No policy
- **WHEN** a client writes a parameter of a connector without a write policy
- **THEN** the write is refused with 403 and no file is written
