# opcua-server — fast-start OPC UA server (open62541)

A configurable, single-command OPC UA server built on
[open62541](https://github.com/open62541/open62541), with a built-in
**gateway** that manages the server's address space over a REST and WebSocket
API and connects it to MQTT, Sparkplug B, WebSocket, HTTP APIs and other OPC UA
servers, in both directions. Everything is one C binary in a small Alpine
Docker image, deployable with Docker Compose, Kubernetes (Kustomize) or Helm.

**Documentation: <https://jakobgabriel.github.io/opcua-server/>** (built from
[`docs/`](docs) with Docusaurus in [`website/`](website)).

```bash
# One-shot demo
docker compose -f compose/docker-compose.yml up -d
# Server now listening on opc.tcp://localhost:4840

# Server + gateway (REST API on http://localhost:8080/api/v1)
HUB_ADMIN_TOKEN=change-me docker compose -f compose/docker-compose.yml -f compose/compose.hub.yml up -d
curl -s localhost:8080/readyz
```

## What you get

- **Server** — single C binary linking open62541 v1.4.6 (mbedTLS, all major
  `UA_ENABLE_*` flags ON).
- **Configurable at start-up** — one JSON file controls endpoint, security
  policies, auth modes, session limits, simulators, PubSub, historizing,
  discovery, custom nodesets, and log level.
- **Demo content out of the box** — `Demo/Sine`, `Demo/Ramp`,
  `Demo/Counter`, `Demo/Random` simulated variables; `Demo/Add(x,y)` and
  `Demo/Echo(s)` methods; periodic events on the Server node.
- **User nodeset loading** — drop a `nodeset2.xml` into `nodesets/`,
  reference it in config, server loads it at startup.
- **Profiles** — `default` (anonymous), `secure` (Basic256Sha256 + user/pass +
  auto-generated cert), `pubsub-mqtt` (Mosquitto sidecar, publishes Sine to
  `opcua/server/sine`).
- **Gateway (REST + WebSocket API, connectors, bridges)** — create tags (OPC UA
  variables under `Objects/Hub`), connectors (`opcua`, `mqtt`, `sparkplug`,
  `websocket`, `rest`) and routes between them over HTTP. Bridges mirror whole
  trees between OPC UA and MQTT, Sparkplug B or WebSocket in **both**
  directions, with write-back, methods and events. Runs inside the server
  process. See [`docs/protocols.md`](docs/protocols.md),
  [`docs/methods.md`](docs/methods.md), [`docs/bridges.md`](docs/bridges.md),
  [`docs/rest-api.md`](docs/rest-api.md) and [`docs/connectors.md`](docs/connectors.md).
- **Config check** — `opcua-server --validate config.json` checks a config
  against the JSON Schema without starting the server.

## Feature matrix

| Feature                       | Built-in | Runtime toggle                            |
|-------------------------------|----------|-------------------------------------------|
| Subscriptions + MonitoredItem | yes      | (always on)                               |
| Methods (Add, Echo)           | yes      | `demo.methods`                            |
| Events / Alarms               | yes      | `demo.events`                             |
| Historizing (in-memory)       | yes      | `historizing.enabled`                     |
| Encryption (mbedTLS)          | yes      | `security.policies`                       |
| PubSub UDP / MQTT / Ethernet  | yes      | `pubsub.enabled` + `transport`            |
| Discovery (LDS + mDNS)        | yes      | `discovery.{lds_url,mdns_enabled}`        |
| JSON / XML encoding           | yes      | (always on)                               |
| Diagnostics                   | yes      | `diagnostics.enabled`                     |
| Custom nodeset2.xml loading   | yes      | `nodeset_files: ["..."]`                  |
| Anonymous / user-pass / x509  | yes      | `auth.{anonymous,username_password,x509}` |
| Configurable simulators       | yes      | `simulators: [...]`                       |
| REST management API (gateway) | yes      | `hub` section, `compose.hub.yml`          |
| WebSocket API (`/api/v1/ws`)  | yes      | `hub` section (same port as REST)         |
| Connectors: OPC UA, MQTT, REST| yes      | `POST /api/v1/connectors`                 |
| Connector: WebSocket (client/server) | yes | `POST /api/v1/connectors` (`kind: websocket`) |
| Routes with transforms        | yes      | `POST /api/v1/routes`                     |
| Connector: Sparkplug B (host/edge) | yes | `POST /api/v1/connectors` (`kind: sparkplug`) |
| Bridge: OPC UA → MQTT         | yes      | `POST /api/v1/bridges` (`opcua-to-mqtt`)  |
| Bridge: MQTT → OPC UA         | yes      | `POST /api/v1/bridges` (`mqtt-to-opcua`)  |
| Bridge: Sparkplug B → OPC UA  | yes      | `POST /api/v1/bridges` (`sparkplug-to-opcua`) |
| Bridge: OPC UA → Sparkplug B  | yes      | `POST /api/v1/bridges` (`opcua-to-sparkplug`) |
| Bridge: WebSocket → OPC UA    | yes      | `POST /api/v1/bridges` (`websocket-to-opcua`) |
| Bridge: OPC UA → WebSocket    | yes      | `POST /api/v1/bridges` (`opcua-to-websocket`) |
| Methods and events over bridges | yes    | bridge `options.methods` / `options.events` / `options.commands` |
| Methods implemented by the gateway | yes | `hub.method_timeout_ms`                   |

## Quickstart variants

### Docker

```bash
docker build -t opcua-server -f docker/Dockerfile .

# Open demo on 4840
docker run --rm -p 4840:4840 opcua-server

# Custom port
docker run --rm -p 14840:4840 -e OPCUA_PORT=4840 opcua-server

# Use the secure profile by mounting a different config
docker run --rm -p 4840:4840 \
  -v "$PWD/config/secure.json:/etc/opcua-server/config.json:ro" \
  -v opcua-pki:/var/lib/opcua-server/pki \
  opcua-server

# PubSub + Mosquitto
docker compose -f compose/docker-compose.yml \
               -f compose/compose.pubsub-mqtt.yml up -d
mosquitto_sub -t 'opcua/server/#' -v
```

### Native binary

```bash
./opcua-server --validate my-config.json    # schema check only
./opcua-server --config my-config.json      # run
```

### Use the gateway

```bash
export HUB=http://localhost:8080 AUTH="Authorization: Bearer $HUB_ADMIN_TOKEN"

# a tag is an OPC UA variable (ns=urn:opcua-server:hub, Objects/Hub/Line1/Speed)
curl -s -X POST $HUB/api/v1/tags -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"name": "Line1/Speed", "datatype": "double", "unit": "m/min"}'

# an MQTT broker, and a route from a topic into the tag
curl -s -X POST $HUB/api/v1/connectors -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"id": "broker1", "kind": "mqtt", "config": {"broker_url": "mqtt://mosquitto:1883"}}'
curl -s -X POST $HUB/api/v1/routes -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"id": "speed-in", "source": "broker1:plant/line1/speed", "target": "tag:Line1/Speed"}'
```

The full API is in [`docs/rest-api.md`](docs/rest-api.md) and at
`/api/v1/docs` on a running server.

### Talk to it

C client examples (open62541 client API) are built with the server:

```bash
./server/build/example_browse_read      # Browse + read Demo
./server/build/example_subscribe        # 10 sine updates
./server/build/example_call_method      # Add(2,3), Echo("...")
```

See [`examples/README.md`](examples/README.md); any OPC UA client (UaExpert,
open62541, asyncua, ...) works too.

## Deployment

| Target | Start with | Docs |
|---|---|---|
| Docker | `docker run -p 4840:4840 ghcr.io/jakobgabriel/opcua-server:main` | [docs/deployment/docker.md](docs/deployment/docker.md) |
| Docker Compose | `docker compose -f compose/docker-compose.yml up -d` (+ `compose.secure.yml`, `compose.pubsub-mqtt.yml`, `compose.hub.yml`) | [docs/deployment/docker-compose.md](docs/deployment/docker-compose.md) |
| Kubernetes | `kubectl apply -n opcua -k deploy/kubernetes/overlays/demo` (overlays `demo`, `gateway`, `secure`) | [docs/deployment/kubernetes.md](docs/deployment/kubernetes.md) |
| Helm | `helm install opcua deploy/helm/opcua-server -n opcua --create-namespace` | [docs/deployment/helm.md](docs/deployment/helm.md) |

Images are published to `ghcr.io/jakobgabriel/opcua-server` (`main`, and
`X.Y.Z` for release tags, amd64 + arm64); the chart to
`oci://ghcr.io/jakobgabriel/charts/opcua-server` on release tags. Before going
live, read the [production checklist](docs/deployment/production.md).

## Configuration

A single JSON file. Resolution order: `--config PATH` → `$OPCUA_CONFIG` →
`/etc/opcua-server/config.json`. Full key reference in
[`docs/config-reference.md`](docs/config-reference.md).

```jsonc
{
  "endpoint": {"port": 4840, "app_uri": "urn:opcua-server:server"},
  "security": {"policies": ["Basic256Sha256"]},
  "auth":     {"anonymous": false, "username_password": [{"user": "admin", "password": "..."}]},
  "pubsub":   {"enabled": true, "transport": "mqtt", "broker_url": "opc.mqtt://mosquitto:1883",
               "topics": [{"name": "Sine", "node_id": "ns=2;s=Sine", "interval_ms": 500}]},
  "simulators": [{"name": "Sine", "type": "sine", "interval_ms": 200, "min": -1, "max": 1, "period_ms": 5000}],
  "nodeset_files": ["/var/lib/opcua-server/nodesets/DemoExtensions.NodeSet2.xml"]
}
```

## Repository layout

| Path           | Role                                                          |
|----------------|---------------------------------------------------------------|
| `server/`      | C source: server, gateway (`src/gw`), healthprobe, tests      |
| `docker/`      | Multi-stage Alpine Dockerfile, entrypoint, cert auto-gen      |
| `compose/`    | Base + profile overlay docker-compose files                   |
| `deploy/`     | Kubernetes manifests (Kustomize) and the Helm chart           |
| `config/`     | Default/secure/pubsub-mqtt JSON configs + JSON Schema         |
| `nodesets/`   | Drop-in directory for user `nodeset2.xml` files               |
| `openspec/`   | Specifications and change proposals (OpenSpec)                |
| `examples/`   | C client examples, bridge configs                             |
| `docs/`       | The documentation (Markdown)                                  |
| `website/`    | Docusaurus site built from `docs/`                            |
| `ci/`         | Test drivers: Docker e2e, pod smoke, Kubernetes checks, kind  |

See [`docs/architecture.md`](docs/architecture.md) for the design
rationale.

## Building locally

```bash
# Native build (requires open62541 v1.4 installed via cmake --install)
cmake -S server -B server/build -G Ninja
cmake --build server/build
./server/build/opcua-server --config config/default.json

# Tests: unit (test_gw_core) and end-to-end against mosquitto (test_e2e)
cd server/build && ctest --output-on-failure

# Image build
docker build -t opcua-server -f docker/Dockerfile .

# Documentation site
cd website && npm ci && npm start
```

Details: [docs/development.md](docs/development.md).

## License

Apache-2.0 for our code. Third-party components (open62541 MPL-2.0, cJSON
MIT, mbedTLS Apache-2.0, Mosquitto EPL/EDL, tini MIT) are inventoried in
[`LICENSE-THIRD-PARTY`](LICENSE-THIRD-PARTY).
