# opcua-server

[![build](https://github.com/jakobgabriel/opcua-server/actions/workflows/build.yml/badge.svg)](https://github.com/jakobgabriel/opcua-server/actions/workflows/build.yml)
[![e2e](https://github.com/jakobgabriel/opcua-server/actions/workflows/e2e.yml/badge.svg)](https://github.com/jakobgabriel/opcua-server/actions/workflows/e2e.yml)
[![docs](https://github.com/jakobgabriel/opcua-server/actions/workflows/docs.yml/badge.svg)](https://jakobgabriel.github.io/opcua-server/)
[![license](https://img.shields.io/badge/license-Apache--2.0-blue)](LICENSE)

**An OPC UA server that starts with one command, plus a gateway that connects it to
MQTT, Sparkplug B, WebSocket, HTTP and other OPC UA servers in both directions.**

It is a single C binary built on [open62541](https://github.com/open62541/open62541) 1.4.
One JSON document configures it, layered from files, a directory, environment variables and
command-line overrides, and it ships as a small Alpine image with Docker Compose files,
Kubernetes manifests and a Helm chart.

📖 **Documentation: <https://jakobgabriel.github.io/opcua-server/>**

![Architecture](docs/architecture.png)

---

## Contents

- [Quickstart](#quickstart)
- [What it does](#what-it-does)
- [Protocols](#protocols)
- [Using the gateway](#using-the-gateway)
- [Deployment](#deployment)
- [Configuration](#configuration)
- [Building and testing](#building-and-testing)
- [Repository layout](#repository-layout)
- [Roadmap](#roadmap)
- [License](#license)

## Quickstart

```bash
# The demo server: opc.tcp://localhost:4840, anonymous, simulated values
docker run --rm -p 4840:4840 ghcr.io/jakobgabriel/opcua-server:main
```

Connect any OPC UA client to `opc.tcp://localhost:4840`, for example UaExpert or open62541.
Then browse `Objects/Demo`.

To add the gateway, with its REST and WebSocket API on port 8080:

```bash
git clone https://github.com/jakobgabriel/opcua-server && cd opcua-server
HUB_ADMIN_TOKEN=change-me docker compose \
  -f compose/docker-compose.yml -f compose/compose.hub.yml up -d
curl -s localhost:8080/readyz
```

The API reference is served at <http://localhost:8080/api/v1/docs>. For a full walkthrough, see
[Getting started](https://jakobgabriel.github.io/opcua-server/docs/).

## What it does

### The OPC UA server

- **Configurable down to the last limit.** One JSON document sets listen addresses, security
  policies and modes, trust lists, users, every session/subscription/operation limit, build
  info, simulators (folders, datatypes, waveforms), PubSub, historizing, discovery, nodesets and
  logging (text or JSON). Build it from layers: a base file, a `conf.d/` directory,
  `OPCUA__endpoint__port=4841` variables and `--set log.level=debug`. A JSON Schema validates
  the result; `--print-config` shows it with secrets masked.
- **Secure when you need it.** It supports Basic256Sha256 and Aes128/Aes256 policies,
  anonymous, username/password and X.509 logins, client certificate trust lists, encrypted-only
  endpoints, and generates its certificate automatically. Passwords can come from environment variables (`password_env`), so they can
  live in a Kubernetes Secret. If a referenced variable is missing, the server refuses to
  start.
- **Demo content included.** It has `Sine`, `Ramp`, `Counter` and `Random` variables, the
  `Add(x, y)` and `Echo(s)` methods, periodic events, and configurable simulators.
- **Your own information models.** List `nodeset2.xml` files in `nodeset_files` and the server
  loads them at start-up, or upload them at runtime with `POST /api/v1/nodesets` (kept across
  restarts). This works for companion specifications as well as your own models. Their methods
  get an implementation through method bindings (a connector call, an MQTT/WebSocket/REST write,
  or tags), also at runtime. See [docs/nodesets.md](docs/nodesets.md).
- **The full open62541 feature set.** That covers subscriptions, methods, events, historizing,
  PubSub over UDP, MQTT and Ethernet, LDS and mDNS discovery, and diagnostics.

### The gateway (in the same process)

- **Tags** are OPC UA variables under `Objects/Hub`. You create them over REST or WebSocket,
  they are persisted, and they keep their values across restarts.
- **Connectors** are `opcua`, `mqtt`, `sparkplug`, `websocket` and `rest`. Each one runs on
  its own I/O thread with reconnect and backoff, an offline write queue, statistics and secret
  masking.
- **Routes** move values from any source to any target, with transforms in between.
- **Bridges** mirror whole trees between OPC UA and another protocol. They carry write-back,
  methods, events, quality and metadata, in seven directions:

  | Bridge | Direction |
  |---|---|
  | `opcua-to-mqtt` / `mqtt-to-opcua` | OPC UA ⇄ MQTT 3.1.1/5 topic trees |
  | `opcua-to-sparkplug` / `sparkplug-to-opcua` | OPC UA ⇄ Sparkplug B 3.0 (edge node / primary host) |
  | `opcua-to-websocket` / `websocket-to-opcua` | OPC UA ⇄ WebSocket channels |
  | `modbus-to-opcua` | Modbus TCP/RTU registers and coils → OPC UA variables (writable points write back) |

- **APIs** cover REST (`/api/v1`, with OpenAPI), WebSocket (`/api/v1/ws`), server-sent events
  (`/api/v1/stream`), and health checks (`/healthz`, `/readyz`). Access uses bearer tokens
  with `admin`, `operator` and `viewer` roles.

A full list is on the [Features](https://jakobgabriel.github.io/opcua-server/docs/features)
page.

## Protocols

| Protocol | Into OPC UA | Out of OPC UA |
|---|---|---|
| OPC UA (other servers) | `opcua` connector + routes | `opcua` connector + routes; any bridge can use a remote server as its source |
| MQTT 3.1.1 / 5 | `mqtt-to-opcua` bridge, routes | `opcua-to-mqtt` bridge, routes, OPC UA PubSub over MQTT |
| Sparkplug B 3.0 | `sparkplug-to-opcua` (host role) | `opcua-to-sparkplug` (edge role) |
| WebSocket | `websocket-to-opcua`, routes, `/api/v1/ws` writes | `opcua-to-websocket`, routes, `/api/v1/ws` subscriptions |
| Modbus TCP / RTU | `modbus-to-opcua` bridge (batched polling), `modbus` connector + routes | writes to coils and holding registers (bridge write-back, routes) |
| HTTP / REST | REST API writes, `rest` connector (polling, webhooks) | REST API reads and history, SSE, `rest` connector (push) |

Details of what crosses each direction are in [docs/protocols.md](docs/protocols.md). Which
industrial protocols come next is covered in the [Roadmap](#roadmap).

## Using the gateway

```bash
export HUB=http://localhost:8080 AUTH="Authorization: Bearer $HUB_ADMIN_TOKEN"
J='Content-Type: application/json'

# A tag: the OPC UA variable Objects/Hub/Line1/Speed
curl -s -X POST $HUB/api/v1/tags -H "$AUTH" -H "$J" \
  -d '{"name": "Line1/Speed", "datatype": "double", "unit": "m/min"}'

# An MQTT broker, and a route from a topic into the tag
curl -s -X POST $HUB/api/v1/connectors -H "$AUTH" -H "$J" \
  -d '{"id": "broker1", "kind": "mqtt", "config": {"broker_url": "mqtt://mosquitto:1883"}}'
curl -s -X POST $HUB/api/v1/routes -H "$AUTH" -H "$J" \
  -d '{"id": "speed-in", "source": "broker1:plant/line1/speed", "target": "tag:Line1/Speed"}'

# Or mirror the whole server to MQTT, with write-back on <topic>/set
curl -s -X POST $HUB/api/v1/bridges -H "$AUTH" -H "$J" -d @examples/bridges/opcua-to-mqtt.json
```

For more, see [REST API](docs/rest-api.md), [connectors](docs/connectors.md),
[bridges](docs/bridges.md), [methods and events](docs/methods.md) and
[Sparkplug B](docs/sparkplug.md). Ready-made bridge definitions are in
[examples/bridges](examples/bridges).

## Deployment

| Target | Start with | Guide |
|---|---|---|
| Docker | `docker run -p 4840:4840 ghcr.io/jakobgabriel/opcua-server:main` | [Docker](docs/deployment/docker.md) |
| Docker Compose | `docker compose -f compose/docker-compose.yml up -d`, plus the overlays `compose.hub.yml`, `compose.secure.yml` and `compose.pubsub-mqtt.yml` | [Compose](docs/deployment/docker-compose.md) |
| Kubernetes | `kubectl apply -n opcua -k deploy/kubernetes/overlays/demo` (or the `gateway` and `secure` overlays) | [Kubernetes](docs/deployment/kubernetes.md) |
| Helm | `helm install opcua deploy/helm/opcua-server -n opcua --create-namespace` | [Helm](docs/deployment/helm.md) |

The image runs as a non-root user (uid 10001) with a read-only root filesystem. On Kubernetes
it runs as a single-replica StatefulSet, and a persistent volume holds the PKI and the gateway
state. Images go to `ghcr.io/jakobgabriel/opcua-server`: `main` on every push to main, and
`X.Y.Z` for release tags (amd64 and arm64). The chart goes to
`oci://ghcr.io/jakobgabriel/charts/opcua-server` on release tags. Read the
[production checklist](docs/deployment/production.md) before going live.

## Configuration

The server reads one JSON document, built from layers (later ones win):

1. config files: each `--config PATH`, else `$OPCUA_CONFIG`, else `/etc/opcua-server/config.json`;
2. every `*.json` in `--config-dir DIR` / `$OPCUA_CONFIG_DIR`, in file-name order;
3. `OPCUA__<path>` environment variables, e.g. `OPCUA__limits__max_sessions=500`;
4. `--set <path>=<value>` arguments, e.g. `--set simulators.Sine.period_ms=2000`.

Objects merge key by key, lists of named items merge by name (`"$delete": true` removes one), and
strings may use `${VAR}` / `${VAR:-default}`. `--print-config` prints the result with secrets
masked; `--validate` checks it without starting. Helm (`configOverrides`, `configEnv`, `args`),
Kustomize (the `config-overrides` component) and Compose (`compose.overrides.yml`) expose the
same layers. See [Configuration](docs/configuration.md).

```jsonc
{
  "endpoint":   {"port": 4840, "app_uri": "urn:opcua-server:server"},
  "security":   {"policies": ["Basic256Sha256"]},
  "auth":       {"anonymous": false,
                 "username_password": [{"user": "operator", "password_env": "OPCUA_OPERATOR_PASSWORD"}]},
  "simulators": [{"name": "Sine", "type": "sine", "interval_ms": 200, "min": -1, "max": 1, "period_ms": 5000}],
  "nodeset_files": ["/var/lib/opcua-server/nodesets/MyModel.NodeSet2.xml"],
  "hub":        {"listen": "0.0.0.0:8080",
                 "auth": {"tokens": [{"name": "admin", "role": "admin", "token_env": "HUB_ADMIN_TOKEN"}]}}
}
```

Ready-made profiles are in [config/](config): `default.json`, `secure.json`,
`pubsub-mqtt.json` and `hub.json`. Every key is described in the
[configuration reference](docs/config-reference.md), and [security](docs/security.md) covers
certificates, users and tokens.

## Building and testing

You need CMake, a C compiler and open62541 1.4 installed with `cmake --install`. The gateway
also needs libcurl and libmosquitto.

```bash
cmake -S server -B server/build -G Ninja && cmake --build server/build
./server/build/opcua-server --config config/default.json

# Unit tests (test_gw_core) and end-to-end tests against Mosquitto (test_e2e)
(cd server/build && ctest --output-on-failure)

# Container image, and the checks CI runs on it
docker build -t opcua-server -f docker/Dockerfile .
ci/e2e.sh && ci/pod-smoke.sh && ci/k8s-check.sh

# Documentation site (http://localhost:3000/opcua-server/)
cd website && npm ci && npm start
```

The C client examples in [examples/client](examples/client) are built along with the server,
as `example_browse_read`, `example_subscribe`, `example_call_method` and
`example_secure_userpass`. For everything else, see [development](docs/development.md).

## Repository layout

| Path | Contents |
|---|---|
| [`server/`](server) | C sources: the server, the gateway (`src/gw`), the health probe and the tests |
| [`config/`](config) | Config profiles and the JSON Schema |
| [`docker/`](docker), [`compose/`](compose) | Dockerfile, entrypoint and Compose files |
| [`deploy/`](deploy) | Kubernetes manifests (Kustomize) and the Helm chart |
| [`examples/`](examples) | C client examples and bridge definitions |
| [`nodesets/`](nodesets) | A drop-in directory for `nodeset2.xml` files |
| [`docs/`](docs), [`website/`](website) | The documentation (Markdown) and the Docusaurus site |
| [`openspec/`](openspec) | Specifications and change proposals |
| [`ci/`](ci), [`.github/workflows/`](.github/workflows) | Test drivers and CI |

The design is described in [architecture](docs/architecture.md).

## Roadmap

[Industrial protocols](docs/industrial-protocols.md) evaluates which shop-floor protocols to
integrate next. For each candidate it covers the C library, licence, maintenance status, effort,
and how the protocol fits the connector interface. The recommended order is:

1. ~~Modbus TCP/RTU~~: done, the [`modbus` connector](docs/connectors.md#modbus).
2. Companion-specification nodesets: EUROMAP 77, 83 and 84 / OPC 400xx.
3. EtherNet/IP (CIP).
4. Siemens S7.

## License

Apache-2.0. Third-party components are listed in
[LICENSE-THIRD-PARTY](LICENSE-THIRD-PARTY): open62541 (MPL-2.0), cJSON (MIT), mbedTLS
(Apache-2.0), Mosquitto (EPL/EDL), libcurl (curl), libmodbus (LGPL-2.1+, linked dynamically)
and tini (MIT).
