# Tasks

## 1. Codec
- [x] 1.1 Addresses (R, F, I, O, T, C, DB) and types
- [x] 1.2 Telegrams, checksum, read and write requests, replies, codes
- [x] 1.3 `ffp` and IEEE floats, with range checks
- [x] 1.4 Unit tests, with captured telegrams, and a fuzz target

## 2. Connector kind `saia`
- [x] 2.1 UDP, repeated reads, timeouts and loss
- [x] 2.2 Station number, given or asked for
- [x] 2.3 Batched reads with the one-by-one fallback, refused addresses for the quarantine
- [x] 2.4 Writes, read-only media
- [x] 2.5 CPU status every `status_interval_ms`

## 3. Bridge, edges and tests
- [x] 3.1 `saia-to-opcua` with poll rates
- [x] 3.2 Edge PLC kind `saia` (no e2e edge run)
- [x] 3.3 Emulator; e2e for the kind, routes, the bridge, lost and late datagrams
- [x] 3.4 Misbehaving PLC in the chaos run
- [x] 3.5 Saia in the fault harness (`ci/plc_faults.py`)
- [ ] 3.6 A read and write test on a real PCD, and through a PCD that is a gateway

## 4. Docs and CI
- [x] 4.1 `docs/saia-pcd.md`, cross-links, CHANGELOG, schemas, OpenAPI
- [x] 4.2 CI: fuzz target in the robustness workflow
