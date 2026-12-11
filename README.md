# opcua-server — fast-start OPC UA server (open62541)

A configurable, single-command OPC UA server built on
[open62541](https://github.com/open62541/open62541). Packaged as a small
multi-stage Alpine Docker image plus a Python CLI launcher, with an optional
**hub** that manages the server's address space over a REST API and connects
it to MQTT brokers, HTTP APIs and other OPC UA servers.

```bash
# One-shot demo (no Python needed)
docker compose -f compose/docker-compose.yml up -d
# Server now listening on opc.tcp://localhost:4840

# Or with the Python CLI
pip install ./python
opcua-server up
opcua-server info

# Server + hub (REST API on http://localhost:8080/api/v1)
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
- **Hub (REST API + connectors)** — create tags (OPC UA variables under
  `Objects/Hub`), connectors (`opcua`, `mqtt`, `rest`, or your own) and routes
  between them over HTTP. Values written by OPC UA clients flow back out. See
  [`docs/rest-api.md`](docs/rest-api.md) and [`docs/connectors.md`](docs/connectors.md).
- **Python CLI** — `opcua-server init/up/down/logs/info/validate` with full
  flag overrides; validates against a JSON Schema before launch.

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
| REST management API (hub)     | yes      | `hub` section, `compose.hub.yml`          |
| Connectors: OPC UA, MQTT, REST| yes      | `POST /api/v1/connectors`                 |
| Routes with transforms        | yes      | `POST /api/v1/routes`                     |
| Connector: Sparkplug B (host/edge) | yes | `POST /api/v1/connectors` (`kind: sparkplug`) |
| Bridge: OPC UA → MQTT         | yes      | `POST /api/v1/bridges` (`opcua-to-mqtt`)  |
| Bridge: MQTT → OPC UA         | yes      | `POST /api/v1/bridges` (`mqtt-to-opcua`)  |
| Bridge: Sparkplug B → OPC UA  | yes      | `POST /api/v1/bridges` (`sparkplug-to-opcua`) |
| Bridge: OPC UA → Sparkplug B  | yes      | `POST /api/v1/bridges` (`opcua-to-sparkplug`) |
| Methods and events over bridges | yes    | bridge `options.methods` / `options.events` / `options.commands` |
| Methods implemented by the hub | yes     | `hub.method_timeout_ms`                   |

## Quickstart variants

### Just Docker (no Python)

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

### Python CLI

```bash
pip install ./python

opcua-server init --profile default --out my-config.json
opcua-server up   --profile secure --users admin:admin123,operator:op2024
opcua-server up   --port 14840 --simulator sine,ramp \
                --nodeset nodesets/example/DemoExtensions.NodeSet2.xml
opcua-server logs -f
opcua-server info
opcua-server down

opcua-server validate my-config.json

# Server + hub; prints a generated admin token unless --hub-token is given
opcua-server up --profile secure --hub --hub-port 8080
opcua-server down --hub
```

`up` flags compose on top of the chosen profile template; the final JSON is
validated against `config/schema/opcua-server.schema.json` before the container
starts.

### Use the hub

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
`/api/v1/docs` on a running hub.

### Talk to it

```bash
pip install asyncua

python examples/asyncua_browse_read.py     # Browse + read Demo
python examples/asyncua_subscribe.py       # 10 sine updates
python examples/asyncua_call_method.py     # Add(2,3), Echo("...")
```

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
| `server/`      | C source for the server + healthprobe (CMake, vendored cJSON) |
| `docker/`      | Multi-stage Alpine Dockerfile, entrypoint, cert auto-gen      |
| `compose/`    | Base + profile overlay docker-compose files                   |
| `config/`     | Default/secure/pubsub-mqtt JSON configs + JSON Schema         |
| `nodesets/`   | Drop-in directory for user `nodeset2.xml` files               |
| `python/`     | Typer CLI launcher package                                    |
| `hub/`        | The hub: REST API, tag registry, connectors, routing (Python) |
| `openspec/`   | Specifications and change proposals (OpenSpec)                |
| `examples/`   | `asyncua` client scripts                                      |
| `docs/`       | Architecture, config reference, security, PubSub              |
| `ci/`         | End-to-end test driver                                        |

See [`docs/architecture.md`](docs/architecture.md) for the design
rationale, including why "Python" here means a launcher rather than
in-process bindings.

## Building locally

```bash
# Native build (requires open62541 v1.4 installed via cmake --install)
cmake -S server -B server/build -G Ninja
cmake --build server/build
./server/build/opcua-server --config config/default.json

# Image build
docker build -t opcua-server -f docker/Dockerfile .
```

## License

Apache-2.0 for our code. Third-party components (open62541 MPL-2.0, cJSON
MIT, mbedTLS Apache-2.0, Mosquitto EPL/EDL, tini MIT) are inventoried in
[`LICENSE-THIRD-PARTY`](LICENSE-THIRD-PARTY).
