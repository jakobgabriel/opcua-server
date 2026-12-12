# Design

## Context

The `opcua` connector already covers browse, read, write and subscribe. Through the built-in `local`
connector, the following server features are still missing:

| Server feature | Before | After |
|---|---|---|
| Browse, read, write, subscribe | `browse`, `read`, `write`, routes | unchanged |
| Methods (Demo `Add`, `Echo`, nodeset methods, condition `Acknowledge`) | none | `POST /call` |
| Events and alarms | none | `events:<NodeId>` route source, `GET /events` SSE |
| History | only hub tags | `GET /history` for any node |
| Node metadata (types, access, method signatures) | partial (browse) | `GET /node` |
| Diagnostics, ServerStatus, loaded nodesets | read and browse | unchanged; complex values are rendered as JSON |
| Security, auth, PubSub, discovery | server configuration | unchanged; these are not data-plane features |

## Decisions

### D1: New operations are optional connector methods
`call`, `subscribe_events` (reached through `subscribe` with the `events:` prefix), `history` and
`describe` are added to `Connector` with `NotImplementedError` defaults. The runtime guards them with the
`call`, `events`, `history` and `browse` capabilities, the same way as the existing operations. Third-party
kinds can implement them too; for example, a Modbus kind has no methods, but a robot controller does.

### D2: Events reuse routing instead of a new pipeline
An event is a value whose payload is a JSON object. Delivering events through `subscribe` with the address
prefix `events:` means routes, tags (`json`), the SSE stream, MQTT publishing and the offline queue all work
without new code paths. `extract` can pick a single field, for example `/Message`.

### D3: Argument coercion uses the method's own InputArguments
The hub reads `InputArguments` and `OutputArguments` on every call. The server is local or on the plant
network, so the extra read costs little and is never stale. Builtin types are coerced with the same rules as
writes. Enumerations are sent as Int32. Structures are refused with `invalid_arguments` until the hub loads
data type definitions, which is a later change.

### D4: Calls through MQTT and Sparkplug are specified in `add-protocol-bridges`
That change maps methods onto MQTT request/response topics and Sparkplug B templates, using this change's `call` operation.

## Risks / Trade-offs

- **A slow method blocks one HTTP request.** The call has a timeout (`timeout_ms`, default 10000) and returns 504 `method_timeout` when it expires.
- **Event field selection is limited to `BaseEventType` fields by browse name.** Fields of event subtypes can be selected by name, and the server returns null where a field does not apply.
