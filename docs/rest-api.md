# REST API

The gateway (the *hub*, in the server process) serves a JSON API on port 8080 under `/api/v1`. The
OpenAPI 3.1 document is at `/api/v1/openapi.json`, and an interactive UI is at
`/api/v1/docs` (turn it off with `hub.docs_ui: false`). Every connector kind adds
its config schema to the document as `ConnectorConfig_<kind>`.

The examples below assume:

```sh
HUB=http://localhost:8080
AUTH="Authorization: Bearer $HUB_ADMIN_TOKEN"
```

## Authentication and roles

Each request carries `Authorization: Bearer <token>`. Tokens are set in
`hub.auth.tokens` (`token`, `token_env` or `token_sha256`), and each token has
one role:

| Role | Can |
|---|---|
| `viewer` | read tags, values, history, connectors, routes, the stream |
| `operator` | as viewer, and write values (tags and connector addresses, within each connector's [write policy](plc-writes.md)) |
| `admin` | as operator, and create, change and delete tags, connectors, routes, bridges and edges, [freeze writes](plc-writes.md#freeze-all-writes) and read the [write audit](plc-writes.md#audit) |

An operator token can be limited to some connectors and tags with
[`scopes`](plc-writes.md#token-scopes).

The hub refuses to start if no tokens are configured, unless
`hub.auth.allow_anonymous: true` is set. `/healthz`, `/readyz` and the OpenAPI
document need no token. Connector webhooks (`/connectors/{id}/inbound/...`) use
the connector's own `X-Hub-Token` instead of a bearer token.

## Errors

Errors are `application/problem+json` with a stable `code`:

```json
{"type": "https://github.com/jakobgabriel/opcua-server/blob/main/docs/rest-api.md#not_found",
 "title": "tag 'Line1/Nope' does not exist", "status": 404, "code": "not_found"}
```

Validation errors list each problem with a JSON pointer into the request:

```json
{"status": 422, "code": "invalid_config",
 "errors": [{"pointer": "/config/port", "message": "70000 is greater than the maximum of 65535"}]}
```

| Code | Status | Meaning |
|---|---|---|
| `unauthorized` / `forbidden` | 401 / 403 | missing or wrong token, or role too low |
| `not_found` / `already_exists` | 404 / 409 | |
| `invalid_request`, `invalid_name`, `invalid_config`, `invalid_route`, `invalid_address`, `type_mismatch` | 422 | the request does not fit the schema |
| `unknown_connector_kind` | 422 | no such kind is installed |
| `read_only` | 409 | the tag has `access: read` |
| `in_use` | 409 | routes use this object; the response lists them in `routes`; repeat with `?cascade=true` |
| `declared_in_config` | 409 | the object comes from the config file and persistence is off |
| `builtin` | 409 | the `local` connector cannot be changed |
| `capability_not_supported` | 409 | the connector kind cannot do that (e.g. browse) |
| `out_of_scope` | 403 | the token's [scopes](plc-writes.md#token-scopes) do not include the connector or tag |
| `write_refused` / `writes_frozen` | 403 | the connector's [write policy](plc-writes.md#write-policy) forbids it, or [writes are frozen](plc-writes.md#freeze-all-writes) |
| `value_out_of_limits` / `rate_limited` | 422 / 429 | outside a limit of the write policy, or too many writes |
| `plc_state` | 409 | the PLC is in a state in which the write policy refuses writes |
| `verify_failed` | 502 | written, but the device holds another value; see `written` and `read` |
| `connector_unavailable` | 503 | the connector is not running |
| `connector_error` | 502 | the remote system returned an error |
| `method_failed` / `method_timeout` | 502 / 504 | a method call failed or timed out |
| `history_unavailable` | 409 | the node keeps no history |
| `invalid_nodeset` | 422 | the upload is not a NodeSet2 document, or a NodeId names no namespace of its NamespaceUris |
| `node_exists` | 409 | a node of the uploaded nodeset exists already (the title names its nodeset) |
| `load_failed` | 422 | the nodeset loader rejected the document; nothing was kept |
| `not_supported` | 501 | the server was built without the nodeset loader |
| `conflict` | 409 | the method already has a binding |
| `managed` | 409 | methods of the gateway's own namespace cannot be bound; on an edge, objects of origin `edge` come from the registry and cannot be changed |
| `invalid_edge` | 422 | the edge entry does not validate, or a secret field holds a literal value instead of `${secret:<name>}` |
| `fleet_disabled` | 404 | this server holds no edge registry (`hub.fleet`) |
| `uns_path_in_use` | 409 | another edge is registered at that `uns_path` |
| `kubernetes_disabled` | 409 | deploy and manifests need `hub.fleet.kubernetes` |

## Lists

List endpoints return `{"items": [...], "next_cursor": "..."}`. Pass
`?limit=` (1–1000, default 100) and `?cursor=<next_cursor>` to page; the cursor
is `null` on the last page. `/tags` also takes `?prefix=Line1/`.

## Tags

```sh
# create
curl -s -X POST $HUB/api/v1/tags -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"name": "Line1/Speed", "datatype": "double", "unit": "m/min"}'

# write and read the value
curl -s -X PUT $HUB/api/v1/tags/Line1/Speed/value -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"value": 12.5}'
curl -s $HUB/api/v1/tags/Line1/Speed/value -H "$AUTH"
# {"name":"Line1/Speed","value":12.5,"quality":"good","source_ts":"...","server_ts":"..."}

# several at once: always 207, one result per item
curl -s -X POST $HUB/api/v1/tags/values -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"reads": ["Line1/Speed"], "writes": [{"name": "Line1/Count", "value": 3}]}'

# history (needs historizing.enabled on the server)
curl -s "$HUB/api/v1/tags/Line1/Speed/history?from=2026-01-01T00:00:00Z&limit=100" -H "$AUTH"

# list, change, delete
curl -s "$HUB/api/v1/tags?prefix=Line1/&limit=50" -H "$AUTH"
curl -s -X PUT $HUB/api/v1/tags/Line1/Speed -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"datatype": "double", "unit": "m/s"}'
curl -s -X DELETE $HUB/api/v1/tags/Line1/Speed -H "$AUTH"
```

Each tag is a variable under `Objects/Hub` in namespace `urn:opcua-server:hub` on
the OPC UA server. Writes from OPC UA clients show up as tag writes, and
`access: read` tags refuse client writes with `BadUserAccessDenied`.

## Connectors

```sh
# what kinds are installed, with their config schemas
curl -s $HUB/api/v1/connector-kinds -H "$AUTH"

# create an MQTT connector (secrets come back as "***")
curl -s -X POST $HUB/api/v1/connectors -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"id": "broker1", "kind": "mqtt", "config": {"host": "mosquitto", "port": 1883}}'

curl -s $HUB/api/v1/connectors/broker1/status -H "$AUTH"
# {"state":"running","since":"...","values_in":0,"values_out":0,"errors":0,"last_error":null,
#  "dropped":0,"queued":0,"quarantined":0}

# one-off read, write and browse on the connector's own addresses
curl -s -X POST $HUB/api/v1/connectors/local/read -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"addresses": ["nsu=urn:opcua-server:demo;s=Sine"]}'
curl -s -X POST $HUB/api/v1/connectors/broker1/write -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"address": "plant/line1/cmd", "value": "start"}'
curl -s "$HUB/api/v1/connectors/local/browse?address=i=85" -H "$AUTH"

# change part of the config (the connector restarts, unless only live keys change); "***" keeps a stored secret
curl -s -X PATCH $HUB/api/v1/connectors/broker1 -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"config": {"port": 8883}}'
curl -s -X POST $HUB/api/v1/connectors/broker1/stop -H "$AUTH"
curl -s -X DELETE "$HUB/api/v1/connectors/broker1?cascade=true" -H "$AUTH"
```

See [connectors.md](connectors.md) for the address syntax of each kind.

### Connector config resources

Some connector kinds expose parts of their config as resources of their own, so a client can
change one item without sending the whole config:

| Request | Role | Result |
|---|---|---|
| `GET /connectors/{id}/{resource}` | viewer | `{"items": [...]}` |
| `GET /connectors/{id}/{resource}/{item}` | viewer | the item, or 404 |
| `PUT /connectors/{id}/{resource}/{item}` | admin | 201 (created) or 200 (replaced) |
| `DELETE /connectors/{id}/{resource}/{item}` | admin | 204, or 409 when something still needs it |

Each change is checked like a config change. Then every route and bridge that uses the
connector is checked against the new config: a change that would break one is refused with
409, naming it. The change is stored in the connector's config and kept like any API change.

A kind can also mark config keys as **live**. A `PATCH` that changes only live keys is applied to
the running connector, with no restart or reconnect. Any other change restarts the connector.

| Kind | Resource | Live keys | Read |
|---|---|---|---|
| `s7` | `udts`: UDT layouts from TIA Portal source text (`text/plain`) or explicit members | `udts` | [Managing UDTs over REST](siemens-s7.md#managing-udts-over-rest) |

A resource name a kind does not offer answers 404.

### Writes to devices

What may be written to a PLC, who wrote it and how to stop it is described in
[Writing to PLCs safely](plc-writes.md).

| Request | Role | Result |
|---|---|---|
| `GET /writes` | viewer | whether writes are frozen, since when, by whom and why; connectors without a write policy |
| `POST /writes/freeze` with `{"reason": "..."}` | admin | refuses every write to a device |
| `POST /writes/unfreeze` | admin | allows them again |
| `GET /writes/holds` | operator | writes that wait for a [second person](plc-writes.md#four-eyes-writes) |
| `POST /writes/holds/{hold_id}/confirm` | operator, not who asked | makes the write |
| `POST /writes/holds/{hold_id}/reject`, optionally with `{"reason": "..."}` | operator | drops it |
| `GET /audit/writes` | admin | the [write audit](plc-writes.md#audit), newest first, with filters and pages |

## OPC UA features through a connector

The `opcua` kind, including the built-in `local` connector for the hub's own
server, makes every data-plane feature of an OPC UA server available over HTTP:

| OPC UA feature | REST |
|---|---|
| Browse | `GET /connectors/{id}/browse?node=&limit=&offset=&filter=` |
| Node attributes and method signatures | `GET /connectors/{id}/node?address=` |
| Read / write | `POST /connectors/{id}/read`, `POST /connectors/{id}/write` |
| Subscriptions (monitored items) | routes with source `<id>:<NodeId>` |
| Method calls | `POST /connectors/{id}/call` |
| Events and alarms | routes with source `<id>:events:<NodeId>`, `GET /connectors/{id}/events` (SSE) |
| History | `GET /connectors/{id}/history?address=&from=&to=` |
| Diagnostics, ServerStatus, nodesets | browse and read; structures come back as JSON objects |

Security, users, PubSub and discovery are server configuration
([config-reference.md](config-reference.md)), not API calls.

`POST /connectors/{id}/call` works the same for the other kinds with methods: an `s7` connector
calls its PLC services (`get_clock`, `upload_block`, `plc_stop`, …; see
[Siemens S7](siemens-s7.md#plc-services-as-methods)) and a `modbus` connector its device's
functions (`read_device_identification`, `mask_write_register`, `read_write_registers`, …; see
[connectors](connectors.md#modbus)). An unknown method answers 422; a method a setting must allow
first (`allow_plc_control`, `allow_raw_requests`) answers 403.

```sh
# what does Add take?
curl -s "$HUB/api/v1/connectors/local/node?address=nsu=urn:opcua-server:demo;s=Add" -H "$AUTH"
# {"node_class":"Method","input_arguments":[{"name":"a","datatype":"Double",...},{"name":"b",...}],...}

# call it: arguments by name (or by position: "args": [2, 3.5]); the object defaults to the method's parent
curl -s -X POST $HUB/api/v1/connectors/local/call -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"method": "nsu=urn:opcua-server:demo;s=Add", "args": {"a": 2, "b": 3.5}}'
# {"outputs":{"sum":5.5},"output_list":[5.5],"status":"Good"}

# events of the Server object as a stream ...
curl -sN "$HUB/api/v1/connectors/local/events?node=i=2253" -H "$AUTH"
# event: opcua-event
# data: {"EventId": "...", "Message": "Periodic demo event from OPC UA Server", "Severity": 200, ...}

# ... or routed into a json tag (and from there anywhere, e.g. MQTT)
curl -s -X POST $HUB/api/v1/routes -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"id": "server-events", "source": "local:events:i=2253", "target": "tag:Events/Server", "min_severity": 100}'

# history of any historized node
curl -s "$HUB/api/v1/connectors/local/history?address=nsu=urn:opcua-server:hub;s=Line1/Speed&limit=100" -H "$AUTH"
```

Calling a method needs the `operator` role; the other operations need `viewer`.
Error codes for calls:
- `invalid_arguments` (422): wrong count, unknown or missing names, or a structured type.
- `type_mismatch` (422): the value does not fit; the response points to the argument.
- `method_failed` (502): the server returned a Bad status, which the response names.
- `forbidden` (403): the server refused access.
- `method_timeout` (504): no answer within `timeout_ms`.

### Browse pages

`GET /connectors/{id}/browse` works for every kind that can browse. It answers one page:

```json
{"node": "\"Oven_DB\"", "items": [...], "total": 50000, "offset": 0, "limit": 1000, "next_offset": 1000}
```

| Query | Meaning |
|---|---|
| `node` | the node to list; the root without it |
| `limit` | items per page, default 1000, at most 10,000 |
| `offset` | items to skip: the `next_offset` of the previous page |
| `filter` | only items whose name or display name contains this text, ignoring case; `total` counts the matches |

`next_offset` is `null` on the last page. A bad `limit` or `offset` is a 400.

## Routes

A route moves values from a source to a target. Each end is `tag:<name>` or
`<connector>:<address>`, and at least one end must be a tag.

```sh
# MQTT -> tag; the tag is created on the first value if it does not exist
curl -s -X POST $HUB/api/v1/routes -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "id": "speed-in", "source": "broker1:plant/line1/speed", "target": "tag:Line1/Speed",
  "extract": "/value", "scale": {"factor": 0.1}, "deadband": {"absolute": 0.5}}'

# tag -> MQTT, at most once per second
curl -s -X POST $HUB/api/v1/routes -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "id": "speed-out", "source": "tag:Line1/Speed", "target": "broker1:out/line1/speed",
  "min_interval_ms": 1000, "qos": 1, "retain": true}'

# wildcards fan in to one tag per topic
curl -s -X POST $HUB/api/v1/routes -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "id": "all-lines", "source": "broker1:plant/+/speed", "target": "tag:Plant",
  "tag_template": "{tag}/{1}/Speed"}'

curl -s $HUB/api/v1/routes/speed-in -H "$AUTH"
# {..., "forwarded": 120, "dropped": 0, "last_error": null}
```

Transforms run in the order extract (JSON pointer), scale, deadband, min_interval_ms.
Extra keys on a route (`qos`, `retain`, `format`, `method`, ...) are passed to
the connector. `mode: "poll"` with `poll_interval_ms` (default: the connector's
`poll_interval_ms` where the kind has one, such as `modbus`, else 1000) reads the source on a timer
instead of subscribing.

When the source of a connector → tag route is lost (the connector is `reconnecting`, `failed`
or `stopped`, or a poll fails), the target tags keep their last value, but its quality changes
so that no HMI or historian takes a frozen value for a live one. `source_loss` sets how:

| `source_loss` | Tag quality | `status_detail` (OPC UA status of the node) |
|---|---|---|
| `uncertain` (default) | `uncertain` | `UncertainLastUsableValue` |
| `bad` | `bad` | `BadCommunicationError` |
| `keep` | unchanged | unchanged |

The source timestamp stays that of the last real value. The next value from the source makes
the tag good again, even when it is inside the deadband.

## Bridges

Bridges mirror whole parts of one protocol into another (see [bridges.md](bridges.md)).

```sh
curl -s -X POST $HUB/api/v1/bridges -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "id": "line1-uns", "type": "opcua-to-mqtt",
  "source": {"connector": "local", "roots": ["nsu=urn:opcua-server:demo;s=Demo"]},
  "target": {"connector": "broker1", "prefix": "acme/plant1/line1"}}'

curl -s $HUB/api/v1/bridges/line1-uns -H "$AUTH"
# {..., "state": "running", "items": 4, "forwarded": 812, "warnings": []}
curl -s "$HUB/api/v1/bridges/line1-uns/items?limit=2&prefix=Demo/" -H "$AUTH"
# {"items": [{"source": "Demo/Counter", "target": "acme/plant1/line1/Demo/Counter", ...}], "next_cursor": "..."}
curl -s -X POST $HUB/api/v1/bridges/line1-uns/resync -H "$AUTH"   # 202: rescan now
curl -s -X DELETE $HUB/api/v1/bridges/line1-uns -H "$AUTH"         # also deletes bridge-owned tags
```

`PUT` replaces a bridge (its type cannot change). Invalid definitions answer
`422 invalid_bridge` with JSON pointers. Tags created by a bridge answer
`409 managed_by_bridge` to `PUT`/`DELETE` on `/tags`.

## Edges

With `hub.fleet`, the server is the central registry of an [edge fleet](edge-fleet.md): one
container per PLC, each configured from here.

| Method and path | Role | |
|---|---|---|
| `GET /api/v1/fleet` | viewer | public key, number of edges, up to date, online, broker session |
| `GET /api/v1/edges` | viewer | paged list (`limit`, `cursor`, `prefix`) with kind, number of points and status |
| `POST /api/v1/edges` | admin | register an edge: `201`; `409 already_exists` |
| `GET /api/v1/edges/{id}` | viewer | the entry with `version`, `updated` and `status` |
| `PUT /api/v1/edges/{id}` | admin | replace (or create, `201`); the same content keeps the version |
| `DELETE /api/v1/edges/{id}` | admin | `204`; clears the edge's retained config |
| `GET`/`PUT /api/v1/edges/{id}/points` | viewer / admin | only the tag table |
| `GET /api/v1/edges/{id}/config` | admin | the signed message the edge receives |
| `POST /api/v1/edges/{id}/deploy` | admin | [deploy on click](edge-fleet.md#deploy-on-click): sets `deploy.enabled` (the body may set `secret`, `node_selector`) and applies the edge's Kubernetes objects; `202` |
| `DELETE /api/v1/edges/{id}/deploy` | admin | clears `deploy.enabled` and deletes the objects; `202` |
| `GET /api/v1/edges/{id}/manifests` | admin | the edge's objects as a Kubernetes `List`; `422 invalid_edge` when they cannot be rendered |
| `GET /api/v1/edge` | viewer | on an edge (`hub.edge`): its state, applied version and errors |

```sh
curl -s -X POST $HUB/api/v1/edges -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "id": "cell2-mb", "uns_path": "Acme/Plant1/Line1/Cell2", "group_id": "Plant1",
  "connector": {"kind": "modbus", "config": {"host": "10.10.1.30"}},
  "points": [{"name": "Pressure", "address": "hr/0"}, {"name": "Setpoint", "address": "hr/1", "writable": true}]}'
curl -s $HUB/api/v1/edges/cell2-mb -H "$AUTH"
# {..., "version": 1, "status": {"wanted": 1, "applied": 1, "up_to_date": true, "state": "running", "online": true, ...}}
```

With `hub.fleet.kubernetes`, `status.deployment` shows the edge's Kubernetes state
(`{"state": "running", "pod": "...", "ready": true, "restarts": 0}`, or `failed` with `reason`
and `message`) and `GET /api/v1/fleet` has a `kubernetes` object (namespace, fleet id, `synced`,
`last_error`).

## Nodesets and method bindings

NodeSet2 files load at runtime, and their methods get an implementation,
without a restart (see [nodesets.md](nodesets.md)).

```sh
curl -s -X POST "$HUB/api/v1/nodesets?id=machine" -H "$AUTH" \
  -H 'Content-Type: application/xml' --data-binary @Machine.NodeSet2.xml
# 201 {"id":"machine","status":"loaded","namespaces":["urn:example:machine"],"node_count":42,
#      "methods":[{"node_id":"nsu=urn:example:machine;i=7001","browse_name":"Start","binding":null},...]}
curl -s -X POST $HUB/api/v1/method-bindings -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "id": "start", "method": "nsu=urn:example:machine;i=7001",
  "action": {"type": "write", "connector": "broker1", "address": "plant/line1/cmd/start"}}'
# 201 {..., "state": "bound", "inputs": [...], "outputs": [...], "calls": 0}
```

| Endpoint | Role | |
|---|---|---|
| `GET /nodesets`, `GET /nodesets/{id}[?nodes=true]`, `GET /nodesets/{id}/xml` | viewer | list, detail with methods and their bindings, the document |
| `POST /nodesets` | admin | JSON `{id, xml, description}` or an XML body with `?id=` |
| `PUT /nodesets/{id}`, `DELETE /nodesets/{id}` | admin | replace, remove (config nodesets: `declared_in_config`) |
| `GET /method-bindings`, `GET /method-bindings/{id}` | viewer | with `state`, argument names and types, `calls`, `failures` |
| `POST /method-bindings`, `PUT …/{id}`, `DELETE …/{id}` | admin | `{id, method, action, enabled, description}` |

## Live stream

`GET /api/v1/stream` is a Server-Sent Events stream of `tag` (value changes),
`connector` (state changes), `bridge` (state changes and warnings), `nodeset`,
`method_binding` and `method_call` events. `?tags=Line1/*,Line2/Speed` filters tag
events.

```sh
curl -sN "$HUB/api/v1/stream?tags=Line1/*" -H "$AUTH"
# event: tag
# data: {"name": "Line1/Speed", "value": 12.5, "quality": "good", ...}
```

## WebSocket API

`/api/v1/ws` is one WebSocket for live values, reads, writes and method calls
(token in `Authorization: Bearer` or `?access_token=`). Requests are JSON text
frames with an `op` and an `id` that the reply echoes:

```json
→ {"op": "subscribe", "id": 1, "tags": ["Line1/*"], "events": true}
← {"type": "result", "id": 1, "ok": true, "tags": ["Line1/*"], "events": true}
← {"type": "tag", "name": "Line1/Speed", "value": 12.5, "quality": "good", "source_ts": "...", "server_ts": "..."}
→ {"op": "write", "id": 2, "name": "Line1/Speed", "value": 13}
→ {"op": "read", "id": 3, "names": ["Line1/Speed"]}
→ {"op": "call", "id": 4, "connector": "local", "method": "nsu=urn:opcua-server:demo;s=Add", "args": [2, 3.5]}
← {"type": "result", "id": 4, "ok": true, "outputs": {"sum": 5.5}, "output_list": [5.5], "status": "Good"}
← {"type": "error", "id": 5, "code": "forbidden", "message": "this needs the operator role"}
```

| op | Fields | Role |
|---|---|---|
| `subscribe` | `tags` (globs, added to the current ones; the current values follow), `events` (connector and bridge state events) | viewer |
| `unsubscribe` | `tags` (omit for all) | viewer |
| `read` | `names` | viewer |
| `write` | `name`, `value`, optional `quality` and `timestamp` | operator |
| `call` | `connector`, `method`, `object`, `args`, `timeout_ms` (see [methods.md](methods.md#3-websocket-api)) | operator |
| `ping` | — | any |

Tag updates are lossy under back-pressure: when a client's queue (1000
messages) is full, its oldest tag update is dropped, and once the queue has
drained the client receives `{"type": "dropped", "count": n}`. Replies and
errors are never dropped.

Peers of a `websocket` connector in server mode use
`/api/v1/connectors/{id}/ws` instead, see [connectors.md](connectors.md#websocket).

## Health

`/healthz` returns 200 while the process runs. `/readyz` returns 200 when every
enabled connector is running or degraded and no bridge has failed, and 503 with
a `failing` list otherwise. While writes to devices are [frozen](plc-writes.md#freeze-all-writes)
`/healthz` also has `writes_frozen: true`.

## Persistence

With `hub.persist: true` (the default in `config/hub.json`), objects created or
changed through the API are saved to `hub.state_file` and survive restarts.
Objects declared in the config file show `origin: "config"`. Without
persistence the API refuses to change them (`declared_in_config`); with it,
API changes override the config file until the object is deleted again.
