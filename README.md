# opcua-ramp — fast-ramp-up OPC UA server (open62541)

A configurable, single-command OPC UA server built on
[open62541](https://github.com/open62541/open62541). Packaged as a small
multi-stage Alpine Docker image plus a Python CLI launcher.

```bash
# One-shot demo (no Python needed)
docker compose -f compose/docker-compose.yml up -d
# Server now listening on opc.tcp://localhost:4840

# Or with the Python CLI
pip install ./python
opcua-ramp up
opcua-ramp info
```

## What you get

- **Server** — single C binary linking open62541 v1.4.6 (mbedTLS, all major
  `UA_ENABLE_*` flags ON).
- **Configurable at ramp-up** — one JSON file controls endpoint, security
  policies, auth modes, session limits, simulators, PubSub, historizing,
  discovery, custom nodesets, and log level.
- **Demo content out of the box** — `Demo/Sine`, `Demo/Ramp`,
  `Demo/Counter`, `Demo/Random` simulated variables; `Demo/Add(x,y)` and
  `Demo/Echo(s)` methods; periodic events on the Server node.
- **User nodeset loading** — drop a `nodeset2.xml` into `nodesets/`,
  reference it in config, server loads it at startup.
- **Profiles** — `default` (anonymous), `secure` (Basic256Sha256 + user/pass +
  auto-generated cert), `pubsub-mqtt` (Mosquitto sidecar, publishes Sine to
  `opcua/ramp/sine`).
- **Python CLI** — `opcua-ramp init/up/down/logs/info/validate` with full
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

## Quickstart variants

### Just Docker (no Python)

```bash
docker build -t opcua-ramp -f docker/Dockerfile .

# Open demo on 4840
docker run --rm -p 4840:4840 opcua-ramp

# Custom port
docker run --rm -p 14840:4840 -e OPCUA_PORT=4840 opcua-ramp

# Use the secure profile by mounting a different config
docker run --rm -p 4840:4840 \
  -v "$PWD/config/secure.json:/etc/opcua-ramp/config.json:ro" \
  -v opcua-pki:/var/lib/opcua-ramp/pki \
  opcua-ramp

# PubSub + Mosquitto
docker compose -f compose/docker-compose.yml \
               -f compose/compose.pubsub-mqtt.yml up -d
mosquitto_sub -t 'opcua/ramp/#' -v
```

### Python CLI

```bash
pip install ./python

opcua-ramp init --profile default --out my-config.json
opcua-ramp up   --profile secure --users admin:admin123,operator:op2024
opcua-ramp up   --port 14840 --simulator sine,ramp \
                --nodeset nodesets/example/DemoExtensions.NodeSet2.xml
opcua-ramp logs -f
opcua-ramp info
opcua-ramp down

opcua-ramp validate my-config.json
```

`up` flags compose on top of the chosen profile template; the final JSON is
validated against `config/schema/opcua-ramp.schema.json` before the container
starts.

### Talk to it

```bash
pip install asyncua

python examples/asyncua_browse_read.py     # Browse + read Demo
python examples/asyncua_subscribe.py       # 10 sine updates
python examples/asyncua_call_method.py     # Add(2,3), Echo("...")
```

## Configuration

A single JSON file. Resolution order: `--config PATH` → `$OPCUA_CONFIG` →
`/etc/opcua-ramp/config.json`. Full key reference in
[`docs/config-reference.md`](docs/config-reference.md).

```jsonc
{
  "endpoint": {"port": 4840, "app_uri": "urn:opcua-ramp:server"},
  "security": {"policies": ["Basic256Sha256"]},
  "auth":     {"anonymous": false, "username_password": [{"user": "admin", "password": "..."}]},
  "pubsub":   {"enabled": true, "transport": "mqtt", "broker_url": "opc.mqtt://mosquitto:1883",
               "topics": [{"name": "Sine", "node_id": "ns=2;s=Sine", "interval_ms": 500}]},
  "simulators": [{"name": "Sine", "type": "sine", "interval_ms": 200, "min": -1, "max": 1, "period_ms": 5000}],
  "nodeset_files": ["/var/lib/opcua-ramp/nodesets/DemoExtensions.NodeSet2.xml"]
}
```

## REST API (control via HTTP or OPC UA)

An optional FastAPI gateway lets you drive the server over REST while it stays fully
usable over OPC UA — both surfaces share the same address space. It runs as an `asyncua`
client and proxies browse/read/write/call/subscribe.

```bash
pip install -e 'python[api]'
OPCUA_API_OPCUA_URL=opc.tcp://localhost:4840 OPCUA_API_KEYS=devkey \
  uvicorn opcua_server.api.app:app --port 8000      # docs at /docs

# or the whole stack (server + gateway) in one shot:
docker compose -f compose/docker-compose.yml -f compose/compose.api.yml up -d --build

# write a value over REST, then any OPC UA client sees it
curl -X PUT localhost:8000/api/v1/nodes/ns=1;i=2001/value \
     -H 'X-API-Key: devkey' -H 'Content-Type: application/json' -d '{"value": 42.5}'
```

Full endpoint reference and the writable-node details are in [`docs/api.md`](docs/api.md).

## Information models & config-driven methods

Load any OPC UA information model — standard companion specs (DI, IA, Machinery, …) or your
own types — by listing their `NodeSet2.xml` files in `nodeset_files`. The loader parses each
file's `<RequiredModel>` header and **loads them in dependency order**, so you can list them
in any order and the server boots correctly.

```bash
./nodesets/companion/fetch-companion-specs.sh          # DI + IA + Machinery
# config/companion-example.json lists them scrambled; the server reorders them
```

Real OPC UA **methods** can be declared in config (no recompile) from built-in templates
(`add`, `echo`, `write_node`, `set_constant`); they appear in the address space and are
callable over OPC UA and the REST gateway:

```jsonc
"methods": [
  {"name": "SetSetpoint", "type": "write_node", "target": "ns=3;i=2001", "data_type": "Double"}
]
```

See [`docs/models-and-methods.md`](docs/models-and-methods.md).

## Repository layout

| Path           | Role                                                          |
|----------------|---------------------------------------------------------------|
| `server/`      | C source for the server + healthprobe (CMake, vendored cJSON) |
| `docker/`      | Multi-stage Alpine Dockerfile, entrypoint, cert auto-gen      |
| `compose/`    | Base + profile overlay docker-compose files                   |
| `config/`     | Default/secure/pubsub-mqtt JSON configs + JSON Schema         |
| `nodesets/`   | Drop-in directory for user `nodeset2.xml` files               |
| `python/`     | Typer CLI launcher package                                    |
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
./server/build/opcua-ramp-server --config config/default.json

# Image build
docker build -t opcua-ramp -f docker/Dockerfile .
```

## License

Apache-2.0 for our code. Third-party components (open62541 MPL-2.0, cJSON
MIT, mbedTLS Apache-2.0, Mosquitto EPL/EDL, tini MIT) are inventoried in
[`LICENSE-THIRD-PARTY`](LICENSE-THIRD-PARTY).
