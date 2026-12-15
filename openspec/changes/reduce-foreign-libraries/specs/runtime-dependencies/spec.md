# Spec Delta

## ADDED Requirements

### Requirement: Connector protocols in own code
The server SHALL implement S7comm, Modbus TCP/RTU, MQTT and the Sparkplug B payload encoding in its own code. Once the phase for a protocol is done, the server SHALL NOT link or load snap7, libmodbus, libmosquitto or protobuf-c, and SHALL NOT ship the Tahu `.proto` file or code generated from it.

#### Scenario: Server image without copyleft connector libraries
- **WHEN** the runtime image is built after the S7comm, Modbus and MQTT phases
- **THEN** it contains no snap7, libmodbus or libmosquitto library, and `LICENSE-THIRD-PARTY` lists none of them

#### Scenario: Behaviour unchanged
- **WHEN** a protocol moves to own code
- **THEN** configs, REST responses, OPC UA nodes and the bytes on the wire stay compatible, and the end-to-end tests against independent peers pass unchanged

### Requirement: S7 connector without a run-time library
The `s7` kind SHALL work without any library loaded at run time. `OPCUA_SNAP7_LIB` SHALL be ignored.

#### Scenario: Connect to an S7-1500 in PUT/GET mode
- **WHEN** an `s7` connector with `host`, `rack` and `slot` starts and the PLC accepts the connection
- **THEN** the connector reaches `connected` and reads DB values with no `libsnap7` on the system

### Requirement: S7 requests pipelined
The `s7` kind SHALL keep up to the parallel jobs the CPU granted in setup communication (at most 8) read requests, and parts of a write larger than one PDU, in flight, and SHALL match each reply to its request by PDU reference. A reply whose reference belongs to no request in flight SHALL be dropped. After a part of a write fails, no further part SHALL be sent and the first failure SHALL be returned.

#### Scenario: A large write to a CPU that grants several jobs
- **WHEN** a value of 8 KB is written to a CPU that granted 8 parallel jobs and the replies come back in any order
- **THEN** up to 8 parts are in flight at once, every part is matched to its reply, and the write succeeds once all parts are acknowledged

### Requirement: Own parsers are hardened
Every parser added by this change SHALL check every length from the network against the bytes received, SHALL have a libFuzzer target with a seed corpus, and SHALL run under ASan/UBSan and in the chaos run.

#### Scenario: An S7 reply longer than the request
- **WHEN** a PLC answers a read var with more data bytes than requested or than the packet holds
- **THEN** the read fails as an invalid PLC answer and no byte past the buffer is read or written

### Requirement: Small modules
No C source or header under `server/src` SHALL have more than 500 lines, except the files listed in `ci/module_size.allow`, which SHALL NOT grow beyond their listed size. Own protocol code written for this change SHALL meet the limit, split into files by concern with an internal header for what they share. CI SHALL check the limit on every pull request.

#### Scenario: A module grows past the limit
- **WHEN** a change makes a source file under `server/src` longer than 500 lines, or a listed file longer than its entry
- **THEN** `ci/module_size.py` fails and names the file

### Requirement: Modbus TCP requests in flight
The `modbus` kind SHALL send up to `max_in_flight` (1 to 16, default 1) Modbus TCP requests before the first reply and SHALL match each reply to its request by transaction id. A reply whose transaction id belongs to no request in flight SHALL be dropped. A reply SHALL be used only when its function, byte count, register or bit count, and for writes the echoed address and value, answer the request.

#### Scenario: A late reply after a timeout
- **WHEN** a device answers a request only after the request has timed out, just before the reply to the next request
- **THEN** the late reply is dropped, the timed-out request's values are bad, and the next request gets its own reply

### Requirement: Own clients cover the replaced libraries
The own S7comm client SHALL offer every client service of snap7 except the asynchronous calls, and the own Modbus client every master function of libmodbus. The `s7` and `modbus` kinds SHALL expose the services that are not reads or writes as methods on `POST /connectors/{id}/call`. Services that change a PLC's program or operating state, and raw requests, SHALL be refused with 403 unless the connector's configuration allows them (`allow_plc_control`, `allow_raw_requests`).

#### Scenario: Stopping a PLC without permission
- **WHEN** `plc_stop` is called on an `s7` connector without `allow_plc_control`
- **THEN** the call answers 403 and nothing is sent to the PLC

#### Scenario: Writing one bit of a holding register
- **WHEN** `true` is written to `hr/74.3` and the device supports function 22
- **THEN** a mask write sets bit 3 alone and the other bits of the register keep their values

### Requirement: Modbus requests in flight found automatically
With `max_in_flight: "auto"` the `modbus` kind SHALL start at one request in flight, SHALL raise the level while the device answers every request well, and SHALL go back to one with a lower ceiling when a request times out, a reply is cut off or the stream is out of step at a level above one. The ceiling SHALL survive a restart of the connector.

#### Scenario: A device that takes one request at a time
- **WHEN** a device loses requests that arrive while it is answering another, and `max_in_flight` is `"auto"`
- **THEN** the level goes back to one after the first loss, and the ceiling stays at one

### Requirement: Sparkplug B payloads in own code
The Sparkplug codec SHALL encode and decode Sparkplug B 3.0 payloads with its own protobuf code. Decoding SHALL skip unknown fields and known fields sent with the wrong wire type, SHALL fail a payload with a truncated field, a key longer than 5 bytes or 32 bits, field number 0, a group wire type or nesting deeper than 32 messages, and SHALL keep memory bounded by the payload size. Encoding SHALL write fields in field-number order and SHALL refuse an integer value that does not fit 64 bits.

#### Scenario: A known field with the wrong wire type
- **WHEN** a DDATA metric carries `is_null` (field 7) as a fixed32 and an `int_value`
- **THEN** `is_null` is skipped and the metric's value is the `int_value`

#### Scenario: Templates nested too deep
- **WHEN** a payload holds a Template metric nested 40 levels deep
- **THEN** the payload is refused as undecodable and nothing past the buffer is read

#### Scenario: An integer metric out of range
- **WHEN** a bridge writes 1e30 to an Int8 metric
- **THEN** the encode fails with "out of range" and no payload is published

### Requirement: MQTT client in own code
The MQTT client SHALL speak MQTT 3.1.1 and 5 over TCP and TLS with its own code. It SHALL refuse a malformed packet from the broker (over 64 MiB, a remaining length over 4 bytes, reserved flags, QoS 3, an invalid topic name, a topic alias, a bad property list, a type a broker may not send), close the connection and report the reason.

#### Scenario: A remaining length of five bytes
- **WHEN** the broker sends a packet whose remaining length takes five bytes
- **THEN** the connection is closed, the connector reports "malformed or oversized packet" and reconnects, and nothing past the bytes received is read

#### Scenario: A certificate from another CA
- **WHEN** an `mqtt` connector with `mqtts://` and a `ca_file` connects to a broker whose certificate that CA did not issue
- **THEN** the connection fails with a certificate error, as a permanent error

### Requirement: MQTT flow control
The MQTT client SHALL keep no more QoS 1/2 messages in flight than the broker's Receive Maximum (20 for MQTT 3.1.1), SHALL fail a publish above the broker's Maximum QoS or Maximum Packet Size at once, and SHALL count an MQTT 5 acknowledgement with a reason code below 0x80 as success.

#### Scenario: Receive Maximum
- **WHEN** a broker announces a Receive Maximum of 2 and the client publishes four QoS 1 messages
- **THEN** two are sent, the third goes out after the first PUBACK, and the fourth waits for the next

#### Scenario: Confirmed publish without subscribers
- **WHEN** a QoS 1 message published with `publish_wait` over MQTT 5 has no subscriber and the broker answers PUBACK reason 0x10
- **THEN** the publish succeeds
