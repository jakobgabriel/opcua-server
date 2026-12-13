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

### Requirement: Browse of large programs
Browse SHALL stay fast on PLCs with 100,000 symbols. `GET /connectors/{id}/browse` SHALL return one page (`limit`, default 1000, at most 10,000; `offset`) with `total` and `next_offset`, and SHALL accept `filter` (case-insensitive substring of name or display name). The `s7` root SHALL list all data blocks with one request to the PLC. The `s7plus` kind SHALL answer browse from its catalog in memory and build only the requested page, and SHALL back off its catalog reloads (30 s doubling to 10 min) while they find nothing new.

#### Scenario: A data block with 50,000 members
- **WHEN** a client browses a data block with 50,000 members with the default page size
- **THEN** it receives 1000 items, `total` 50000 and `next_offset` 1000, without a request to the PLC

### Requirement: Structs and arrays as JSON
The `s7plus` kind SHALL read a whole struct as a JSON object and a whole array as a JSON array (nested per dimension in declared order, elements of struct arrays as objects), from the catalog layout and with the batched reads of single symbols, up to 2000 values. One bad part SHALL make the whole value bad, naming the part. A write of a whole struct or array SHALL be refused.

#### Scenario: A struct to a JSON tag
- **WHEN** a route reads `plc:Data.motor`, a struct with `rpm` 1500 and `on` false, into a `json` tag
- **THEN** the tag value is `{"rpm":1500,"on":false}` with quality `good`

### Requirement: S7 arrays and UDT layouts
The `s7` kind SHALL read an address typed `<type>[n]` as a JSON array, and one typed with a UDT name (optionally `[n]`) as a JSON object (or array of objects), each in one range. Layouts SHALL come from the `udts` config (`files`: TIA Portal SCL sources; `types`: explicit members), laid out by the rules for blocks without optimized access when no offsets are given. Whole writes SHALL be refused.

#### Scenario: A layout that does not resolve
- **WHEN** a source names an unknown type
- **THEN** the config check fails, naming the file and line

#### Scenario: A UDT from a TIA source
- **WHEN** the connector lists a `.udt` source declaring `UDT_Motor` (Real, Bool, Bool, Int, String[16]) and a route reads `plc:DB3.DBB26:UDT_Motor` into a `json` tag
- **THEN** the members are taken from offsets 0, 4.0, 4.1, 6 and 8 and the tag value is a JSON object with the member names

#### Scenario: A whole UDT write
- **WHEN** a client writes `DB3.DBB0:UDT_Motor`
- **THEN** the write is refused with 422

### Requirement: UDTs over REST
The `s7` kind SHALL offer `GET`, `PUT` and `DELETE` on `/connectors/{id}/udts[/{name}]`. A `PUT` SHALL take a TIA Portal source (declaring that name) or explicit members and SHALL apply to the running connection without a reconnect. A change that fails to load SHALL be refused with 422; one that would break a route or bridge, or that touches a UDT from `udts.files`, SHALL be refused with 409 or 422.

#### Scenario: Deleting a UDT in use
- **WHEN** a route reads an address typed `UDT_Pair` and a client deletes `UDT_Pair`
- **THEN** the request fails with 409 naming the route, and the UDT stays

### Requirement: Expanded struct points
A `s7-to-opcua` or `s7plus-to-opcua` point with `expand: true` SHALL become one OPC UA variable per member, named `<point>/<member path>` with array indices as path segments, typed from the layout, and writable per member when the point is writable. `expand` SHALL be refused on a scalar address and together with `scale` or `offset`.

#### Scenario: An expanded UDT
- **WHEN** a point `M` with address `DB3.DBB52:UDT_Motor` has `expand: true`
- **THEN** OPC UA shows `M/speed` (Float), `M/running` (Boolean) and `M/count` (Int16), and a write of 77 to `M/count` reaches DB3.DBW58

### Requirement: Misbehaving PLCs
Neither S7 connector SHALL write outside its buffers or stop the process on any reply from the network. A reply with lengths that do not match the request SHALL count as an invalid answer, and the connector SHALL reconnect. The `s7` kind SHALL guard the buffers snap7 fills against any snap7 build, and SHALL refuse a negotiated PDU smaller than 240 bytes.

#### Scenario: A read reply longer than asked
- **WHEN** a PLC answers a read of 4 bytes with 1638 bytes of data
- **THEN** no memory past the read buffer changes, the read fails as an invalid PLC answer, and the connector reconnects
