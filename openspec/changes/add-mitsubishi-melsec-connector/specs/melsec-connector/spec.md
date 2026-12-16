# Spec Delta

## Purpose

Reads and writes Mitsubishi MELSEC devices over the MC protocol (binary 3E and 4E frames, TCP and UDP).

## ADDED Requirements

### Requirement: MELSEC device addresses
The `melsec` kind SHALL accept the bit devices X, Y, M, L, F, V, S, SM, B, SB, DX, DY, TS, TC, SS, SC, CS, CC and the word devices D, SD, W, SW, R, ZR, Z, TN, SN, CN with a device number: hexadecimal for X, Y, B, SB, DX, DY, W, SW, ZR, octal for X and Y on `fx5`, decimal otherwise. An address that cannot be parsed SHALL be refused with 422 and a message.

#### Scenario: A float in D
- **WHEN** a route reads `plc1:D100:float32` and the PLC holds 12.5 in D100–D101, low word first
- **THEN** the tag value is 12.5 with quality `good`

#### Scenario: An input in hexadecimal
- **WHEN** a route reads `plc1:X1F` and input X1F is on
- **THEN** the tag value is `true`

#### Scenario: Octal inputs on an FX5
- **WHEN** a connector has `series` `fx5` and an address is `X18`
- **THEN** the address is refused, because 8 is not an octal digit

### Requirement: Types and word order
A `melsec` address SHALL take an optional bit of a word device (`.0` to `.F`), an optional type (bool, int16, uint16, int32, uint32, int64, uint64, float32, float64, bcd16, bcd32, string<n>) and an optional word order. The default order for 32- and 64-bit values SHALL be `cdab` (low word first).

#### Scenario: A bit of a word
- **WHEN** a route reads `plc1:D10.1` and D10 holds 10
- **THEN** the tag value is `true`

### Requirement: Request formats
The connector SHALL send Q/L requests (3-byte device numbers, 1-byte device codes, subcommands 0000 and 0001) for `series` `ql` and `fx5`, and iQ-R requests (4-byte device numbers, 2-byte device codes, subcommands 0002 and 0003) for `iqr`. It SHALL send 3E frames by default and 4E frames with `frame` `4e`.

#### Scenario: An iQ-R
- **WHEN** a connector with `series` `iqr` reads D7
- **THEN** the PLC receives a Batch Read with subcommand 0002 and a 4-byte device number

### Requirement: Batched reads
A read of several `melsec` addresses SHALL group them by device and units and send one Batch Read for each run of addresses at most `max_gap` words apart, up to `max_words` words. Bits of bit devices SHALL be read in words of 16 points; timer and counter contacts and coils in bit units. When the PLC refuses a request for several addresses, the connector SHALL read them one by one, so that only the refused address is `bad`.

#### Scenario: Neighbouring words, one request
- **WHEN** D0, D1 and D2:int32 are read together
- **THEN** the PLC receives one Batch Read for 4 words

#### Scenario: One address out of range
- **WHEN** D100 and D40000 are read together and the PLC refuses D40000
- **THEN** D100 is `good` and D40000 is `bad` with the PLC's end code

### Requirement: Writes
A write SHALL use Batch Write: a bool of a bit device in bit units, every other value in word units. Bits of word devices and timer and counter contacts and coils SHALL NOT be writable; a write to them SHALL be refused with 422.

#### Scenario: Switching an output
- **WHEN** a client writes `false` to `Y10`
- **THEN** the PLC receives a Batch Write of one point in bit units and Y10 is off

#### Scenario: A bit of a word
- **WHEN** a client writes `true` to `D1.3`
- **THEN** the write is refused with 422 and the PLC receives nothing

### Requirement: Operating status
The connector SHALL read the CPU model at connect and the operating status (SD203) every `status_interval_ms`. In STOP or PAUSE the connector SHALL be degraded and read values SHALL be `uncertain`. In RUN or STEP-RUN it SHALL be running and read values `good`.

#### Scenario: PLC switched to STOP
- **WHEN** the PLC is switched to STOP
- **THEN** within `status_interval_ms` the connector is `degraded` and values read are `uncertain`

### Requirement: Timeouts and late answers
A request that times out SHALL make its values `bad` and the connector degraded. After `reconnect_after_timeouts` timeouts in a row the connector SHALL reconnect. With 4E frames an answer whose serial number is not the request's SHALL be dropped. With 3E frames over TCP the connector SHALL open a new connection after a timeout before it sends the next request.

#### Scenario: A PLC that stops answering
- **WHEN** the PLC stops answering with `reconnect_after_timeouts` 3
- **THEN** after the third timeout the connector reconnects

### Requirement: Malformed answers
A response whose subheader is not the frame's response, or whose data length is below 2 or above 4098 bytes, SHALL end the connection with a message. A response with another number of words or points than requested SHALL make the values concerned `bad`.

#### Scenario: A port set to ASCII
- **WHEN** the PLC answers in ASCII code
- **THEN** the connection ends with a message that the port must be set to binary

### Requirement: Closed connections
When a request finds the TCP connection closed by the PLC, the connector SHALL open it again and send the request once more, at most once every 5 seconds, so that values stay `good`. Over UDP, the connector SHALL drop late datagrams before a request.

#### Scenario: The PLC closes an idle connection
- **WHEN** the PLC closes the TCP connection between two polls
- **THEN** the next poll reconnects, its values are `good` and the connector stays `running`

### Requirement: MELSEC point bridge
`melsec-to-opcua` SHALL publish declared points as bridge-owned tags, polled every `poll_interval_ms` in one batched read, with optional `scale`/`offset` and write-back for points marked `writable`. It SHALL share no code with the other point bridges.

#### Scenario: Write-back
- **WHEN** an OPC UA client writes 4 to a writable point `D201` with `scale` 0.1
- **THEN** D201 in the PLC holds 40
