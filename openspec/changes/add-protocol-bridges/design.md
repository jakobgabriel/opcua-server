# Design

## Context

- Builds on `add-rest-connector-interface` (connector ABC and runtime, tag registry projected
  onto the C server, route pipeline, management API, state file). See that change's design
  D1–D9; this design only adds what bridges and Sparkplug need.
- The tag registry learns OPC UA client writes *after* the server stored them (that change's
  D6). This is why OPC UA-side write-back is asynchronous (`bridges/common`).
- Requirements: `specs/bridges/*`, `specs/connectors/sparkplug`.

## Goals / Non-Goals

**Goals:**
- One bridge object mirrors thousands of items and stays in sync without manual routes.
- Sparkplug B 3.0 host and edge behaviour that interoperates with common SCADA hosts and
  edge gateways (Ignition, HiveMQ/Tahu-based edges).
- All four directions share selection, naming, discovery, write-back and stats code.

**Non-Goals:**
- Sparkplug B 2.2 (pre-STATE-JSON) host behaviour; File metrics; Sparkplug *Templates* as
  OPC UA ObjectTypes (they map to `json` for now).
- Synchronous OPC UA write-through (failing the client's Write when delivery fails).
- MQTT 5 shared subscriptions; OPC UA PubSub-based bridging (native PubSub already exists in the
  C server). (MQTT 5 request/response *is* used, for method calls; see D-M1.)

## Decisions

### D1. Bridges compile into internal pipelines that reuse the route engine
A bridge holds a **selector** (enumerates source items, watches for changes), a **mapper**
(name templates + sanitising, shared), and one pipeline per item built from the same
transform stages as user routes (deadband, min interval, extract). Pipelines are internal:
they are not `routes` resources and are not subject to the "at least one tag" rule, because
`opcua → mqtt/sparkplug` must not create tags (the variables already exist on an OPC UA
server). `mqtt/sparkplug → opcua` pipelines write into bridge-owned tags.

*Alternative:* generate ordinary tags and routes for every item. Simplest conceptually, but
doubles every OPC UA variable when bridging the local server out, and floods `/routes` with
thousands of managed objects. Rejected.

### D2. One selector abstraction per source protocol
- **OPC UA selector**: recursive `Browse`/`BrowseNext` from each root (batched, depth-first,
  `max_depth`), filtered by globs on browse path; reads DataType, ValueRank, AccessLevel,
  EngineeringUnits, EURange, Description in batched `Read`s. Change detection: subscribe to
  `GeneralModelChangeEventType` on the roots when the server emits it, else periodic rescan.
  The same selector serves `opcua-to-mqtt` and `opcua-to-sparkplug`.
- **MQTT selector**: subscribes to the filters; an item is born on the first message of a new
  topic (retained messages give instant discovery). "Disappears" means silent longer than
  `rescan_interval_s` + `remove_grace_s` *only if* `options.expire_silent` is true (default
  false: topics are never auto-removed, since MQTT has no listing).
- **Sparkplug selector**: driven by BIRTH/DEATH from the `sparkplug` connector's host-state
  model; the BIRTH is the authoritative item list per node/device.

### D3. Sparkplug connector internals
- Protobuf: compile Eclipse Tahu `sparkplug_b.proto` with `protoc` and vendor the generated
  module (EPL-2.0 noted in `LICENSE-THIRD-PARTY`). No dependency on the Tahu Python client,
  which is not maintained as a library.
- Role `both` opens **two** MQTT sessions, because a session has one last-will and the host
  needs `STATE offline` while the edge needs `NDEATH`.
- Host state machine per edge node: `unknown → online(bdSeq, seq, aliases) → offline`; out-of-
  order DATA is held in a small reorder buffer for `reorder_timeout_ms` before requesting a
  rebirth.
- Edge: `bdSeq` and metric aliases persist in the hub state file so they survive restarts;
  aliases are assigned once per (device, metric) and never reused.
- Sparkplug ↔ tag datatypes are a single table used in both directions (spec
  `connectors/sparkplug`, "Datatype mapping").

### D4. Name mapping
Templates are expanded first, then each segment is sanitised for the target, then collisions
are resolved deterministically (sorted by source name, so restarts give the same suffixes).
The original segments travel as the tag's `display_path` so OPC UA BrowseName/DisplayName
stay human-readable (e.g. `Node Control`), while NodeIds use the sanitised name.

### D5. Asynchronous write-back from OPC UA
Flow: OPC UA client writes node → C server stores value → hub's write-detection subscription
fires (origin `opcua-client`) → bridge checks the allow-list → publishes (MQTT/Sparkplug CMD)
→ awaits PUBACK within `timeout_ms`. On failure the bridge writes the last source value back
to the tag (origin `bridge`, so it is not re-forwarded) and records `write_failed`.
For nodes not on the allow-list the tag's `access` is `read`, so the server rejects the write
synchronously with `BadUserAccessDenied` — the common "write-back off" case is therefore strict.

*Alternative:* a synchronous write hook in the C server calling the hub (IPC with a timeout).
Gives true Write results but blocks the server's event loop on the network; deferred until
there is a concrete need.

### D6. OPC UA → MQTT write-back is synchronous
Here the hub is the OPC UA *client*, so `…/set` messages produce a real Write and the actual
StatusCode is published to `…/set/result`.

### D7. Config and API
`hub.bridges[]` in the config file, same object shape as the API. Bridges start after their
connectors are `running`; a bridge whose connector is down shows `degraded`. Items for
`GET /bridges/{id}/items` are served from memory with pagination (same rules as other lists).

## Risks / Trade-offs

- [Large OPC UA browses (100 k nodes) are slow and load the server] → batched browse with
  `max_nodes_per_browse`, `max_items` cap, rescans only on model-change events where possible.
- [Async write-back means OPC UA clients see Good for a write that later fails] → strict
  allow-list default, restore + warning + SSE event; documented prominently; synchronous hook
  is the upgrade path.
- [Sparkplug interop differences between vendors (property names, quality codes)] →
  engineering-unit property name and quality code table configurable per bridge; e2e test
  against a Tahu-compatible edge simulator.
- [Wildcard MQTT bridges can explode the tag count] → `max_items` with `degraded` state and
  `items_skipped`.
- [Sanitising may merge distinct names] → deterministic suffixes + `name_collision` warnings.

## Migration Plan

Purely additive and opt-in: no bridges configured means no behaviour change. Rollback by
removing `hub.bridges` entries; bridge-owned tags are dropped with them.

## Open Questions

- Should `opcua-to-mqtt` offer a Sparkplug-free UNS convention preset (e.g. ISA-95 path
  template `{enterprise}/{site}/{area}/{line}/{path}`)? Template-only today; a preset is
  additive.
- Should Sparkplug Templates later map to OPC UA ObjectTypes instead of `json`? Additive.

### D-M1. Method calls: request/response on MQTT, command metrics on Sparkplug
- **MQTT** has request/response in version 5 (Response Topic, Correlation Data), so OPC UA methods
  map onto it directly. MQTT 3.1.1 clients get a fixed result topic and an `id` echoed from the
  request (`bridges/methods`).
- **Sparkplug B** has no request/response: a host can only write metrics (NCMD/DCMD) and read births
  and data. Methods therefore become a group of metrics: `In/*`, `Execute`, `CallId`, `Out/*`,
  `Status` and `Busy`. That is the command pattern Ignition and other hosts already handle as
  ordinary writable tags.
  - *Alternative:* Sparkplug Templates, one template instance per call. Rejected because common hosts
    write template members one by one, never as a whole instance, so the call's arguments would not
    arrive together.
- `CallId` lets a host match a result to its command. `Busy` and `max_concurrent` keep a SCADA
  screen from queuing unbounded calls.

### D-M2. Methods implemented by the hub need the server's help (`server/hub-methods`)
- **Problem:** the hub creates nodes on the C server as a client. A Method node created through
  AddNodes has no callback, so calling it does nothing useful.
- **Mechanism:**
  - The server marks methods in the hub namespace as hub-implemented, holds each call as an
    asynchronous operation, and announces it as an event on `Hub/_Calls`.
  - The hub already subscribes to events (`add-opcua-feature-parity`). It runs the command over
    MQTT or Sparkplug and answers through `Hub/_Calls/Complete`.
- **Build requirement:** asynchronous method calls in open62541 1.4 need `UA_MULTITHREADING >= 100`
  (`UA_Server_setMethodNodeAsync` and `UA_Server_setAsyncOperationResult`). The server build gains
  that flag. Without it, the server answers hub methods with `BadNotImplemented`.
- **Alternative:** the hub runs its own OPC UA server for these methods. Rejected because clients
  would see two servers and two address spaces.

### D-E1. Events are values on the way out
- Events leave the hub through the same `events:<NodeId>` subscription that routes use.
- On MQTT they are non-retained messages on `$events` topics.
- On Sparkplug, which has no event type, they are a String metric holding JSON. Its timestamp is the
  event time, so the host's history keeps the order.
