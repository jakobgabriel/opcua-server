# Design

All integers on the wire are little-endian.

## Encapsulation

Every message is a 24-byte encapsulation header and its data:

| Bytes | Field |
|---|---|
| 0–1 | command: 0x0065 RegisterSession, 0x0066 UnRegisterSession, 0x006F SendRRData |
| 2–3 | length of the data after the header |
| 4–7 | session handle (0 in RegisterSession) |
| 8–11 | status (0 = success) |
| 12–19 | sender context, echoed; the connector puts a counter there |
| 20–23 | options, 0 |

RegisterSession carries protocol version 1 and options 0; the reply holds the session handle.
SendRRData carries the Common Packet Format: interface handle 0 (4 bytes), timeout (2), item
count 2, a null address item (type 0x0000, length 0) and an unconnected data item (type 0x00B2,
length n) holding the CIP request. A reply has the same layout with the CIP reply in the data
item.

Lengths: a reply with a length beyond `max_packet` + 64 (the largest the connector asks for,
plus room for the CPF and Unconnected Send), a CPF with other items, or an item length beyond
the data ends the connection. A reply with another sender context is dropped (late, for a
request that timed out). A non-zero encapsulation status ends the connection with its text
(0x64 invalid session handle, 0x65 invalid length, …).

## CIP requests and replies

A request is service (1), path size in words (1), the path (padded EPATH) and the service data.
A reply is service | 0x80 (1), reserved (1), general status (1), size of the extended status in
words (1), the extended status words and the reply data.

Paths:

| Segment | Encoding |
|---|---|
| symbol | 0x91, length, the ASCII name, a pad byte when the length is odd |
| element index | 0x28 i (8-bit), 0x29 0x00 i16, 0x2A 0x00 i32 |
| class / instance / attribute | 0x20 c, 0x24 i (8-bit), 0x25 0x00 i16; 0x30 a |
| port (route path) | port number, link address; padded to even length |

A tag address becomes one symbol segment per name (`Program:Main` is one name), one element
segment per index, in order. A bit (`Status.3`) is not part of the path: the integer is read and
the bit taken from it.

### Unconnected Send

With a `path`, each request is wrapped in Unconnected Send (service 0x52) to the Connection
Manager (class 0x06, instance 1): priority/time tick 0x0A, timeout ticks 0x05, the embedded
request's length (2), the request, a pad byte when its length is odd, the route path size in
words (1), a reserved byte, and the route path. `path` is a list of `port,link` numbers,
`1,0` meaning backplane, slot 0. The reply is the embedded service's reply. An Unconnected Send
error (general status 0x01 with extended status 0x0204 "unconnected message timeout", 0x0311
"port not available", 0x0312 "link address not available") names the route in the message.

### Services

| Code | Name | Request data | Reply data |
|---|---|---|---|
| 0x4C | Read Tag | elements (2) | type (2, or 0x02A0 + handle), data |
| 0x52 | Read Tag Fragmented | elements (2), byte offset (4) | type, the next part of the data; status 0x06 while more follows |
| 0x4D | Write Tag | type (2, or 0x02A0 + handle), elements (2), data | — |
| 0x4E | Read-Modify-Write | mask size (2), OR mask, AND mask | — |
| 0x0A | Multiple Service Packet (to the Message Router, class 2 instance 1) | count (2), offsets (2 each, from the count), requests | count, offsets, replies |
| 0x01 | Get Attributes All (Identity, class 1 instance 1) | — | vendor, device type, product code, revision major/minor, status (2), serial (4), product name (1-byte length) |
| 0x0E | Get Attribute Single (Identity status, attribute 5) | — | status (2) |
| 0x55 | Get Instance Attribute List (Symbol class 0x6B, from instance n) | attribute count, attributes 1 (name), 2 (type), 8 (dimensions) | per instance: id (4), name (2-byte length), type (2), dims (3 × 4); status 0x06 when more follow |
| 0x03 | Get Attribute List (Template class 0x6C) | attributes 4 (definition size, words), 5 (structure size, bytes), 2 (member count), 1 (handle) | count, then id, status, value per attribute |
| 0x4C | Read Template (class 0x6C) | byte offset (4), byte count (2) | member info (8 bytes per member: info (2), type (2), offset (4)), then the template name `Name;...` and member names, NUL-separated; status 0x06 while more follows |

A Multiple Service Packet reply whose general status is 0x1E (embedded service error) is read
reply by reply: each reply has its own status. Offsets and counts are checked against the
reply's length; an offset outside it, or one that overlaps the previous reply, makes the whole
batch fail with "malformed reply", and its values are read one by one.

### Status texts

General status: 0x04 "path segment error" (no such tag), 0x05 "path destination unknown",
0x06 "partial transfer", 0x08 "service not supported", 0x13 "not enough data", 0x14
"attribute not supported", 0x15 "too much data", 0x1E "embedded service error", 0x26
"invalid path size", and 0xFF "general error" with the Logix extended status (0x2104 "address
out of range", 0x2105 "attempt to read past the end", 0x2107 "type mismatch").

## Types

Symbol type word (tag list): bit 15 structure, bits 13–14 array dimensions, bit 12 system tag,
bits 0–11 the template instance (structure) or bits 0–7 the atomic type, with bits 8–10 the bit
position for BOOL.

| Code | Type | JSON |
|---|---|---|
| 0xC1 | BOOL | boolean (non-zero byte) |
| 0xC2 / 0xC6 | SINT / USINT | number |
| 0xC3 / 0xC7 | INT / UINT | number |
| 0xC4 / 0xC8 | DINT / UDINT | number |
| 0xC5 / 0xC9 | LINT / ULINT | number |
| 0xCA / 0xCB | REAL / LREAL | number |
| 0xD3 | DWORD (BOOL array storage) | number |
| 0x02A0 + handle | structure | object, or string for LEN/DATA types |

A structure's template is read once per template instance and cached for the connection. Read
Tag replies name the structure by its handle (a CRC of the definition), not its instance, so
the connector keeps a handle → template map, filled from the tag list. For an address read
before the tag list is loaded, a handle it does not know loads the tag list. The STRING handle
0x0FCE is known without it: LEN DINT + DATA SINT[82].

Template member info: for BOOL members `info` is the bit number and `offset` the byte holding
it; for others `info` is the array length (0 = scalar). A member whose type has bit 15 set is a
nested structure (its template instance in bits 0–11). Members are decoded at their offsets; a
member outside the structure's size makes the value bad ("template does not match the data").
Nesting is limited to 8 levels.

## Reads

`read` parses all addresses first (one invalid address fails the request with 422). Then:

1. Each address becomes a Read Tag request for its element count (1, or `{n}`).
2. Requests are packed into Multiple Service Packets while the request stays under
   `max_packet` and the expected reply (known from earlier reads of the address, else 64 bytes)
   does too. One request is sent alone, without a packet.
3. A reply with status 0x06 (the data did not fit) is completed with Read Tag Fragmented, by
   byte offset, until status 0.
4. A batch whose packet fails as a whole (not 0x1E) is sent again one request at a time.

The kind is synchronous on its connector thread, like `fins`. It has no subscriptions: routes
and the bridge poll it.

## Writes

The type for Write Tag is the type the controller reported in an earlier read of the address,
else the address's type suffix, else the connector reads the tag once to learn it. Values are
range-checked before anything is sent: `300` into SINT or `1.5` into DINT is refused with 422.
A bit of an integer is written with Read-Modify-Write: OR mask with the bit set (to set it), AND
mask with the bit cleared (to clear it), mask size the integer's size. Strings are written as
their structure: LEN and DATA, padded to the template size; a longer string is refused.

## Identity and status

At connect: Get Attributes All on the Identity object through the route, logged as "connected
to 10.0.0.5 (1756-L83E/B 33.11)". Every `status_interval_ms` (default 5000, 0 = never), before
a read: Get Attribute Single of the status. Bits 10–11 (major fault) degrade the connector with
"the controller has a major fault". For vendor 1 (Rockwell), bits 4–7 equal to 7 mean PROGRAM
mode: degraded with "the controller is in PROGRAM mode". Read values are `uncertain` in both
cases. A controller that refuses the service is taken as running and not asked again.

## Browse

The tag list is read with Get Instance Attribute List from instance 0, continuing from the last
instance + 1 while the status is 0x06, first for the controller, then for each `Program:<name>`
tag found. System tags (bit 12), names starting with `__`, and names with `:` (module tags,
`Map:`, `Task:`, `Routine:`) except `Program:` are left out. Templates of structure tags are
read as they are needed. The list is read on the first browse (or when a read meets an unknown
structure handle) and kept for the connection; a page and a filter are answered from it. Browse
nodes: the root lists controller tags and `Program:<name>` folders; a structure tag lists its
members; an array lists its first element as `Name[0]` with the dimensions in the description.

## Failure handling

- Timeout: counts toward `reconnect_after_timeouts` (default 3); while timeouts last the
  connector is degraded; at the limit it reconnects.
- Closed or reset socket: the session is opened again once (at most every 5 s) and the request
  repeated; otherwise the connection is lost and the runtime reconnects with backoff.
- A CIP error status: the values concerned are bad; the session stays up.

## Edge and bridge

The bridge is a copy of the FINS bridge in its own module (no shared code): datatype from the
point, else from the address type (`:DINT` → int32, `{n}` → array), else double. The edge kind
`cip` maps to `cip-to-opcua` in `gw_edge_bridge_type()`.

## The emulator

`tests/fixtures/cip_emulator.py` serves one Logix controller on one port, with the Python
standard library only: encapsulation (register, unregister, SendRRData), Unconnected Send with
a route path it checks, Multiple Service Packet, Read/Write Tag, Read Tag Fragmented,
Read-Modify-Write, Get Attributes All / Single on the Identity, the Symbol class tag list with
paging, templates (attributes and Read Template). Tags: atomic types, arrays, STRING, a UDT
with nested members and a program-scoped tag. State files switch PROGRAM mode, a major fault,
a hanging controller, a dropped connection, and poke values. Its framing was checked against
the source of pycomm3.
