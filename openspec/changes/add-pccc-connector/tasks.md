# Tasks

## 1. Codec
- [x] 1.1 Address parser (O, I, S, B, N, F, L, ST, A, T, C, R; members, bits, I/O words, bits across a B file; formatting)
- [x] 1.2 Encapsulation, common packet format (unconnected and connected items), Forward Open and Close, identity
- [x] 1.3 Execute PCCC requests and replies (STS, EXT STS, CIP status), address fields with extended numbers
- [x] 1.4 Values: decode every file type, encode writes and masked writes
- [x] 1.5 Unit tests and a fuzz target

## 2. Connector kind `pccc`
- [x] 2.1 TCP link, session, Forward Open (connected) or unconnected messages, late reply matching, timeouts and loss
- [x] 2.2 Batched reads per file with the one-by-one fallback
- [x] 2.3 Writes and masked bit writes, read-only files and members
- [x] 2.4 Identity at start; S:1 (mode and major fault) every `status_interval_ms`
- [x] 2.5 Reopening a closed connection without a gap

## 3. Bridge, edges and tests
- [x] 3.1 `pccc-to-opcua` as a self-contained module
- [x] 3.2 Edge PLC kind `pccc` (the bridge type mapping is unit-tested; no e2e edge run)
- [x] 3.3 PCCC emulator fixture; e2e for the kind (connected, unconnected, refused Forward Open, small replies), routes and the bridge
- [x] 3.4 Misbehaving processor in the chaos run
- [x] 3.5 PCCC processor in the fault harness (`ci/plc_faults.py`)

## 4. Docs and CI
- [x] 4.1 `docs/allen-bradley-pccc.md`, cross-links, CHANGELOG, schemas, OpenAPI
- [x] 4.2 CI: fuzz target in the robustness workflow
