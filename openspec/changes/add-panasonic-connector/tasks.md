# Tasks

## 1. Codec
- [x] 1.1 Addresses (relays with a hexadecimal digit, words, contacts, bits, types, orders)
- [x] 1.2 Frames, checksum, read and write commands, values, replies, error codes, status
- [x] 1.3 Unit tests and a fuzz target

## 2. Connector kind `panasonic`
- [x] 2.1 TCP and UDP, timeouts and loss, reopening a closed connection, a new socket after a timeout
- [x] 2.2 Expansion frames, found out at connect
- [x] 2.3 Batched reads with the one-by-one fallback, refused addresses for the quarantine
- [x] 2.4 Writes, read-only devices
- [x] 2.5 Mode and self-diagnostic error every `status_interval_ms`

## 3. Bridge, edges and tests
- [x] 3.1 `panasonic-to-opcua` with poll rates
- [x] 3.2 Edge PLC kind `panasonic` (the bridge type mapping is unit-tested; no e2e edge run)
- [x] 3.3 Emulator; e2e for the kind (TCP, UDP), routes, the bridge, late replies and a PLC without expansion frames
- [x] 3.4 Misbehaving PLC in the chaos run
- [x] 3.5 Panasonic in the fault harness (`ci/plc_faults.py`)
- [ ] 3.6 A read and write test on a real FP, including the byte order of strings

## 4. Docs and CI
- [x] 4.1 `docs/panasonic-fp.md`, cross-links, CHANGELOG, schemas, OpenAPI
- [x] 4.2 CI: fuzz target in the robustness workflow
