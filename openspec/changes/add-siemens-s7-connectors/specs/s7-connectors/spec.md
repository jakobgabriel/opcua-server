# Spec Delta

## Purpose

Reads and writes Siemens S7 controllers directly, with classic S7 communication and S7CommPlus.

## ADDED Requirements

### Requirement: S7 addresses
The `s7` kind SHALL accept `DB<n>.DBX<byte>.<bit>`, `DB<n>.DB{B|W|D}<byte>`, `{I|E|Q|A|M}{X|B|W|D}<byte>[.<bit>]`, `{I|E|Q|A|M}<byte>.<bit>`, `T<n>` and `{C|Z}<n>`, optionally followed by `:<type>`, case-insensitively. A type whose size does not match the width letter, a bit above 7, or a bit address with a non-BOOL type SHALL be refused with 422 `invalid_address`.

#### Scenario: Real in a data block
- **WHEN** a route reads `plc1:DB10.DBD4:real` and the PLC holds 21.5 there
- **THEN** the tag value is 21.5 with quality `good`

### Requirement: Batched reads
A read of several `s7` addresses SHALL merge adjacent ranges of the same area and data block (up to `max_gap` bytes apart) and send up to 20 ranges in one multi-read that fits the negotiated PDU.

#### Scenario: Neighbours share a request
- **WHEN** `DB1.DBW0:int`, `DB1.DBW2:int` and `DB1.DBD4:real` are read together
- **THEN** the PLC receives one read request

### Requirement: S7 error handling
An item error (address out of range, object missing, access refused) SHALL make only that value `bad`, with a status detail naming the cause; a refused access SHALL say that PUT/GET access must be enabled. A timeout SHALL degrade the connector, and `reconnect_after_timeouts` consecutive timeouts SHALL reconnect it. A broken connection SHALL reconnect with backoff. A CPU in STOP SHALL degrade the connector and make read values `uncertain`.

#### Scenario: Data block missing
- **WHEN** `DB99.DBW0` is read and the PLC has no DB99
- **THEN** that value is `bad` and the connector stays `running`

### Requirement: S7CommPlus symbolic access
The `s7plus` kind SHALL connect to S7-1200/1500 controllers with TLS when configured (`tls: true|auto|false`), authenticate with `password` when set, browse the PLC tag tree, and read and write tags by symbolic name (`"DB name".member[index].member`).

#### Scenario: Emulator over TLS
- **WHEN** the connector connects to the `s7commplus` emulator started with TLS and reads `"Data".temperature`
- **THEN** the value matches what the emulator holds and the connector is `running`

### Requirement: Point bridges for S7
`s7-to-opcua` and `s7plus-to-opcua` SHALL publish declared points as bridge-owned tags with one batched read per poll, optional `scale`/`offset`, and write-back for points marked `writable`.

#### Scenario: Write-back
- **WHEN** an OPC UA client writes 12.5 to the variable of a writable point `DB1.DBD8:real`
- **THEN** the PLC holds 12.5 at DB1.DBD8
