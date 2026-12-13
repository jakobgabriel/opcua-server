# Tasks

## 1. S7 (snap7)
- [x] 1.1 `ci/build-snap7.sh`, snap7 loaded at run time (no build dependency); Docker image in 4.x
- [x] 1.2 Address and value codec `gw_s7.[ch]` with unit tests and a fuzz target
- [x] 1.3 `gw_kind_s7.c`: connect (rack/slot or TSAPs, connection type, port), batched multi-read, write, errors and quality, CPU state, browse, describe
- [x] 1.4 e2e `test_s7` against an in-process snap7 server

## 2. Point bridge
- [x] 2.1 `s7-to-opcua` and `s7plus-to-opcua` as self-contained bridge modules (no code shared with `modbus-to-opcua`)
- [x] 2.2 e2e for `s7-to-opcua` incl. write-back and scaling
- [x] 2.3 e2e: S7 point -> OPC UA read -> `opcua-to-mqtt` -> MQTT value, incl. a PLC-side change and CPU STOP
- [x] 2.4 Paged and filtered browse; one-request `s7` root; `s7plus` page-aware browse and catalog reload backoff (measured with 100,000 symbols)

## 3. S7CommPlus
- [x] 3.1 Transport: TPKT/COTP, S7CommPlus framing, VLQ and PValue codec (unit tests, fuzz target)
- [x] 3.2 Session: CreateObject, InitSSL + TLS 1.3 (OpenSSL), integrity ids, password legitimation
- [x] 3.3 Symbol catalog: explore, type info, symbol → access path; browse
- [x] 3.4 Read/write by symbol (multi-variable requests), value conversion
- [x] 3.5 `gw_kind_s7plus.c` and `s7plus-to-opcua`
- [x] 3.6 e2e against the `s7commplus` emulator, V1 and TLS

## 4. Docs and CI
- [x] 4.1 `docs/siemens-s7.md`, connectors/protocols/bridges pages, CHANGELOG
- [x] 4.2 CI: snap7 and the emulator in the e2e and robustness workflows
- [x] 4.3 Chaos run with misbehaving S7 peers (`ci/chaos/s7_chaos.py`: a broken S7comm PLC, corrupted S7CommPlus replies, emulator restarts); found and fixed: snap7 trusts reply lengths (`ci/snap7-bounds.patch`, guarded read buffers, PDU below 240 refused) and out-of-range timestamps overflowing the OPC UA conversion

## 5. Structs and arrays
- [x] 5.1 `s7plus`: a whole struct or array reads as JSON (objects, arrays nested per dimension, arrays of structs), batched, at most 2000 values; e2e with a 2D array and an array of structs
- [x] 5.2 `s7` arrays by count (`DB1.DBD0:real[10]` -> a JSON array in one request)
- [x] 5.3 `s7` UDTs from TIA Portal sources (`udts.files`) or explicit layouts (`udts.types`), decoded to JSON: S7 non-optimized offsets, nested UDTs and structs, multi-dimensional arrays, describe lists members with absolute addresses; unit tests against TIA offsets, fuzzing, e2e (route, API, bridge, OPC UA)
- [x] 5.5 `s7` UDTs over REST (`/connectors/{id}/udts[/{name}]`: list, get, put source or layout, delete), applied without a reconnect, refused with 409 when a route or bridge would break; generic connector config resources and live keys in the core; e2e
- [x] 5.6 `expand: true` on `s7-to-opcua` and `s7plus-to-opcua` points: one typed, writable OPC UA variable per struct, UDT or array member (s7 from the layouts, following REST changes; s7plus browsed after each connect); e2e
- [ ] 5.4 Idea: `s7plus` writes of a whole struct or array (or a partial object)
