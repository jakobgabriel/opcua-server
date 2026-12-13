# Tasks

## 1. Codec
- [x] 1.1 Address parser: tag names, program scope, members, indexes, bits, element counts, types
- [x] 1.2 Encapsulation and CPF framing, Unconnected Send, symbolic and logical path segments
- [x] 1.3 Services: Read Tag, Read Tag Fragmented, Write Tag, Read-Modify-Write, Multiple Service Packet, Get Attributes All (identity), Get Instance Attribute List (tag list), template attributes and Read Template
- [x] 1.4 Value decode/encode: atomic types, arrays, strings, structures from templates
- [x] 1.5 Unit tests and a fuzz target

## 2. Connector kind `cip`
- [x] 2.1 Session, route path, timeouts, reconnect, reopen a closed session once
- [x] 2.2 Batched reads with fragmented fallback; writes with the controller's type; bit writes with Read-Modify-Write
- [x] 2.3 Identity at connect; status (major fault, PROGRAM mode) every `status_interval_ms`
- [x] 2.4 Browse: tag list and templates, cached, paged and filtered

## 3. Bridge, edges and tests
- [x] 3.1 `cip-to-opcua` as a self-contained module
- [x] 3.2 Edge PLC kind `cip`
- [x] 3.3 Logix emulator fixture; e2e for the kind, routes, browse, the bridge and an edge
- [x] 3.4 Misbehaving EtherNet/IP server in the chaos run

## 4. Docs and CI
- [x] 4.1 `docs/allen-bradley-cip.md`, connector reference, cross-links, architecture diagram, CHANGELOG, schemas, OpenAPI
- [x] 4.2 CI: fuzz target in the robustness workflow
