# Tasks

Prerequisite: `add-rest-connector-interface` implemented (connector runtime, tag registry,
route pipeline, management API).

## 1. Bridge framework

- [ ] 1.1 Implement the bridge model, config loading from `hub.bridges[]`, schema in `config/schema/opcua-server.schema.json`, and validation (`invalid_bridge`, connector kind/role checks); verify unit tests for each bridge type's valid and invalid configs
- [ ] 1.2 Implement the shared name mapper (templates, per-target sanitising, deterministic collision suffixes, `display_path`); verify unit tests for the `Line 1/Temp#1` and `Node Control/Rebirth` scenarios and suffix stability across restarts
- [ ] 1.3 Implement the bridge runtime: selector/pipeline lifecycle, `max_items`, rescan + `resync`, removal grace, status/statistics, warnings ring and SSE `bridge` events; verify with a dummy selector that add/remove/limit scenarios behave as specified
- [ ] 1.4 Implement tag ownership (`origin: bridge:<id>`, `managed_by_bridge`, cascade delete) and the asynchronous write-back engine (allow-list → tag access, timeout, restore + `write_failed`); verify unit tests with a dummy target that fails delivery
- [ ] 1.5 Add `/api/v1/bridges` endpoints (CRUD, `resync`, paginated `items`) to the API and OpenAPI document; verify API tests for create/get/delete/items and 409 on managed tags
- [ ] 1.6 Write `docs/bridges.md` (concepts, name mapping, write-back semantics incl. async behaviour); verify its config examples validate against the schema in a test

## 2. OPC UA selector

- [ ] 2.1 Extend the `opcua` connector with batched recursive browse (BrowseNext, depth, include/exclude) and batched attribute reads (DataType, ValueRank, AccessLevel, EngineeringUnits, EURange, Description); verify integration test against the server container lists the demo variables with correct metadata
- [ ] 2.2 Add model-change detection (GeneralModelChangeEvent where available, rescan otherwise); verify integration test where a node added via the hub's tag API appears in a running bridge's items

## 3. OPC UA → MQTT bridge

- [ ] 3.1 Implement topic mapping, json/raw payloads, qos/retain, deadband/min interval, `$meta` and `$status` (with last-will); verify e2e test with Mosquitto: demo variables appear under the prefix with retained `$meta`, and killing the hub publishes `offline`
- [ ] 3.2 Implement synchronous `…/set` write-back with `…/set/result`; verify e2e: allow-listed set writes the node and reports Good, a refused write reports the StatusCode, non-listed topics are ignored

## 4. MQTT → OPC UA bridge

- [ ] 4.1 Implement the MQTT selector (filters, excludes, retained discovery, reserved suffixes) and node mapping into bridge-owned tags; verify e2e: messages on `acme/plant1/#` become nodes under `UNS/...` readable via asyncua
- [ ] 4.2 Implement payload decoding (`auto`/`json`/`raw`, `extract`), `types` map and inference, drop-on-incompatible, staleness; verify unit tests for each scenario and an e2e stale check
- [ ] 4.3 Implement the explicit `map` mode into existing nodes of a remote `opcua` connector; verify integration test writing into a second server container
- [ ] 4.4 Wire asynchronous write-back to MQTT publish; verify e2e: allowed OPC UA write publishes, non-allowed write gets `BadUserAccessDenied`, broker-down write restores the node and records `write_failed`

## 5. Sparkplug B connector

- [x] 5.1 Vendor generated `sparkplug_b_pb2` from Eclipse Tahu's `.proto`, add `protobuf` dependency and EPL-2.0 entry in `LICENSE-THIRD-PARTY`; verify encode/decode round-trip tests for every datatype, arrays, DataSet and Template
- [x] 5.2 Implement connector config, topic namespace parsing/building and the datatype + quality mapping tables; verify unit tests for `invalid_config`, topic parsing and each mapping row
- [x] 5.3 Implement the host role: subscriptions, STATE publish + will, per-node state (bdSeq, seq, aliases), reorder buffer, stale marking, rate-limited rebirth; verify tests with a scripted edge simulator for alias resolution, old-bdSeq NDEATH, seq gap → single rebirth
- [x] 5.4 Implement the edge role: NDEATH will with bdSeq, primary-host wait, NBIRTH/DBIRTH ordering, seq handling, rebirth on NCMD, persisted aliases, `both` role with two sessions; verify tests with a scripted host for each scenario
- [x] 5.5 Write `docs/sparkplug.md` (roles, mapping tables, interop notes); verify mapping tables in the doc are generated from the code tables

## 6. Sparkplug → OPC UA bridge

- [ ] 6.1 Implement BIRTH-driven item creation, node tree mapping, `include_control`, `_Online`/`_LastBirth` nodes, property mapping (engUnit, engLow/High, description, readOnly); verify e2e with the edge simulator: nodes, DataTypes and EngineeringUnits are correct
- [ ] 6.2 Implement DATA updates, DEATH staleness, re-BIRTH re-sync with removal grace, historical metrics to tag history; verify e2e for each scenario
- [ ] 6.3 Implement NCMD/DCMD write-back (alias + datatype), offline handling via async failure, rebirth via control node; verify e2e: setpoint write produces the expected DCMD, offline write restores the node

## 7. OPC UA → Sparkplug bridge

- [ ] 7.1 Implement device grouping (`per_root`, `per_folder`, explicit), metric definitions with stable aliases and properties, NBIRTH/DBIRTH; verify e2e with a scripted Sparkplug host: births contain the expected metrics, aliases survive hub restart
- [ ] 7.2 Implement report-by-exception with batching, quality property mapping, DDEATH/DBIRTH on source connector loss/recovery, DBIRTH on structure change; verify e2e for each scenario
- [ ] 7.3 Implement DCMD/NCMD → OPC UA writes with allow-list and rejection counting; verify e2e for allowed and rejected commands

## 8. Methods and events

- [ ] 8.1 Build the server with `UA_MULTITHREADING=100`; implement `server/hub-methods` (async hub methods, `Hub/_Calls` events, `Complete`, timeout, `BadServerNotConnected`); verify with an asyncua test client acting as hub and as caller
- [ ] 8.2 Implement MQTT request/response for OPC UA methods (allow-list, MQTT 5 correlation, 3.1.1 result topic, `$method` signature, concurrency limit); verify e2e with MQTT 5 and 3.1.1 clients against the demo `Add` method
- [ ] 8.3 Implement Sparkplug command metrics for methods (`In/*`, `Execute`, `CallId`, `Out/*`, `Status`, `Busy`); verify e2e with a scripted Sparkplug host, including execute-while-busy
- [ ] 8.4 Implement MQTT `commands` and Sparkplug `Rebirth()` as hub methods; verify e2e: an OPC UA call produces the request and returns the ack, rebirth sends the NCMD
- [ ] 8.5 Implement event forwarding to MQTT and Sparkplug with `events_dropped`; verify e2e including a broker outage

## 9. End-to-end and docs

- [ ] 9.1 Add an e2e round trip to `ci/e2e.sh`: OPC UA (local demo) → Sparkplug edge → Sparkplug host bridge → OPC UA nodes → MQTT bridge → Mosquitto, asserting value and quality arrive within 1 s; verify the CI workflow passes
- [ ] 9.2 Add `examples/bridges/` config files for all four directions and update README feature matrix; verify each example config validates and starts in the e2e job

## Workflow follow-up

- Implement after `add-rest-connector-interface`; archive that change first so these specs land
  next to its capabilities.
- Archive this change after implementation and review.
