# Spec Delta

## Purpose

Reads and writes Allen-Bradley SLC 500 and MicroLogix data files with PCCC, sent with Execute PCCC on EtherNet/IP over a CIP connection or unconnected.

## ADDED Requirements

### Requirement: PCCC addresses
The `pccc` kind SHALL accept data file addresses `<file>:<element>[.<member>][/<bit>]` as RSLogix 500 writes them, for the files O, I, S, B, N, F, L, ST, A, T, C and R, with file and element numbers up to 999. O, I and S SHALL take an optional file number (0, 1 and 2 by default). An address that cannot be parsed SHALL be refused with 422 and a message.

#### Scenario: An integer
- **WHEN** a route reads `mixer1:N7:0` and N7:0 holds 123
- **THEN** the tag value is 123 with quality `good`

### Requirement: Members and bits
A bit SHALL be `/0` to `/15` (to `/31` for L), and `B<file>/<bit>` SHALL count bits across the file. T and C addresses SHALL name a member (PRE, ACC or a status bit), R addresses LEN, POS or a status bit, and I and O addresses MAY name a word of the slot.

#### Scenario: A bit across a bit file
- **WHEN** a route reads `mixer1:B3/28`
- **THEN** the connector reads B3:1 and the tag value is its bit 12

#### Scenario: A timer without a member
- **WHEN** an address is `T4:0`
- **THEN** the address is refused with 422, asking for a member such as `.ACC`, `.PRE` or `/DN`

### Requirement: Values
The connector SHALL decode INT files (N, B, O, I, S, T/C/R members) as int16, L as int32, F as float, ST as a string of at most 82 characters with the bytes of each word swapped, and A as 2 characters. NaN and infinities and a string length above 82 SHALL be `bad`.

#### Scenario: A string
- **WHEN** a route reads `mixer1:ST10:0` and the element holds "Line 1"
- **THEN** the tag value is "Line 1"

### Requirement: Connected and unconnected messages
With `connected` true (the default) the connector SHALL register a session, open a CIP connection with Forward Open and send every PCCC request over it; with `connected` false it SHALL send unconnected messages. When the Forward Open is refused, the error SHALL say to set `connected` to false.

#### Scenario: A device without connections
- **WHEN** a `pccc` connector with `connected` true reaches a device that refuses the Forward Open
- **THEN** the connector's error says "set connected to false for unconnected messages"

### Requirement: Batched reads
A read of several `pccc` addresses SHALL be grouped by file; elements up to `max_gap` apart SHALL be read with one protected typed logical read of at most `max_bytes` bytes, whole elements at a time. A batch the processor refuses SHALL be read one by one, so only the refused address is `bad` with the processor's status.

#### Scenario: A refused batch
- **WHEN** a processor that answers at most 40 bytes is asked for N7:0 and N7:30 in one read of 62 bytes
- **THEN** the connector reads them one by one and both values are `good`

### Requirement: Writes
Writes SHALL use the protected typed logical write with the file's type, and bits SHALL use the masked write so the other bits of the word are left alone. Values out of range for the type and strings that are not printable ASCII or too long SHALL be refused with 422. Inputs, the status file, timer, counter and control status bits and bits of an L SHALL be read-only.

#### Scenario: A bit
- **WHEN** a client writes `true` to `N7:2/0` while N7:2 holds 40
- **THEN** the processor receives a masked write and N7:2 holds 41

#### Scenario: A timer status bit
- **WHEN** a client writes to `T4:0/DN`
- **THEN** the write is refused with 422

### Requirement: Processor state
The connector SHALL log the processor's identity at connect and read the status word S:1 every `status_interval_ms`. Outside run mode, or with the major fault bit (S:1/13), the connector SHALL be degraded and its values `uncertain`, with the mode or the fault as the reason.

#### Scenario: Program mode
- **WHEN** the processor's key switch goes to PROG
- **THEN** the connector is `degraded` with "the processor is in program mode" and its tags are `uncertain`

### Requirement: Timeouts, late replies and closed connections
Each request SHALL wait at most `timeout_ms`. Replies with another sender context, connection id or sequence count SHALL be dropped; a reply with another PCCC transaction number SHALL end the connection. After `reconnect_after_timeouts` timeouts in a row the connection SHALL count as lost. A connection the processor closed SHALL be reopened and the request repeated, at most once every 5 seconds, without values turning bad.

#### Scenario: A dropped connection
- **WHEN** the processor closes the connection between two polls
- **THEN** the connector opens a new session and connection, the next read succeeds and the values stay `good`

### Requirement: Bridge `pccc-to-opcua`
The bridge SHALL turn declared points into OPC UA variables, read with one connector read per poll, with an optional scale and offset and write-back for points with `writable: true`. The datatype SHALL follow the file type, and `double` for scaled points.

#### Scenario: A writable float
- **WHEN** an OPC UA client writes 3.5 to the variable of a writable point `F8:1`
- **THEN** the processor receives the write and the variable shows 3.5 after the next read

### Requirement: Hostile packets
Every length read from a packet SHALL be checked against its end before it is used: the encapsulation length (at most 4096), item counts and lengths, the requestor ID and the data of a read. A reply with another command, session or encapsulation status SHALL end the connection. The codec SHALL be fuzzed and the connector SHALL run in the chaos run under the sanitizers.

#### Scenario: A lying item length
- **WHEN** the processor answers with a data item whose length runs past the packet
- **THEN** the connection ends with a message, the connector reconnects and the server keeps running
