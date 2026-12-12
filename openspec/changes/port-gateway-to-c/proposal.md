# Proposal

## Why

The project is two programs in two languages: the OPC UA server in C (open62541) and the hub in
Python (REST API, connectors, routes, bridges), which talks to the server as an OPC UA client.
That split costs a second runtime (Python, ~10 000 lines, its own container), a network hop and
a special session for every value, and a server-side helper protocol (`Hub/_Calls`) just so the
hub can implement methods. Operations wants one artifact in one language: a single C binary
that is the OPC UA server *and* the integration gateway.

At the same time the gateway gains WebSocket as its next protocol, inbound and outbound, and
every protocol is documented and tested in both directions: OPC UA, MQTT, Sparkplug B, REST and
WebSocket can each bring data in and take data out.

## What Changes

- **Single C binary.** The gateway (tags, connectors, routes, bridges, REST API, persistence)
  is rewritten in C and runs inside the `opcua-server` process. It reads the same `hub` section
  of the config file and serves the same `/api/v1` REST API, SSE stream and health endpoints.
  The Python hub (`hub/`), the Python CLI (`python/`) and all Python tests and examples are
  removed. **BREAKING** for anyone importing the Python packages; the config file, REST API,
  OPC UA address space and MQTT/Sparkplug wire formats stay compatible.
- **In-process address space.** Tags become nodes through the server API directly instead of an
  OPC UA client session. Methods the gateway implements (MQTT `commands`, Sparkplug
  `Rebirth()`) are asynchronous method nodes completed in-process; the `Hub/_Calls` event
  protocol and the `hub.server` client settings are no longer needed (`hub.server` is ignored
  with a warning).
- **WebSocket, both directions:**
  - `GET /api/v1/ws`: a WebSocket API for clients (browsers, apps) to subscribe to tags, read
    and write values and call methods, with the REST API's token roles.
  - Connector kind `websocket`: as a *client* it connects to an external WebSocket server; as a
    *server* it accepts WebSocket clients at `/api/v1/connectors/{id}/ws`. Messages are mapped
    to channels (topic-like addresses), so routes work in both directions.
  - Bridge types `opcua-to-websocket` and `websocket-to-opcua`, sharing the MQTT bridges'
    selection, naming, payload and write-back rules.
- **Every protocol in both directions**, documented in a direction matrix (`docs/protocols.md`)
  and covered by the integration tests: OPC UA (local server and remote servers via the `opcua`
  connector), MQTT, Sparkplug B, REST and WebSocket.
- **Method documentation**: `docs/methods.md` describes every way to call and implement methods
  across protocols.
- C test suite (unit + integration, `ctest`) replaces pytest; e2e scripts call C test programs.

## Capabilities

### New Capabilities

- `gateway/runtime`: the gateway runs inside the server process: one binary, threading model,
  in-process tag projection and methods, config compatibility, removal of the Python runtime.
- `connectors/websocket`: the `websocket` connector kind (client and server modes).
- `management-api/websocket`: the `/api/v1/ws` WebSocket API.
- `bridges/websocket`: `opcua-to-websocket` and `websocket-to-opcua` bridges.
- `gateway/protocol-directions`: every supported protocol works inbound and outbound.

### Modified Capabilities

None in `openspec/specs` (the earlier changes are not archived yet). This change keeps every
requirement of `add-rest-connector-interface`, `add-opcua-feature-parity` and
`add-protocol-bridges` except `server/hub-methods`, which `gateway/runtime` supersedes: the
hub's methods no longer need a client-facing call/complete protocol.

## Impact

- Code: new `server/src/gw/` (~15 000 lines of C); `hub/`, `python/`, `ci/e2e_hub.py` and the
  Python examples removed; `docker/Dockerfile.hub` and `compose/compose.hub.yml` removed (the
  server image serves the API on port 8080).
- Dependencies (all permissive): libwebsockets (MIT), libmosquitto (EPL-2.0/EDL-1.0),
  protobuf-c (BSD-2), libcurl (curl), cJSON (MIT, already vendored).
- Users of the Python CLI use `docker compose` or the binary's `--validate` instead.
