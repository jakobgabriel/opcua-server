# Tasks

## 1. S7 (snap7)
- [x] 1.1 `ci/build-snap7.sh`, snap7 loaded at run time (no build dependency); Docker image in 4.x
- [x] 1.2 Address and value codec `gw_s7.[ch]` with unit tests and a fuzz target
- [x] 1.3 `gw_kind_s7.c`: connect (rack/slot or TSAPs, connection type, port), batched multi-read, write, errors and quality, CPU state, browse, describe
- [x] 1.4 e2e `test_s7` against an in-process snap7 server

## 2. Point bridge
- [ ] 2.1 Generalise `modbus-to-opcua` to declared points of any polled kind; `s7-to-opcua`
- [ ] 2.2 e2e for `s7-to-opcua` incl. write-back and scaling

## 3. S7CommPlus
- [ ] 3.1 Transport: TPKT/COTP, S7CommPlus framing, VLQ and PValue codec (unit tests, fuzz target)
- [ ] 3.2 Session: CreateObject, InitSSL + TLS 1.3 (OpenSSL), integrity ids, password legitimation
- [ ] 3.3 Symbol catalog: explore, type info, symbol → access path; browse
- [ ] 3.4 Read/write by symbol (multi-variable requests), value conversion
- [ ] 3.5 `gw_kind_s7plus.c` and `s7plus-to-opcua`
- [ ] 3.6 e2e against the `s7commplus` emulator, V1 and TLS

## 4. Docs and CI
- [ ] 4.1 `docs/siemens-s7.md`, connectors/protocols/bridges pages, CHANGELOG
- [ ] 4.2 CI: snap7 and the emulator in the e2e and robustness workflows; chaos with an S7 peer
