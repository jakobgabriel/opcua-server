# Tasks

## 1. Codec
- [x] 1.1 Addresses (channel, hexadecimal and decimal numbering, bits, types, orders)
- [x] 1.2 Read and write commands, values, replies, error codes, models
- [x] 1.3 Unit tests and a fuzz target

## 2. Connector kind `keyence`
- [x] 2.1 TCP and UDP, timeouts and loss, reopening a closed connection, a new socket after a timeout
- [x] 2.2 Batched reads with the one-by-one fallback, refused addresses for the quarantine
- [x] 2.3 Writes, read-only devices
- [x] 2.4 Model at start; mode and error number every `status_interval_ms`

## 3. Bridge, edges and tests
- [x] 3.1 `keyence-to-opcua` with poll rates
- [x] 3.2 Edge PLC kind `keyence` (the bridge type mapping is unit-tested; no e2e edge run)
- [x] 3.3 Emulator; e2e for the kind (TCP, UDP), routes, the bridge and late replies
- [x] 3.4 Misbehaving PLC in the chaos run
- [x] 3.5 Keyence in the fault harness (`ci/plc_faults.py`)
- [ ] 3.6 A read and write test on a real KV, including the byte order of strings

## 4. Docs and CI
- [x] 4.1 `docs/keyence-kv.md`, cross-links, CHANGELOG, schemas, OpenAPI
- [x] 4.2 CI: fuzz target in the robustness workflow
