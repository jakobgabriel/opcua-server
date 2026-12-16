# Tasks

## 1. Codec
- [x] 1.1 Address parser (devices, hex/decimal/octal numbers, series, bits of words, types, word order)
- [x] 1.2 Frame codec: 3E and 4E requests and responses, device parts for Q/L and iQ-R, end codes and error information, CPU model
- [x] 1.3 Value decode/encode (integers, floats, BCD, strings; bits in word and bit units)
- [x] 1.4 Unit tests and a fuzz target

## 2. Connector kind `melsec`
- [x] 2.1 TCP and UDP; 4E serial matching, a fresh 3E stream after a timeout, timeouts, reconnect
- [x] 2.2 Batched reads with one-by-one fallback; writes in bit and word units
- [x] 2.3 CPU model at connect; operating status (SD203) every `status_interval_ms`
- [x] 2.4 Reopen a TCP connection the PLC closed and repeat the request once (at most every 5 s)

## 3. Bridge, edges and tests
- [x] 3.1 `melsec-to-opcua` as a self-contained module
- [x] 3.2 Edge PLC kind `melsec` (the bridge type mapping is unit-tested; no e2e edge run)
- [x] 3.3 MELSEC emulator fixture, checked against the source of `pymcprotocol`; e2e for the kind (3E/TCP, 4E/UDP, iQ-R), routes and the bridge
- [x] 3.4 Misbehaving MELSEC PLC in the chaos run
- [x] 3.5 MELSEC PLC in the fault harness (`ci/plc_faults.py`)

## 4. Docs and CI
- [x] 4.1 `docs/mitsubishi-melsec.md`, cross-links, CHANGELOG, schemas, OpenAPI
- [x] 4.2 CI: fuzz target in the robustness workflow
