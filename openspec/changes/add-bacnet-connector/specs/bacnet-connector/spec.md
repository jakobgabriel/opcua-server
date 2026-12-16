# Spec Delta

## Purpose

Reads and writes BACnet/IP devices (ReadProperty, ReadPropertyMultiple, WriteProperty) over UDP, directly or through a BACnet router.

## ADDED Requirements

### Requirement: BACnet addresses
The `bacnet` kind SHALL accept addresses `<object>:<instance>[.<property>][[<index>]]`: the object type by name, short form or number up to 1023, the instance up to 4194303, the property by name or number with present-value by default. An address that cannot be parsed SHALL be refused with 422 and a message.

#### Scenario: An analog input
- **WHEN** a route reads `ahu1:ai:0` and the device's analog-input 0 holds 21.5
- **THEN** the tag value is 21.5 with quality `good`

#### Scenario: An unknown object type
- **WHEN** an address is `boiler:1`
- **THEN** the address is refused with 422, naming the unknown object type

### Requirement: Values
The connector SHALL decode every application tag type: numbers, booleans, character strings converted to UTF-8, bit strings as arrays of booleans, dates, times and object identifiers as text, lists and arrays as arrays. The present-value of binary objects SHALL be a boolean. NaN and infinities SHALL be `bad`.

#### Scenario: A binary input
- **WHEN** a route reads `ahu1:bi:0` and the input is active
- **THEN** the tag value is `true`

### Requirement: Finding and routing to the device
Without `device_instance` the connector SHALL send Who-Is to `host` and take the instance from the I-Am. With `network` and `mac` it SHALL address the device on that network through the router at `host`.

#### Scenario: A device behind a router
- **WHEN** a connector has `network` 5 and `mac` `0a`
- **THEN** its requests carry DNET 5 and DADR 0x0a, and the router's answers are accepted

### Requirement: Batched reads
A read of several `bacnet` addresses SHALL be grouped by object and sent as ReadPropertyMultiple, at most `max_per_request` properties a request. When the answer is too long for the device, the batch SHALL be halved; a device that rejects ReadPropertyMultiple SHALL be read with ReadProperty; a batch the device refuses otherwise SHALL be read one by one, so only the refused property is `bad`.

#### Scenario: A small APDU
- **WHEN** a device with a 128-byte APDU aborts a ReadPropertyMultiple for 16 properties
- **THEN** the connector reads them in smaller batches and every value is `good`

### Requirement: Quality from the device
With `status_flags` on, the connector SHALL read the status-flags of every object whose present-value it reads, in the same request; a fault or out-of-service flag SHALL make the value `uncertain`. It SHALL read the device's system-status every `status_interval_ms`; download-required, download-in-progress and non-operational SHALL degrade the connector and make values `uncertain`.

#### Scenario: An object in fault
- **WHEN** analog-input 0 reports a fault in its status flags
- **THEN** the tag of `ai:0` has quality `uncertain` and detail "the object reports a fault"

### Requirement: Writes with priority
Writes SHALL use WriteProperty with the type the property needs: REAL for analog objects, enumerated for binary ones, Unsigned for multi-state ones, Signed, CharacterString or Boolean where the property needs them. Writes to present-value SHALL carry `write_priority` or the write's `options.priority` (1 to 16, not 6); a `null` value SHALL relinquish that priority. Input objects and array elements SHALL be read-only.

#### Scenario: A setpoint at priority 8
- **WHEN** a client writes 21.5 to `av:0` with `options.priority` 8
- **THEN** the device receives a WriteProperty of REAL 21.5 at priority 8

#### Scenario: Relinquish
- **WHEN** a client writes `null` to `av:0`
- **THEN** the device receives a WriteProperty of NULL and the value falls back to the next priority

### Requirement: Timeouts and stale answers
Each request SHALL wait at most `timeout_ms`. Answers SHALL be matched by invoke ID; other datagrams SHALL be dropped. After `reconnect_after_timeouts` timeouts in a row the connection SHALL count as lost. Segmented answers SHALL never be accepted.

#### Scenario: A device that stops answering
- **WHEN** the device stops answering for longer than three timeouts
- **THEN** the connector reports a lost connection, its tags turn `uncertain`, and it reconnects with its back-off

### Requirement: Browse
Browse SHALL list the device's object-list with each object's object-name, address and datatype, read once per connection and then paged and filtered from memory. A device that cannot send its object-list in one answer SHALL be read element by element.

#### Scenario: A large device
- **WHEN** a device has 2000 objects and a client browses with a page size of 100
- **THEN** the first page holds 100 objects and a continuation point, and later pages are answered without new requests

### Requirement: Bridge `bacnet-to-opcua`
The bridge SHALL turn declared points into OPC UA variables, read with one connector read per poll, with an optional scale and offset and write-back for points with `writable: true`. The datatype SHALL follow the object type and property; a point with neither SHALL need a `datatype`.

#### Scenario: A writable setpoint
- **WHEN** an OPC UA client writes 22.0 to the variable of a writable point `av:0`
- **THEN** the device receives the write and the variable shows 22.0 after the next read

### Requirement: Hostile datagrams
Every length and tag read from a datagram SHALL be checked against its end before it is used. Datagrams that are not BVLC, carry network-layer messages or do not match the request SHALL be dropped or turned into an error. The codec SHALL be fuzzed and the connector SHALL run in the chaos run under the sanitizers.

#### Scenario: A lying length
- **WHEN** the device answers with a tag whose length runs past the datagram
- **THEN** the value is `bad` with a message and the server keeps running
