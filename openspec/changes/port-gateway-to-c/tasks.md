# Tasks

Requirements: this change's specs plus every spec of `add-rest-connector-interface`,
`add-opcua-feature-parity` and `add-protocol-bridges` (except `server/hub-methods`).

## 1. Foundation

- [x] 1.1 Add libwebsockets, libmosquitto, protobuf-c and libcurl to CMake, the Dockerfile and `LICENSE-THIRD-PARTY`; verify the binary builds in the dev container
- [x] 1.2 Implement `gw_loop` (queue, timers, wake-up) and the gateway thread started from `main.c`; verify unit test for ordering, timers and cross-thread posting
- [ ] 1.3 Port values, datatypes, coercion, inference, JSON pointer, globs, topic matching, name sanitising and SHA-256; verify unit tests carrying over every Python unit case
- [x] 1.4 Implement the embedded schema and JSON Schema subset validator, `--validate`, and config loading of the `hub` section (tokens, env secrets, warning for `hub.server`); verify unit tests with pointer errors

## 2. Tags and API

- [ ] 2.1 Implement the tag registry and its in-process projection (folders, DataTypes, EngineeringUnits, EURange, access, history, batched writes, client-write callback); verify integration test with an OPC UA client
- [ ] 2.2 Implement the HTTP server: routing, bearer auth with roles, problem+json, pagination, `/healthz`, `/readyz`, `/api/v1/openapi.json`; verify integration tests for auth and errors
- [ ] 2.3 Implement tag endpoints (CRUD, value, batch, history) and SSE `/api/v1/stream`; verify integration tests per management-api scenario
- [ ] 2.4 Implement persistence (state file, `origin`, `declared_in_config`); verify restart test

## 3. Connectors and routes

- [ ] 3.1 Implement the connector interface, kind registry, lifecycle/backoff, statistics, secret masking and connector endpoints; verify with a test kind
- [ ] 3.2 Implement the `opcua` connector (read, write, subscribe, browse, node, call, history, events, `nsu=`, reconnect) and the built-in `local` connector; verify integration tests against the binary itself
- [ ] 3.3 Implement the `mqtt` connector (3.1.1/5, TLS, will, formats, queue, MQTT 5 properties); verify integration tests with Mosquitto
- [ ] 3.4 Implement the `rest` connector (poll, push with retries, webhook inbound); verify integration tests with a local HTTP peer
- [ ] 3.5 Implement routes (modes, extract, scale, deadband, min interval, no echo, wildcard fan-in, create_tag) and endpoints; verify every routing scenario

## 4. WebSocket

- [ ] 4.1 Implement `/api/v1/ws` (auth, subscribe, read, write, call, events, bounded queues); verify integration tests incl. the slow-client scenario
- [ ] 4.2 Implement the `websocket` connector, client and server modes; verify integration tests in both modes, including reconnect and `on_connect`

## 5. Sparkplug B

- [ ] 5.1 Commit generated protobuf-c sources for `sparkplug_b.proto` and port the codec (datatypes, properties, templates, datasets, quality); verify unit tests
- [ ] 5.2 Port the host and edge sessions (STATE, bdSeq/seq, aliases, rebirth rules, primary host); verify integration tests with a scripted peer

## 6. Bridges, methods and events

- [ ] 6.1 Port the bridge framework (selectors, name mapper with persisted suffixes, items, rescan/grace, limits, write-back, statistics) and `/api/v1/bridges`; verify unit and API tests
- [x] 6.2 Port `opcua-to-mqtt` and `mqtt-to-opcua` on a topic-transport interface, and add `opcua-to-websocket` and `websocket-to-opcua` on it; verify integration tests for all four
- [x] 6.3 Port `sparkplug-to-opcua` and `opcua-to-sparkplug`; verify integration tests
- [x] 6.4 Port methods (MQTT `$call`, Sparkplug command metrics, MQTT/WebSocket `commands`, `Rebirth()`) as in-process async methods, and events; verify integration tests
- [x] 6.5 Remove `Hub/_Calls`, the hub-role client path for the gateway and `srv_hub_methods`' event protocol; verify the server tests still pass

## 7. Cut-over

- [ ] 7.1 Port the e2e checks to a C test program and `ci/e2e.sh`; one container in compose; verify locally
- [x] 7.2 Remove `hub/`, `python/`, Python examples (replaced by C client examples) and Python CI steps; verify `git ls-files '*.py'` is empty
- [ ] 7.3 Write `docs/protocols.md` (direction matrix), `docs/methods.md`, update README, `docs/rest-api.md`, `docs/connectors.md`, `docs/bridges.md` and the overview slides; verify the docs' config examples validate with `--validate`
