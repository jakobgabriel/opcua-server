# REST API

The hub (`opcua-ramp-hub`) serves a JSON API on port 8080 under `/api/v1`. The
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
| `operator` | as viewer, and write values (tags and connector addresses) |
| `admin` | as operator, and create, change and delete tags, connectors and routes |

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
| `connector_unavailable` | 503 | the connector is not running |
| `connector_error` | 502 | the remote system returned an error |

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

Each tag is a variable under `Objects/Hub` in namespace `urn:opcua-ramp:hub` on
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
# {"state":"running","since":"...","values_in":0,"values_out":0,"errors":0,"last_error":null}

# one-off read, write and browse on the connector's own addresses
curl -s -X POST $HUB/api/v1/connectors/local/read -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"addresses": ["nsu=urn:opcua-ramp:demo;s=Sine"]}'
curl -s -X POST $HUB/api/v1/connectors/broker1/write -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"address": "plant/line1/cmd", "value": "start"}'
curl -s "$HUB/api/v1/connectors/local/browse?address=i=85" -H "$AUTH"

# change part of the config (the connector restarts); "***" keeps a stored secret
curl -s -X PATCH $HUB/api/v1/connectors/broker1 -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"config": {"port": 8883}}'
curl -s -X POST $HUB/api/v1/connectors/broker1/stop -H "$AUTH"
curl -s -X DELETE "$HUB/api/v1/connectors/broker1?cascade=true" -H "$AUTH"
```

See [connectors.md](connectors.md) for the address syntax of each kind.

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
the connector. `mode: "poll"` with `poll_interval_ms` reads the source on a timer
instead of subscribing.

## Live stream

`GET /api/v1/stream` is a Server-Sent Events stream of `tag` (value changes) and
`connector` (state changes) events. `?tags=Line1/*,Line2/Speed` filters tag
events.

```sh
curl -sN "$HUB/api/v1/stream?tags=Line1/*" -H "$AUTH"
# event: tag
# data: {"name": "Line1/Speed", "value": 12.5, "quality": "good", ...}
```

## Health

`/healthz` returns 200 while the process runs. `/readyz` returns 200 when the
hub is connected to the OPC UA server and every enabled connector is running or
degraded, and 503 with a `failing` list otherwise.

## Persistence

With `hub.persist: true` (the default in `config/hub.json`), objects created or
changed through the API are saved to `hub.state_file` and survive restarts.
Objects declared in the config file show `origin: "config"`. Without
persistence the API refuses to change them (`declared_in_config`); with it,
API changes override the config file until the object is deleted again.
