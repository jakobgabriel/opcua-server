# Design

## Context

- Requirements carried over unchanged: every spec of `add-rest-connector-interface`,
  `add-opcua-feature-parity` and `add-protocol-bridges`, except `server/hub-methods`.
- New requirements: `specs/gateway/*`, `specs/connectors/websocket`,
  `specs/management-api/websocket`, `specs/bridges/websocket`.
- open62541 1.4 is built with `UA_MULTITHREADING=100`, so the server API is thread-safe.

## Goals / Non-Goals

**Goals:**
- One C binary, one container, one config file; no Python anywhere in the product or tests.
- Behaviour and wire formats of the Python hub preserved (REST API, SSE, MQTT/Sparkplug payloads,
  address space), so existing configs, clients and dashboards keep working.
- WebSocket as a first-class protocol in both directions.

**Non-Goals:**
- New OPC UA features; HTTP/2; WebSocket compression (permessage-deflate) and binary frames
  other than as opaque base64 values.
- Hot reload of the config file (runtime changes still go through the API).

## Decisions

### D1. The gateway is a module of the server binary (`server/src/gw/`)
`main.c` starts the gateway after the server is configured when `hub.enabled` is true (default
when a `hub` section exists). The section keeps its name `hub` for config compatibility; docs
call the module "the gateway". *Alternative:* a second C binary talking OPC UA to the server, a
straight port of the Python design. Rejected: it keeps the session, the network hop and the
method helper protocol that motivated the change.

### D2. Threads communicate only through queues (actor model)
- **Server thread** (existing main loop): runs `UA_Server_run_iterate`; node callbacks (client
  writes, method calls) only post messages to the gateway.
- **Gateway thread** (`gw_loop`): owns all gateway state (tags, connectors' records, routes,
  bridges). A loop = a mutex-protected work queue + timer heap + an eventfd to wake it.
- **HTTP thread**: the libwebsockets service loop for REST, SSE, `/api/v1/ws` and WebSocket
  client connections. A request is parsed there, posted to the gateway thread, and the reply
  posted back (`lws_cancel_service` wakes it).
- **Connector threads**: each `opcua` connector runs its own `UA_Client` loop; each `mqtt` /
  `sparkplug` connector uses libmosquitto's threaded loop; `rest` connectors run blocking libcurl
  calls on their own `gw_loop`. They post values to the gateway thread.
No lock is held across a call into another component, so there is no lock ordering to get wrong.

### D3. Tags are projected with the server API
The gateway thread creates, writes and deletes nodes in `urn:opcua-server:hub` with
`UA_Server_add*/write/delete`, batching value writes every `hub.write_batch_ms` (default 20).
Client writes are detected with a value callback (`onWrite`) that ignores the admin session
(the gateway's own writes) and posts the value to the gateway. Access rules (read-only tags,
bridge write-back allow-lists) stay in `UserAccessLevel`.

### D4. Gateway-implemented methods are async method nodes completed in-process
Methods created by bridges are marked async; the server thread drains pending operations and
posts them to the gateway; the handler (MQTT command, Sparkplug rebirth) completes them with
`UA_Server_setAsyncOperationResult`. `hub.method_timeout_ms` keeps its meaning. `Hub/_Calls`,
`HubMethodCallEventType` and `_Calls/Complete` are removed.

### D5. Libraries
libwebsockets (HTTP server, WebSocket server and client), libmosquitto (MQTT 3.1.1/5, TLS,
will, MQTT 5 properties), protobuf-c with committed generated sources for `sparkplug_b.proto`,
libcurl (REST connector), cJSON (JSON). All available as Alpine and Debian packages.
*Alternative:* Mongoose (one file for HTTP/WS/MQTT) — rejected for its GPL licence.

### D6. One JSON value model
Values are cJSON trees plus quality, timestamps, status detail and origin
(`gw_value`). Datatype coercion, inference, JSON pointers, topic matching, globs and name
sanitising are small pure functions with unit tests, ported rule by rule from the Python code.

### D7. Schemas are compiled in
`config/schema/opcua-server.schema.json` is embedded at build time. A JSON Schema subset
validator (type, enum, const, pattern, min/max, required, properties, additionalProperties,
items, `$ref`, `allOf`, `anyOf`, `oneOf`, `if`/`then`/`else`) checks the config file, connector
configs and bridge specs with JSON-pointer errors, and the OpenAPI document embeds the kinds'
schemas as before.

### D8. WebSocket uses channels like MQTT topics
A WebSocket message `{"topic": "<channel>", "value": …, "quality": …, "timestamp": …}` is the
default envelope (configurable JSON pointers for other APIs, or `raw`). Channels use `/` levels
and MQTT-style `+`/`#` wildcards, so the MQTT bridge code serves both transports through one
"topic transport" interface (subscribe, publish).

### D9. Tests are C programs
`server/tests/` holds unit tests (pure functions, codecs, validator) and integration tests that
start the binary and Mosquitto and talk HTTP (libcurl), OPC UA (open62541 client), MQTT
(libmosquitto) and WebSocket (libwebsockets). `ctest` runs both; CI and `ci/e2e.sh` call them.

## Risks / Trade-offs

- [Rewrite risk] → behaviour is pinned by the existing specs; the integration tests are ported
  scenario by scenario before the Python code is deleted.
- [Memory safety in C] → ASan/UBSan build of the test suite in CI; bounded queues everywhere.
- [A slow connector blocks others] → each connector has its own thread (D2).

## Migration Plan

1. Build the C gateway next to the Python hub (both can run; the C gateway is off unless
   `hub.enabled` and no external hub is configured).
2. Port the tests; reach parity.
3. Remove the Python hub, CLI and tests; one container in compose; update docs.
Rollback: the last release before step 3 still ships the Python hub.

## Open Questions

- None blocking. WebSocket subprotocol negotiation for specific vendor APIs is left to
  configuration (`subprotocol`, `on_connect` messages).
