# Tasks

## 1. Bridge
- [ ] 1.1 Config `fields` and `timestamp`, schema, validation against `extract`
- [ ] 1.2 Parse once, one item per field, missing and optional fields, source time
- [ ] 1.3 `types`, deadband, `stale_after_s`, resync and removal per field

## 2. Tests
- [ ] 2.1 e2e with VDA 5050 2.1 and 3.0.1 messages, missing fields, wrong types, `max_items`
- [ ] 2.2 Fuzz target and chaos run with broken JSON
- [ ] 2.3 Throughput: 100 vehicles, 20 fields, 1 message a second each

## 3. Docs
- [ ] 3.1 `bridges.md`, config reference, OpenAPI, example, `mobile-robots.md`, CHANGELOG
