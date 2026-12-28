<div align="center">

# opcua-server

**An open-source OPC UA server that starts with one command, with a built-in gateway to MQTT,
Sparkplug B, Modbus, Siemens S7, Beckhoff ADS, Omron FINS, Mitsubishi MELSEC, Keyence KV, Panasonic FP,
Saia PCD, Unitronics, Allen-Bradley EtherNet/IP (CIP) and PCCC (SLC 500, MicroLogix), BACnet/IP, WebSocket, REST and other
OPC UA servers, in both directions.**

[![build](https://github.com/jakobgabriel/opcua-server/actions/workflows/build.yml/badge.svg)](https://github.com/jakobgabriel/opcua-server/actions/workflows/build.yml)
[![e2e](https://github.com/jakobgabriel/opcua-server/actions/workflows/e2e.yml/badge.svg)](https://github.com/jakobgabriel/opcua-server/actions/workflows/e2e.yml)
[![docs](https://github.com/jakobgabriel/opcua-server/actions/workflows/docs.yml/badge.svg)](https://jakobgabriel.github.io/opcua-server/)
[![license](https://img.shields.io/badge/license-Apache--2.0-blue)](LICENSE)
[![image](https://img.shields.io/badge/image-ghcr.io%2Fjakobgabriel%2Fopcua--server-2496ED?logo=docker&logoColor=white)](https://github.com/jakobgabriel/opcua-server/pkgs/container/opcua-server)
[![open62541](https://img.shields.io/badge/built%20on-open62541%201.4-0a7bbb)](https://github.com/open62541/open62541)
[![PRs welcome](https://img.shields.io/badge/PRs-welcome-brightgreen)](CONTRIBUTING.md)

[**Documentation**](https://jakobgabriel.github.io/opcua-server/) ·
[Quick start](#quick-start) ·
[OPC UA Studio](#opc-ua-studio) ·
[Features](#features) ·
[Deployment](#deployment) ·
[Contributing](#contributing)

![OPC UA Studio operating opcua-server](docs/media/studio-demo.gif)

<sub>OPC UA Studio operating opcua-server: browse and call over OPC UA, load a NodeSet2 model at
runtime, bind its method and call it. ▶ <a href="docs/media/studio-demo.mp4">MP4 version</a></sub>

</div>

---

## Why opcua-server?

Most OPC UA servers are either SDK samples that need C code for every change, or large
commercial products. opcua-server sits in between:

- **One binary, one JSON document.** Endpoints, security, users, limits, simulators, nodesets,
  PubSub and the gateway are configuration, not code. A JSON Schema validates it before the
  server starts.
- **Changes at runtime.** Tags, connectors, routes, bridges, NodeSet2 information models and the
  implementations of their methods are created and changed over a REST and WebSocket API, with
  no rebuild and no restart.
- **A gateway in the same process.** Connect OPC UA to MQTT, Sparkplug B, Modbus TCP/RTU, Siemens S7,
  Beckhoff ADS, Omron FINS, Mitsubishi MELSEC, Keyence KV, Panasonic FP, Saia PCD, Unitronics, Allen-Bradley Logix
  (EtherNet/IP), SLC 500 and MicroLogix (PCCC), BACnet/IP, WebSocket, HTTP and other OPC UA servers,
  both ways, with write-back, methods, events and quality.
- **Ready for production.** A small non-root Alpine image with Docker Compose files, Kubernetes
  manifests and a Helm chart. Security policies up to Aes256_Sha256_RsaPss, X.509 and username
  logins, and secrets from environment variables.
- **A UI for everything.** [OPC UA Studio](#opc-ua-studio) operates every part of the server
  from the browser.
- **Tested end to end.** Hundreds of checks run against a real MQTT broker; CI runs the image the
  way the Kubernetes pod runs it and deploys the chart to a kind cluster.

## Quick start

**1. Run the demo server.** Anonymous, with simulated values, methods and events:

```bash
docker run --rm -p 4840:4840 ghcr.io/jakobgabriel/opcua-server:main
```

Connect any OPC UA client (UaExpert, OPC UA Studio, open62541, …) to
`opc.tcp://localhost:4840` and browse `Objects/Demo`.

**2. Turn on the gateway.** REST and WebSocket API on port 8080:

```bash
git clone https://github.com/jakobgabriel/opcua-server && cd opcua-server
HUB_ADMIN_TOKEN=change-me docker compose \
  -f compose/docker-compose.yml -f compose/compose.hub.yml up -d
curl -s localhost:8080/readyz
```

The interactive API reference is at <http://localhost:8080/api/v1/docs>.

**3. Connect something.** A tag, an MQTT broker and a route from a topic into the tag:

```bash
export HUB=http://localhost:8080 AUTH="Authorization: Bearer change-me" J='Content-Type: application/json'
curl -s -X POST $HUB/api/v1/tags -H "$AUTH" -H "$J" \
  -d '{"name": "Line1/Speed", "datatype": "double", "unit": "m/min"}'
curl -s -X POST $HUB/api/v1/connectors -H "$AUTH" -H "$J" \
  -d '{"id": "broker1", "kind": "mqtt", "config": {"broker_url": "mqtt://mosquitto:1883"}}'
curl -s -X POST $HUB/api/v1/routes -H "$AUTH" -H "$J" \
  -d '{"id": "speed-in", "source": "broker1:plant/line1/speed", "target": "tag:Line1/Speed"}'
```

`Objects/Hub/Line1/Speed` now follows the MQTT topic. Or mirror the whole server to MQTT, with
write-back on `<topic>/set`:

```bash
curl -s -X POST $HUB/api/v1/bridges -H "$AUTH" -H "$J" -d @examples/bridges/opcua-to-mqtt.json
```

The [Getting started](https://jakobgabriel.github.io/opcua-server/docs/) guide walks through it
step by step.

**4. Or run a whole line.** The [laptop lab](docs/deployment/laptop-lab.md) is an extrusion line:
a Beckhoff head PLC (ADS) controls eight machine PLCs over S7comm, S7CommPlus, FINS, Modbus and
EtherNet/IP. opcua-server couples them all through an OPC UA UNS. Node-RED simulates the machines
and is the control room (Leitstand) with a line dashboard: `cd lab && docker compose up -d --build`,
then open <http://localhost:1881/dashboard>.

## OPC UA Studio

[OPC UA Studio](https://github.com/jakobgabriel/opcua-studio) is the graphical client for
opcua-server: a web app (one container, the whole team uses it in the browser) and a desktop app
for Windows, macOS and Linux.

| OPC UA view | Hub view |
|---|---|
| ![OPC UA view](docs/media/studio-opcua.png) | ![Hub view](docs/media/studio-hub-overview.png) |
| Discover endpoints, connect with any security policy, browse, read, write (arrays included), monitor, call methods, read history, subscribe to events and alarms. Works with any OPC UA server. | Tags, connectors of every protocol with a protocol console, routes, bridges, nodesets, method bindings, live values over WebSocket and a raw request console: everything the API can do. |

The [Studio guide](docs/studio.md) describes every view, the configuration and how to run it
safely for a team.

## Features

<table>
<tr><td width="50%" valign="top">

**OPC UA server**

- Security policies from None to Aes256_Sha256_RsaPss, modes Sign and SignAndEncrypt, a
  certificate generated on first start
- Anonymous, username/password and X.509 logins; client trust lists; passwords from
  environment variables
- Every session, subscription and operation limit configurable
- Simulators (sine, ramp, counter, random, …), demo methods and events
- NodeSet2 information models at startup or uploaded at runtime
- Subscriptions, methods, events and alarms, historizing, PubSub (UDP, MQTT, Ethernet),
  LDS and mDNS discovery, diagnostics

</td><td width="50%" valign="top">

**Gateway**

- **Tags**: OPC UA variables created over the API, persisted with their values
- **Connectors**: `opcua`, `mqtt`, `sparkplug`, `modbus`, `s7`, `s7plus`, `websocket`, `rest`, each on its own
  thread with reconnect, backoff and an offline write queue
- **Routes**: any address to any tag and back, with transforms
- **Bridges**: whole trees between OPC UA and MQTT, Sparkplug B, WebSocket, Modbus, Siemens S7, Beckhoff ADS, Omron FINS, Mitsubishi MELSEC, Keyence KV, Panasonic FP, Saia PCD, Unitronics, Allen-Bradley EtherNet/IP and PCCC, and BACnet/IP, with
  write-back, methods, events, quality and metadata
- **Method bindings**: implement nodeset methods with a connector call, a write, or tags
- **APIs**: REST with OpenAPI, WebSocket, Server-Sent Events, health checks; bearer tokens with
  `viewer`, `operator` and `admin` roles

</td></tr>
</table>

### Protocols

| Protocol | Into OPC UA | Out of OPC UA |
|---|---|---|
| OPC UA (other servers) | `opcua` connector + routes | `opcua` connector + routes; any bridge can use a remote server as its source |
| MQTT 3.1.1 / 5 | `mqtt-to-opcua` bridge, routes | `opcua-to-mqtt` bridge, routes, OPC UA PubSub over MQTT |
| Sparkplug B 3.0 | `sparkplug-to-opcua` (primary host) | `opcua-to-sparkplug` (edge node) |
| Modbus TCP / RTU | `modbus-to-opcua` bridge (batched polling), routes | writes to coils and holding registers |
| Siemens S7 (S7comm, S7CommPlus) | `s7-to-opcua` / `s7plus-to-opcua` bridges (absolute or symbolic, batched), routes | writes to data blocks, M and Q, or symbols |
| Beckhoff ADS (TwinCAT 2/3) | `ads-to-opcua` bridge (device notifications), routes | writes to symbols |
| Omron FINS (CS/CJ/CP, NJ/NX) | `fins-to-opcua` bridge (batched polling), routes | writes to memory area words and bits |
| Mitsubishi MELSEC (iQ-R, iQ-F, Q, L; MC protocol) | `melsec-to-opcua` bridge (batched polling), routes | writes to word and bit devices |
| Keyence KV (Host Link) | `keyence-to-opcua` bridge (batched polling), routes | writes to words, relays and timer values |
| Panasonic FP (MEWTOCOL-COM) | `panasonic-to-opcua` bridge (batched polling), routes | writes to registers, relays and timer values |
| Saia PCD (Ether-S-Bus) | `saia-to-opcua` bridge (batched polling), routes | writes to registers, flags, outputs, timers and counters |
| Unitronics Vision, Samba (PCOM/TCP) | `unitronics-to-opcua` bridge (batched polling), routes | writes to bits, integers, longs, double words, floats and outputs |
| Allen-Bradley SLC 500 / MicroLogix (PCCC over EtherNet/IP) | `pccc-to-opcua` bridge (batched polling), routes | writes to data file elements, members and bits |
| BACnet/IP (building automation, also via routers) | `bacnet-to-opcua` bridge (ReadPropertyMultiple), routes | writes at a priority, relinquish |
| Allen-Bradley EtherNet/IP (ControlLogix, CompactLogix, Micro800) | `cip-to-opcua` bridge (Multiple Service Packets, UDTs), routes | writes to tags, members, elements and bits |
| WebSocket | `websocket-to-opcua`, routes, `/api/v1/ws` | `opcua-to-websocket`, routes, `/api/v1/ws` subscriptions |
| HTTP / REST | REST API, `rest` connector (polling, webhooks) | REST API reads and history, SSE, `rest` connector (push) |

What crosses each direction is described in [Protocols](docs/protocols.md); the full list is on
the [Features](https://jakobgabriel.github.io/opcua-server/docs/features) page.

### Architecture

![opcua-server in layers: PLCs, edge containers, MQTT broker or OPC UA server, this server, consumers to the north](docs/architecture.png)

The server and the gateway run in one process. Each connector has its own I/O thread; gateway
values are written into the address space in batches on the server thread. Details in
[Architecture](docs/architecture.md).

## Deployment

| Target | Start with | Guide |
|---|---|---|
| Docker | `docker run -p 4840:4840 ghcr.io/jakobgabriel/opcua-server:main` | [Docker](docs/deployment/docker.md) |
| Docker Compose | `docker compose -f compose/docker-compose.yml up -d`, plus `compose.hub.yml`, `compose.secure.yml`, `compose.pubsub-mqtt.yml` | [Compose](docs/deployment/docker-compose.md) |
| Laptop lab | `cd lab && docker compose up -d --build`: an extrusion line with a head PLC, eight machine PLCs in six protocols, a UNS and a Node-RED Leitstand | [Laptop lab](docs/deployment/laptop-lab.md) |
| Kubernetes | `kubectl apply -n opcua -k deploy/kubernetes/overlays/demo` (or `gateway`, `secure`) | [Kubernetes](docs/deployment/kubernetes.md) |
| Helm | `helm install opcua deploy/helm/opcua-server -n opcua --create-namespace` | [Helm](docs/deployment/helm.md) |

The image runs as uid 10001 with a read-only root filesystem. Images are published to
`ghcr.io/jakobgabriel/opcua-server`: `main` on every push to `main`, `X.Y.Z` for release tags
(amd64 and arm64). The Helm chart is published to `oci://ghcr.io/jakobgabriel/charts/opcua-server`
on release tags. Read the [production checklist](docs/deployment/production.md) before going live.

## Configuration

One JSON document, built from layers. Later layers win:

1. config files (`--config`, `$OPCUA_CONFIG`, `/etc/opcua-server/config.json`);
2. every `*.json` in `--config-dir` / `$OPCUA_CONFIG_DIR`;
3. `OPCUA__<path>` environment variables, e.g. `OPCUA__limits__max_sessions=500`;
4. `--set <path>=<value>` arguments.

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

`--print-config` shows the result with secrets masked; `--validate` checks it without starting.
Ready-made profiles are in [`config/`](config). Every key is described in the
[configuration reference](docs/config-reference.md).

## Documentation

| | |
|---|---|
| [Getting started](docs/getting-started.md) | From `docker run` to a connected MQTT broker |
| [OPC UA Studio](docs/studio.md) | The web and desktop client, view by view |
| [Nodesets and method bindings](docs/nodesets.md) | Information models and their methods, at runtime |
| [Bridges](docs/bridges.md), [Connectors](docs/connectors.md), [Sparkplug B](docs/sparkplug.md) | The gateway |
| [REST API](docs/rest-api.md) | Endpoints, roles, errors, the WebSocket protocol |
| [Configuration](docs/configuration.md), [Security](docs/security.md) | Layers, every key, certificates, users and tokens |
| [Deployment](docs/deployment/docker.md) | Docker, Compose, Kubernetes, Helm, production |
| [Development](docs/development.md) | Building, tests, CI, the docs site |

All of it is published at **<https://jakobgabriel.github.io/opcua-server/>**.

## Building from source

Dependencies: a C11 compiler, CMake ≥ 3.16 and open62541 1.4, plus libcurl,
libwebsockets, mbedTLS and libxml2 (libmodbus and libmosquitto only for the tests). The full recipe is in
[Development](docs/development.md#build).

```bash
cmake -S server -B server/build -G Ninja -DCMAKE_PREFIX_PATH=/opt/open62541
cmake --build server/build
./server/build/opcua-server --config config/default.json

(cd server/build && ctest --output-on-failure)        # unit + end-to-end tests
docker build -t opcua-server -f docker/Dockerfile .   # the image
```

## Roadmap

[Industrial protocols](docs/industrial-protocols.md) compares the shop-floor protocols worth
adding next: library, licence, maintenance, effort and fit.

- [x] Modbus TCP/RTU ([`modbus` connector](docs/connectors.md#modbus), `modbus-to-opcua` bridge)
- [x] Siemens S7 ([`s7` and `s7plus` connectors](docs/siemens-s7.md), S7CommPlus with TLS, bridges)
- [x] Beckhoff ADS ([`ads` connector](docs/beckhoff-ads.md), device notifications, `ads-to-opcua` bridge)
- [x] Omron FINS ([`fins` connector](docs/omron-fins.md), FINS/TCP and FINS/UDP, `fins-to-opcua` bridge)
- [x] Saia PCD ([`saia` connector](docs/saia-pcd.md), Ether-S-Bus over UDP, `saia-to-opcua` bridge)
- [x] Unitronics ([`unitronics` connector](docs/unitronics.md), PCOM/TCP, `unitronics-to-opcua` bridge)
- [x] Panasonic FP ([`panasonic` connector](docs/panasonic-fp.md), MEWTOCOL-COM over TCP and UDP, `panasonic-to-opcua` bridge)
- [x] Keyence KV ([`keyence` connector](docs/keyence-kv.md), Host Link over TCP and UDP, `keyence-to-opcua` bridge)
- [x] Mitsubishi MELSEC ([`melsec` connector](docs/mitsubishi-melsec.md), MC protocol 3E/4E over TCP and UDP, `melsec-to-opcua` bridge)
- [x] Allen-Bradley SLC 500 / MicroLogix ([`pccc` connector](docs/allen-bradley-pccc.md), PCCC over EtherNet/IP, connected or unconnected, `pccc-to-opcua` bridge)
- [x] BACnet/IP ([`bacnet` connector](docs/bacnet.md), ReadPropertyMultiple, priority writes, routed devices, `bacnet-to-opcua` bridge)
- [x] NodeSet2 models and method bindings at runtime
- [ ] Files (CSV, JSON, XML) and old injection moulding machines with EUROMAP 63 ([investigation](docs/files-and-euromap.md))
- [ ] Industrial robots without an OPC UA server, KUKA first ([investigation](docs/robots.md))
- [ ] AGV and AMR fleets with VDA 5050 ([investigation](docs/mobile-robots.md))
- [ ] Companion specifications out of the box: EUROMAP 77, 83, 84 / OPC 400xx
- [x] Allen-Bradley EtherNet/IP ([`cip` connector](docs/allen-bradley-cip.md), Logix tags and UDTs, browse, `cip-to-opcua` bridge)

Ideas and requests are welcome as [issues](https://github.com/jakobgabriel/opcua-server/issues).

## Contributing

Contributions of every size are welcome: bug reports, documentation, connectors, tests.

- [CONTRIBUTING.md](CONTRIBUTING.md) covers the development setup, the tests and how changes
  are proposed.
- Bugs and feature requests go through the
  [issue templates](https://github.com/jakobgabriel/opcua-server/issues/new/choose).
- Security problems are reported privately, as described in [SECURITY.md](SECURITY.md).
- Everyone taking part follows the [Code of Conduct](CODE_OF_CONDUCT.md).

Notable changes are listed in the [changelog](CHANGELOG.md).

## License

opcua-server is licensed under the [Apache License 2.0](LICENSE).

It builds on [open62541](https://github.com/open62541/open62541) (MPL-2.0), cJSON (MIT), mbedTLS
(Apache-2.0), Mosquitto (EPL/EDL), libcurl (curl) and
tini (MIT); see [LICENSE-THIRD-PARTY](LICENSE-THIRD-PARTY). OPC UA is a trademark of the
OPC Foundation; this project is not affiliated with or certified by the OPC Foundation.
