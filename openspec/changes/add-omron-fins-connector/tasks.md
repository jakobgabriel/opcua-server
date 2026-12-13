# Tasks

## 1. Codec
- [x] 1.1 Address parser (areas, EM banks, bits, timers/counters, types, word order)
- [x] 1.2 Frame codec: FINS header, Memory Area Read/Write, Controller Data/Status Read, end codes, FINS/TCP framing and handshake
- [x] 1.3 Value decode/encode (integers, floats, BCD, strings)
- [x] 1.4 Unit tests and a fuzz target

## 2. Connector kind `fins`
- [x] 2.1 TCP with the node handshake, and UDP; SID matching, timeouts, reconnect
- [x] 2.2 Batched reads with one-by-one fallback, writes (bits with the bit code)
- [x] 2.3 CPU model at connect; operating mode every `status_interval_ms`

## 3. Bridge, edges and tests
- [x] 3.1 `fins-to-opcua` as a self-contained module
- [x] 3.2 Edge PLC kind `fins`
- [x] 3.3 FINS emulator fixture, checked against the source of libfins and the Python `fins` package; e2e for the kind, routes, the bridge and an edge
- [x] 3.4 Misbehaving FINS server in the chaos run

## 4. Docs and CI
- [x] 4.1 `docs/omron-fins.md`, cross-links, architecture diagram, CHANGELOG, schemas, OpenAPI
- [x] 4.2 CI: fuzz target in the robustness workflow

## 5. Hardening
- [x] 5.1 Reopen a FINS/TCP connection the PLC closed and repeat the request once (at most every 5 s)
- [x] 5.2 UDP: drop late datagrams, take answers only from the destination node
- [x] 5.3 CPU fatal error flags from Controller Status Read: degraded, values uncertain
- [x] 5.4 Emulator `drop` and `fatal` controls; e2e and chaos cover them
