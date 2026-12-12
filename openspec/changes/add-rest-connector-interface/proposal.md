# Proposal

## Why

Today the server's whole behaviour is fixed at startup by one JSON file: the address space is
demo nodes, simulators and static nodesets, and the only way data gets out besides OPC UA is
the built-in PubSub publisher. Nothing can create nodes, push live values or wire the server to
other systems while it runs. To be useful as a flexible integration point (shop-floor gateway,
UNS bridge, test double for MES/SCADA) the server needs a REST control plane and one uniform
way to connect it to other protocols. OPC UA, MQTT and REST cover most plant integrations, so
they come first, and the connector contract must make further protocols (Modbus, S7, SQL …)
an add-on instead of a rewrite.

## What Changes

- Add a **REST management API** (versioned under `/api/v1`, described by an OpenAPI 3.1
  document) that serves the OPC UA server: create, list, read, write and delete tags; manage
  connectors and routes at runtime; report health.
- Add a **tag registry**: named, typed data points (value, quality, source timestamp) that are
  the single internal data model. Every tag is exposed as a variable node on the local OPC UA
  server, so whatever arrives via REST, MQTT or another OPC UA server is readable and
  subscribable by any OPC UA client.
- Add a **connector interface**: one protocol-neutral contract (lifecycle, declared
  capabilities, config schema, address syntax, health, read/write/subscribe/publish) that every
  connector implements, plus a registry so connector kinds are discovered rather than
  hard-coded.
- Ship three connector kinds behind that interface:
  - `opcua` — client to an external OPC UA server (browse, read, write, subscribe).
  - `mqtt` — client to an MQTT 3.1.1/5 broker (subscribe topics into tags, publish tags to
    topics, JSON or raw payloads).
  - `rest` — outbound HTTP polling/pushing plus an inbound webhook endpoint per connector.
- Add **routing**: declarative rules that move values from a source (connector address or tag)
  to a target (tag or connector address), with optional scaling, deadband and rate limit.
- Connectors, tags and routes can be declared in the startup config **and** changed through the
  API; API changes can be persisted back to config.
- Package the API and connector runtime in a new, opt-in `hub` service (own container, same
  repo and compose stack); the existing C server, its config file and CLI keep working
  unchanged when the hub is not started.
- Restrict OPC UA node management (AddNodes/DeleteNodes) on the server to the hub's user;
  today any authenticated session may add or delete nodes.

No documented behaviour is removed. The node-management restriction changes undocumented
behaviour and gets a config escape hatch.

## Capabilities

### New Capabilities

- `management-api`: The REST control plane: resources, versioning, OpenAPI document, auth,
  error format, health.
- `tag-registry`: Tag data model (name, type, value, quality, timestamps, access) and how tags
  are exposed as nodes on the local OPC UA server.
- `connectors/interface`: The protocol-neutral connector contract: lifecycle states,
  capability declaration, config validation, address syntax, health and error reporting, and
  the connector-kind registry.
- `connectors/opcua`: Behaviour of the OPC UA client connector.
- `connectors/mqtt`: Behaviour of the MQTT client connector.
- `connectors/rest`: Behaviour of the HTTP polling/pushing and webhook connector.
- `routing`: Rules that move values between connectors and tags, with transforms.

### Modified Capabilities

None — no specs exist yet in `openspec/specs/`.

## Impact

- **New component**: `hub/` (Python package + container entrypoint) for the REST API, tag
  registry, routing and connectors; talks to the C server as an OPC UA client.
- **C server** (`server/src/srv_security.c`, `srv_config.c`): a user with role `hub` may
  add/delete nodes in the hub namespace; node management is refused for everyone else.
- **Config**: new optional top-level `hub` section in `config/schema/opcua-server.schema.json`
  and the Python validator; existing files stay valid.
- **Packaging**: new `docker/Dockerfile.hub` and `compose/compose.hub.yml`; new port `8080`
  (HTTP). The existing image and `docker-compose.yml` are unchanged.
- **CLI**: `opcua-server` gains flags to enable the hub and set its port and API token.
- **Dependencies** (hub only, Python ≥ 3.11): an ASGI web framework, `asyncua`, an asyncio
  MQTT client, an async HTTP client.
- **Docs**: new `docs/rest-api.md` and `docs/connectors.md`; README feature matrix and
  architecture diagram updated.
- **CI**: hub unit tests and an e2e job that drives the API against the real server and a
  Mosquitto broker.
