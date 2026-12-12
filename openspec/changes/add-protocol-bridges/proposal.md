# Proposal

## Why

`add-rest-connector-interface` gives us connectors, tags and one-to-one routes. That works for a
handful of signals, but real plant integrations move whole namespaces: every variable under a
PLC's OPC UA folder into a UNS topic tree, every topic of a broker into OPC UA, every metric of
a Sparkplug B edge node into OPC UA nodes, or OPC UA data published as a Sparkplug edge node.
Writing one route per signal does not scale, and Sparkplug B is not plain MQTT: it has
birth/death certificates, aliases, sequence numbers and a primary-host handshake. Declarative
**bridges** in four directions (OPC UA ⇄ MQTT and OPC UA ⇄ Sparkplug B) let one config object
mirror a whole namespace, keep it in sync as it changes, and optionally carry writes back the
other way.

## What Changes

- Add a **`bridges` resource** (`/api/v1/bridges`, also declarable in config): one object that
  selects a set of source items, maps their names to the target namespace, and keeps the
  mapping in sync (discovery of new and removed items). Bridges into OPC UA own the tags they
  create (visible, but not editable through the tag endpoints); bridges out of OPC UA pipe
  values directly without creating tags.
- Add four bridge directions, each with its own mapping rules:
  - **OPC UA → MQTT**: browse-selected OPC UA variables (from a remote server or the local
    one) published to a topic tree, with JSON envelope, retained metadata, status topic and
    opt-in write-back via `…/set` topics.
  - **MQTT → OPC UA**: topic filters mapped into an OPC UA node tree, with datatype inference
    or explicit typing, JSON extraction, and opt-in write-back from OPC UA clients to MQTT.
  - **Sparkplug B → OPC UA**: the hub acts as a Sparkplug **host application**; groups, edge
    nodes, devices and metrics from BIRTH certificates become an OPC UA node tree with correct
    datatypes and properties; DATA updates values; DEATH marks them stale; OPC UA writes become
    NCMD/DCMD (asynchronously: the OPC UA write is accepted first, a failed delivery restores
    the node and raises a warning).
  - **OPC UA → Sparkplug B**: the hub acts as a Sparkplug **edge node**; selected OPC UA
    variables become device metrics with BIRTH/DATA/DEATH, aliases, sequence numbers and
    primary-host awareness; DCMD/NCMD write back to OPC UA when allowed.
- Add a **`sparkplug` connector kind** (Sparkplug B 3.0 over MQTT) with `host` and `edge`
  roles, implementing the connector interface from the first change.
- Add one **name-mapping** rule set shared by all bridges (sanitising characters each protocol
  forbids, collision handling, templates).
- In the in-flight `add-rest-connector-interface` change: extend tag datatypes with `int8`,
  `int16`, `uint8`, `uint16`, `bytes` and `guid` (needed for lossless Sparkplug/OPC UA
  mapping), and replace the "`sparkplug_b` reserved" note in the MQTT spec with a pointer to the
  `sparkplug` kind.

- Add **method and event bridging** (`bridges/methods`, `bridges/events`) on top of the `call` and
  `events:` connector operations from `add-opcua-feature-parity`, and **hub-implemented methods**
  in the C server (`server/hub-methods`), which needs open62541 async method calls.

No existing behaviour changes. Not **BREAKING**.

## Capabilities

### New Capabilities

- `bridges/common`: The bridge resource, lifecycle, ownership of generated tags and routes,
  discovery/sync, write-back safety, statistics and the shared name-mapping rules.
- `bridges/opcua-to-mqtt`: Mapping OPC UA variables to MQTT topics and payloads.
- `bridges/mqtt-to-opcua`: Mapping MQTT topics to OPC UA nodes and datatypes.
- `bridges/sparkplug-to-opcua`: Consuming Sparkplug B as a host application into OPC UA.
- `bridges/opcua-to-sparkplug`: Publishing OPC UA variables as a Sparkplug B edge node.
- `bridges/methods`: OPC UA method calls over MQTT (request/response with correlation) and
  Sparkplug (command metrics), and OPC UA methods backed by MQTT commands or Sparkplug rebirth.
- `bridges/events`: OPC UA events and alarms forwarded to MQTT topics and Sparkplug metrics.
- `server/hub-methods`: The C server hands calls of hub-created methods to the hub (async calls
  announced as events, completed by the hub, with timeouts).
- `connectors/sparkplug`: Sparkplug B 3.0 session handling (topics, protobuf payloads,
  birth/death, aliases, sequence numbers, STATE, rebirth).

### Modified Capabilities

None in `openspec/specs/` (empty). The two adjustments to the in-flight
`add-rest-connector-interface` change (tag datatypes, MQTT note) are edited in that change,
because its capabilities are not archived yet.

## Impact

- **Depends on** `add-rest-connector-interface` (connector interface, tag registry, routing,
  management API); implement after it.
- **Hub code**: new `bridges` module (selection, discovery, name mapping, managed tags/routes)
  and `sparkplug` connector; `opcua` connector gains recursive browse with filters and
  model-change detection.
- **API**: new `/api/v1/bridges` endpoints and SSE `bridge` events; OpenAPI updated.
- **Config**: `hub.bridges[]` in `config/schema/opcua-server.schema.json`.
- **Dependencies** (hub): `protobuf` runtime with the Eclipse Tahu Sparkplug B `.proto`
  (EPL-2.0, vendored as generated code; `LICENSE-THIRD-PARTY` updated).
- **Docs**: new `docs/bridges.md` and `docs/sparkplug.md`; examples in `examples/`.
- **CI**: e2e scenarios for all four directions with Mosquitto and a test Sparkplug edge
  node/host.
