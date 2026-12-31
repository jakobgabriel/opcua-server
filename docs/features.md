---
sidebar_position: 2
---

# Features

Everything below is in the one `opcua-server` binary. Each item links to the page that describes
it in detail.

## OPC UA server

| Feature | Notes | Configuration |
|---|---|---|
| Browse, read, write, subscriptions, monitored items | open62541 v1.4.6, full namespace 0 | always on |
| Methods | `Demo/Add(a, b)`, `Demo/Echo(message)`; gateway methods, see [Methods](methods.md) | `demo.methods` |
| Scripts | the method `Scripting/ExecuteScript` runs JavaScript on the server, with the rights of its caller and limits for time and memory | `scripts`, see [Scripts](scripting.md) |
| Events and alarms | periodic demo events on the Server object | `demo.events` |
| Historizing | in memory, per variable | `historizing` |
| Security policies | `None`, `Basic128Rsa15`, `Basic256`, `Basic256Sha256`, `Aes128_Sha256_RsaOaep`, `Aes256_Sha256_RsaPss`; certificate generated on first start | `security`, see [Security](security.md) |
| Authentication | anonymous, username/password (passwords inline or from environment variables), X.509 | `auth` |
| Node management | restricted to the gateway namespace by default | `auth.allow_node_management_all` |
| Simulators | `sine`, `ramp`, `counter`, `random`, `constant` | `simulators` |
| NodeSet2 XML loading | user information models at start-up, or uploaded at runtime | `nodeset_files`, `/api/v1/nodesets`, see [Nodesets](nodesets.md) |
| Method bindings | implement nodeset methods with a connector call, a connector write or tags | `/api/v1/method-bindings` |
| PubSub | UDP, MQTT, Ethernet publishers | `pubsub`, see [PubSub](pubsub.md) |
| Discovery | LDS registration, mDNS | `discovery` |
| Diagnostics | server diagnostics nodes | `diagnostics` |
| JSON and XML encodings | | always on |

## Gateway

The gateway runs inside the server process and is enabled by the `hub` section of the
configuration ([Architecture](architecture.md)).

| Feature | Notes | Read |
|---|---|---|
| Tags | OPC UA variables under `Objects/Hub` in `urn:opcua-server:hub`, with data type, unit, EURange, access level, history | [REST API](rest-api.md#tags) |
| Connectors | `opcua` (and the built-in `local`), `mqtt` 3.1.1/5, `sparkplug` B (host and edge), `websocket` (client and server), `rest` (polling, push, webhooks), `modbus` TCP/RTU (batched polling, writes), `s7` Siemens S7comm (batched multi-variable reads, CPU state), `s7plus` S7-1200/1500 symbolic over S7CommPlus with TLS, `ads` Beckhoff TwinCAT 2/3 (symbols, structures, device notifications), `fins` Omron over FINS/TCP and FINS/UDP (memory areas, batched reads, CPU mode), `melsec` Mitsubishi iQ-R/iQ-F/Q/L over the MC protocol (3E/4E frames, TCP and UDP, devices, batched reads, CPU status), `keyence` Keyence KV over Host Link (TCP and UDP, devices, batched reads, operating mode), `panasonic` Panasonic FP over MEWTOCOL-COM (TCP and UDP, standard and expansion frames, batched reads, operating mode), `saia` Saia PCD over Ether-S-Bus (UDP, registers with the PCD's own float format, flags, data blocks, batched reads, CPU status, stations behind a gateway), `cip` Allen-Bradley Logix over EtherNet/IP (tags by name, UDTs, browse, Multiple Service Packets), `pccc` Allen-Bradley SLC 500 and MicroLogix over PCCC (data files, batched typed reads, masked bit writes, processor mode), `bacnet` BACnet/IP (ReadPropertyMultiple, priority writes and relinquish, Who-Is, routed devices, browse of the object-list) | [Connectors](connectors.md) |
| Routes | connector address ⇄ tag, with JSON-pointer extract, scale, deadband, rate limit, wildcard fan-in | [REST API](rest-api.md#routes) |
| Bridges | whole trees, nine directions: OPC UA ⇄ MQTT, OPC UA ⇄ Sparkplug B, OPC UA ⇄ WebSocket, Modbus → OPC UA and S7 and S7CommPlus → OPC UA (with write-back) | [Bridges](bridges.md), [Protocols](protocols.md) |
| Write-back | values written on one side reach the other, with allow lists; Sparkplug writes confirmed by the returning value | [Bridges](bridges.md#write-back) |
| Safe PLC writes | per connector: allow and deny lists, value limits, largest step, rates, no writes in STOP or on a fault, read-back, a second person for critical addresses; a burst of writes can be cut to its last value without losing a pulse; OPC UA write rights by user, tag and encryption; API tokens limited to connectors and tags; an audit of who wrote what; one switch that freezes all writes | [Writing to PLCs safely](plc-writes.md) |
| Edge fleet | one container per PLC, configured from a central registry (signed configs over MQTT, kept in a local file; signed write commands); all PLCs in one OPC UA namespace at their UNS paths, each machine folder with the edge's id, PLC kind, versions and online state as properties; deploy on click in Kubernetes; measured sizing | [Edge fleet](edge-fleet.md) |
| Methods across protocols | MQTT, WebSocket and Sparkplug call OPC UA methods; MQTT and WebSocket commands and Sparkplug `Rebirth()` become OPC UA methods | [Methods](methods.md) |
| Events | OPC UA events forwarded to MQTT, Sparkplug B and WebSocket | [Bridges](bridges.md#methods-and-events) |
| REST API | tags, connectors, routes, bridges, browse, read, write, call, history; OpenAPI document and docs UI | [REST API](rest-api.md) |
| Live data | Server-Sent Events (`/api/v1/stream`) and a WebSocket API (`/api/v1/ws`) | [REST API](rest-api.md#websocket-api) |
| Access control | bearer tokens with roles `viewer`, `operator`, `admin`; tokens inline, hashed or from environment variables | [REST API](rest-api.md#authentication-and-roles) |
| Persistence | API changes saved to a state file, kept across restarts | [REST API](rest-api.md#persistence) |
| Health | `/healthz` (process), `/readyz` (connectors and bridges) | [REST API](rest-api.md#health) |
| Poll rates | each point of a PLC bridge at its own interval; slow groups do not hold up fast ones; overruns in the status | [Bridges](bridges.md#poll-rates) |
| Resilience | per-connector reconnect with backoff, offline queues, bounded per-route queues; an address a PLC refuses is left out of the polls instead of slowing the others | [Connectors](connectors.md#lifecycle) |

## Operations

| Feature | Read |
|---|---|
| Alpine image, non-root (uid 10001), read-only root filesystem capable, health check | [Docker](deployment/docker.md) |
| Compose profiles: demo, secure, PubSub with Mosquitto, gateway | [Docker Compose](deployment/docker-compose.md) |
| Kubernetes manifests (Kustomize overlays and components) | [Kubernetes](deployment/kubernetes.md) |
| Helm chart with `helm test` | [Helm](deployment/helm.md) |
| Config check without starting: `opcua-server --validate config.json` | [Configuration reference](config-reference.md) |
| Unit, end-to-end and throughput tests (1000 changes/s), pod smoke test, Kubernetes checks | [Development](development.md) |
