# Spec Delta

## Purpose

Reads and writes Omron PLC memory areas over FINS/TCP and FINS/UDP.

## ADDED Requirements

### Requirement: FINS memory addresses
The `fins` kind SHALL accept the addresses `CIO`, `W`, `H`, `A`, `D` (`DM`), `E<bank>_`, `T`, `C`, `TF` and `CF` with a word number, an optional bit for word areas (`.0` to `.15`), an optional type (bool, int16, uint16, int32, uint32, int64, uint64, float32, float64, bcd16, bcd32, string<n>) and an optional word order. The default order for 32- and 64-bit values SHALL be `cdab` (low word first). An address that cannot be parsed SHALL be refused with 422 and a message.

#### Scenario: A REAL in DM
- **WHEN** a route reads `plc1:D100:float32` and the PLC holds 12.5 in D100–D101, low word first
- **THEN** the tag value is 12.5 with quality `good`

#### Scenario: A bit of a word
- **WHEN** a route reads `plc1:CIO0.05` and bit 5 of CIO 0 is on
- **THEN** the tag value is `true`

### Requirement: Batched reads
A read of several `fins` addresses SHALL group them by memory area and send one Memory Area Read for each run of addresses at most `max_gap` words apart, up to `max_words` words. When the PLC refuses a request for several addresses, the connector SHALL read them one by one, so that only the refused address is `bad`.

#### Scenario: Neighbouring words, one request
- **WHEN** D0 to D99 are read together with `max_words` 500
- **THEN** the PLC receives one Memory Area Read for 100 words

#### Scenario: One address out of range
- **WHEN** D100 and D40000 are read together and the PLC refuses D40000
- **THEN** D100 is `good` and D40000 is `bad` with the PLC's end code

### Requirement: Writes
A write SHALL use Memory Area Write. A bit address SHALL be written with the area's bit code and SHALL leave the other bits of the word unchanged. `TF`, `CF`, `T` and `C` SHALL NOT be writable.

#### Scenario: Setting one bit
- **WHEN** a client writes `true` to `W10.3` and W10 holds 0x0001
- **THEN** W10 holds 0x0009

### Requirement: Transports and node addresses
The kind SHALL support FINS/TCP with the node address handshake (automatic or fixed client node) and FINS/UDP with a configured source node. It SHALL match responses to requests by service id and drop responses to requests that timed out. A TCP frame longer than 2048 bytes or shorter than its header SHALL end the connection.

#### Scenario: Automatic node over TCP
- **WHEN** a connector with `src_node` 0 connects and the PLC assigns client node 239
- **THEN** its commands carry source node 239 and the destination node the PLC reported

#### Scenario: All connections in use
- **WHEN** the PLC answers the handshake with error 0x20
- **THEN** the connector is in error with "all FINS/TCP connections of the PLC are in use" and retries with backoff

### Requirement: Operating mode
The connector SHALL read the CPU model at connect and the operating mode every `status_interval_ms`. In PROGRAM mode the connector SHALL be degraded and read values SHALL be `uncertain`. In MONITOR or RUN it SHALL be running and read values `good`.

#### Scenario: PLC switched to PROGRAM
- **WHEN** the PLC is switched to PROGRAM mode
- **THEN** within `status_interval_ms` the connector is `degraded` and values read are `uncertain`

#### Scenario: CPU fatal error
- **WHEN** Controller Status Read reports a fatal error flag
- **THEN** the connector is `degraded`, values read are `uncertain` and the flags are logged

### Requirement: Timeouts
A request that times out SHALL make its values `bad` and the connector degraded. After `reconnect_after_timeouts` timeouts in a row the connector SHALL reconnect.

#### Scenario: A PLC that stops answering
- **WHEN** the PLC stops answering with `reconnect_after_timeouts` 3
- **THEN** after the third timeout the connector reconnects

### Requirement: Closed connections
When a request finds the FINS/TCP connection closed by the PLC, the connector SHALL open it again, repeat the node handshake and send the request once more, at most once every 5 seconds, so that values stay `good`. Over UDP, the connector SHALL drop late datagrams before a request and take a response only from the destination node.

#### Scenario: The PLC closes an idle connection
- **WHEN** the PLC closes the FINS/TCP connection between two polls
- **THEN** the next poll reconnects, its values are `good` and the connector stays `running`

### Requirement: FINS point bridge
`fins-to-opcua` SHALL publish declared points as bridge-owned tags, polled every `poll_interval_ms` in one batched read, with optional `scale`/`offset` and write-back for points marked `writable`. It SHALL share no code with the other point bridges.

#### Scenario: Write-back
- **WHEN** an OPC UA client writes 40 to a writable point `D200:int16`
- **THEN** D200 in the PLC holds 40
