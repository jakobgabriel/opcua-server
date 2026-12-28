# Tasks

## 1. Codec
- [x] 1.1 Addresses (MB, SB, I, O, MI, SI, ML, SL, DW, SDW, MF, SF, T, C) and types
- [x] 1.2 ASCII and binary messages, checksums, read and write requests, replies
- [x] 1.3 Unit tests with independently computed messages, and a fuzz target

## 2. Connector kind `unitronics`
- [x] 2.1 TCP, identification, timeouts, loss, one transparent reconnect
- [x] 2.2 Batched reads with the one-by-one fallback, refused and unanswered addresses for the quarantine
- [x] 2.3 Writes, read-only operands

## 3. Bridge, edges and tests
- [x] 3.1 `unitronics-to-opcua` with poll rates
- [x] 3.2 Edge PLC kind `unitronics` (no e2e edge run)
- [x] 3.3 Emulator; e2e for the kind, routes, the bridge, late replies and dropped connections
- [x] 3.4 Misbehaving PLC in the chaos run
- [x] 3.5 Unitronics in the fault harness (`ci/plc_faults.py`)
- [ ] 3.6 A read and write test on a real Vision or Samba: float and timer units, operands it does not have, a unit id above 9

## 4. Docs and CI
- [x] 4.1 `docs/unitronics.md`, cross-links, CHANGELOG, schemas, OpenAPI
- [x] 4.2 CI: fuzz target in the robustness workflow
