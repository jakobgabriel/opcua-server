# Tasks

## 1. Codec
- [x] 1.1 Address parser (object types by name, short form or number; instances; properties by name or number; array index)
- [x] 1.2 BVLC and NPDU (unicast, broadcast, forwarded; routing with DNET/DADR), APDUs, requests, ReadProperty and ReadPropertyMultiple answers, errors, rejects, aborts, I-Am
- [x] 1.3 Application tags: decode every primitive type and constructed values, encode the write types
- [x] 1.4 Unit tests and a fuzz target

## 2. Connector kind `bacnet`
- [x] 2.1 UDP link, Who-Is, routed devices, invoke ID matching, timeouts and loss
- [x] 2.2 Batched reads with ReadPropertyMultiple, status flags, halving, ReadProperty and one-by-one fallbacks
- [x] 2.3 Writes with priority and relinquish
- [x] 2.4 Device name and model at start; system-status every `status_interval_ms`
- [x] 2.5 Browse of the object-list with names, cached and paged

## 3. Bridge, edges and tests
- [x] 3.1 `bacnet-to-opcua` as a self-contained module
- [x] 3.2 Edge PLC kind `bacnet` (the bridge type mapping is unit-tested; no e2e edge run)
- [x] 3.3 BACnet emulator fixture; e2e for the kind (direct, Who-Is, routed, small APDU, no ReadPropertyMultiple), routes, browse and the bridge
- [x] 3.4 Misbehaving BACnet device in the chaos run
- [x] 3.5 BACnet device in the fault harness (`ci/plc_faults.py`)

## 4. Docs and CI
- [x] 4.1 `docs/bacnet.md`, cross-links, CHANGELOG, schemas, OpenAPI
- [x] 4.2 CI: fuzz target in the robustness workflow
