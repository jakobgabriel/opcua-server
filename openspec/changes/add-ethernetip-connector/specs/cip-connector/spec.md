# Spec Delta

## Purpose

Reads, writes and lists the tags of Allen-Bradley Logix and other CIP controllers over EtherNet/IP.

## ADDED Requirements

### Requirement: Tag addresses
The `cip` kind SHALL accept tag addresses: a controller-scoped name, a program-scoped name (`Program:<program>.<name>`), members separated by `.`, array indexes with up to three dimensions (`[i]`, `[i,j]`, `[i,j,k]`), a bit of an integer as a numeric last member, an element count (`{n}`) after the last index, and an optional type suffix (`:DINT`, `:REAL`, `:STRING`, … any atomic type). An address that cannot be parsed SHALL be refused with 422 and a message.

#### Scenario: A REAL tag
- **WHEN** a route reads `plc1:Line1.Speed` and the controller holds 12.5 in that REAL member
- **THEN** the tag value is 12.5 with quality `good`

#### Scenario: Several elements
- **WHEN** a route reads `plc1:Speeds[2]{3}` of a DINT array holding 0, 10, 20, 30, 40
- **THEN** the tag value is `[20, 30, 40]`

#### Scenario: A bad address
- **WHEN** a client adds a route from `plc1:Speeds[`
- **THEN** the request is refused with 422 and the message names the problem

### Requirement: Types and structures
Values SHALL be decoded by the type code the controller returns. Atomic types SHALL map to JSON booleans and numbers, LEN/DATA string structures (STRING and custom string types) to JSON strings, and other structures to JSON objects whose members come from the controller's template, read once per structure type, together with the templates of its nested structures, and cached. Hidden members (names starting with `__` or `ZZZZZZZZZZ`) SHALL be left out.

#### Scenario: A UDT
- **WHEN** a route reads `plc1:Motor1` of a UDT with members `Speed` (REAL), `Running` (BOOL) and `Name` (STRING)
- **THEN** the tag value is `{"Speed": 1450.0, "Running": true, "Name": "Conveyor"}`

### Requirement: Batched reads
A read of several `cip` addresses SHALL pack their Read Tag requests into Multiple Service Packets that fit `max_packet` bytes, request and reply. A reply that does not fit (general status 0x06) SHALL be completed with Read Tag Fragmented. A failing service SHALL make only its own value `bad`, with the CIP status text.

#### Scenario: Many tags, one request
- **WHEN** 20 DINT tags are read together
- **THEN** the controller receives one Multiple Service Packet with 20 Read Tag services

#### Scenario: A large array
- **WHEN** a route reads `plc1:Big[0]{200}` of a REAL array
- **THEN** the value is read with Read Tag Fragmented and is an array of 200 numbers

#### Scenario: One tag missing
- **WHEN** `Speed` and `NoSuchTag` are read together
- **THEN** `Speed` is `good` and `NoSuchTag` is `bad` with "path segment error"

### Requirement: Writes
A write SHALL use Write Tag with the type code (and structure handle, for strings) the controller reported for the tag, or the address's type. A bit of an integer SHALL be written with Read-Modify-Write and SHALL leave the other bits unchanged. A value that does not fit the type SHALL be refused with 422 before anything is sent. Structures other than strings SHALL be written member by member, not as a whole.

#### Scenario: Setting one bit
- **WHEN** a client writes `true` to `Status.3` and the DINT `Status` holds 1
- **THEN** `Status` holds 9

#### Scenario: A string with characters a STRING cannot show
- **WHEN** a write sends `"Line 2\u00f8"` to a STRING tag
- **THEN** it is refused with 422, because a STRING holds printable ASCII characters (0x20 to 0x7E), the characters a read returns

### Requirement: Route path and session
The kind SHALL register an EtherNet/IP session over TCP and send each request with SendRRData. With a non-empty `path` (port,link pairs, e.g. `1,0`) the request SHALL be wrapped in Unconnected Send; with an empty `path` it SHALL go to the Message Router directly. Every length read from the network SHALL be checked; an encapsulation length beyond `max_packet` plus the header SHALL end the connection.

#### Scenario: A ControlLogix in slot 2
- **WHEN** a connector has `path` `1,2`
- **THEN** its requests are Unconnected Send services with the route path backplane, slot 2

### Requirement: Controller status
At connect the connector SHALL read the controller identity and log its product name and revision. Every `status_interval_ms` it SHALL read the identity status. A major fault SHALL degrade the connector and make read values `uncertain`; so SHALL PROGRAM mode on a Rockwell controller.

#### Scenario: Controller switched to PROGRAM
- **WHEN** a Logix controller is switched to PROGRAM mode
- **THEN** within `status_interval_ms` the connector is `degraded` and values read are `uncertain`

### Requirement: Tag browse
Browse SHALL list the controller-scoped tags and each program's tags (as `Program:<name>`) from the Symbol object, leaving out system and module tags, and the members of structure tags from their templates. The tag list SHALL be read once per connection and kept in memory; pages and filters SHALL be answered from memory.

#### Scenario: Browsing a program
- **WHEN** a client browses node `Program:Main` with a page size of 50
- **THEN** it gets the program's tags with their types, at most 50, and a total

### Requirement: Timeouts and lost sessions
A request that times out SHALL make its values `bad` and the connector degraded. After `reconnect_after_timeouts` timeouts in a row the connector SHALL reconnect. When a request finds the session closed by the controller, the connector SHALL open a new session and send the request once more, at most once every 5 seconds.

#### Scenario: The controller closes an idle session
- **WHEN** the controller closes the TCP connection between two polls
- **THEN** the next poll opens a new session, its values are `good` and the connector stays `running`

### Requirement: CIP point bridge
The `cip-to-opcua` bridge SHALL expose a declared list of points (name, address, optional datatype, scale, offset, unit, writable) as OPC UA variables named by `target.name_template` (default `{root}/{connector}/{name}`, root `CIP`). It SHALL read all points with one connector read every `poll_interval_ms`. The datatype SHALL come from the point, else from the address type, else `double`. Writable points SHALL be written back through the connector, transformed back and rounded for integer types.

#### Scenario: A writable setpoint
- **WHEN** an OPC UA client writes 1200 to `CIP/plc1/Setpoint` with scale 0.1
- **THEN** the connector writes 12000 to the point's tag
