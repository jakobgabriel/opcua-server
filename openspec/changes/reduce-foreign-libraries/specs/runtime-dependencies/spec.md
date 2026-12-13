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
No C source or header under `server/src`, other than generated code, SHALL have more than 500 lines, except the files listed in `ci/module_size.allow`, which SHALL NOT grow beyond their listed size. Own protocol code written for this change SHALL meet the limit, split into files by concern with an internal header for what they share. CI SHALL check the limit on every pull request.

#### Scenario: A module grows past the limit
- **WHEN** a change makes a source file under `server/src` longer than 500 lines, or a listed file longer than its entry
- **THEN** `ci/module_size.py` fails and names the file

### Requirement: Modbus TCP requests in flight
The `modbus` kind SHALL send up to `max_in_flight` (1 to 16, default 1) Modbus TCP requests before the first reply and SHALL match each reply to its request by transaction id. A reply whose transaction id belongs to no request in flight SHALL be dropped. A reply SHALL be used only when its function, byte count, register or bit count, and for writes the echoed address and value, answer the request.

#### Scenario: A late reply after a timeout
- **WHEN** a device answers a request only after the request has timed out, just before the reply to the next request
- **THEN** the late reply is dropped, the timed-out request's values are bad, and the next request gets its own reply
