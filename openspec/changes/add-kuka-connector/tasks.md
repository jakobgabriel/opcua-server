# Tasks

## 1. Before building
- [ ] 1.1 Check byte order, tail and limits in the program's source; decide on support for the C3 Bridge
- [ ] 1.2 Find a robot or KUKA's simulator for a test

## 2. Module
- [ ] 2.1 Codec: requests, replies, KRL values (numbers, booleans, enums, text, structures); unit tests and a fuzz target
- [ ] 2.2 Connector kind: poll, one read per variable, reconnect, quarantine, writes behind a policy
- [ ] 2.3 Bridge `kuka-to-opcua`

## 3. Tests
- [ ] 3.1 Emulator, e2e, ASan, UBSan, TSan, fault scenarios, chaos
- [ ] 3.2 Load on the controller: how many variables a second without harm
- [ ] 3.3 On a real robot

## 4. Docs
- [ ] 4.1 Protocol page with the security notes, schemas, connector docs, example, CHANGELOG
