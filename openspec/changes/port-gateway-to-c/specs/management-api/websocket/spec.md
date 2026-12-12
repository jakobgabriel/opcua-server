# Spec Delta

## Purpose

Gives browser and application clients a single WebSocket connection for live tag values, writes
and method calls, with the same authentication and roles as the REST API.

## ADDED Requirements

### Requirement: WebSocket API endpoint
The gateway SHALL accept WebSocket upgrades at `/api/v1/ws`, authenticated by a bearer token in the `Authorization` header or the `access_token` query parameter. Messages SHALL be JSON text frames. A request SHALL carry `op` and an optional `id` that the reply echoes.

#### Scenario: Missing token
- **WHEN** a client opens `/api/v1/ws` without a token and anonymous access is off
- **THEN** the upgrade is refused with HTTP 401

### Requirement: Subscriptions
`{"op": "subscribe", "tags": [names or prefixes ending in *]}` SHALL send the current value of each matching tag and then one `{"type": "tag", "name", "value", "quality", "source_ts", "server_ts"}` message per change; `unsubscribe` SHALL stop them. Connector and bridge state changes SHALL be sent as `connector` and `bridge` messages when the client subscribed with `"events": true`.

#### Scenario: Live updates
- **WHEN** a client subscribes to `Line1/*` and tag `Line1/Speed` changes
- **THEN** it receives a `tag` message for `Line1/Speed`

### Requirement: Reads, writes and calls
`read` (`names`), `write` (`name`, `value`, optional `quality`) and `call` (`connector`, `method`, optional `object`, `args`) SHALL behave like the matching REST endpoints and reply `{"type": "result", "id", "ok": true, …}` or `{"type": "error", "id", "code", "message"}`. Role rules SHALL match REST: writes need `operator`, calls need `operator`.

#### Scenario: Viewer cannot write
- **WHEN** a viewer sends `{"op": "write", "id": 1, "name": "A", "value": 1}`
- **THEN** it receives `{"type": "error", "id": 1, "code": "forbidden", …}` and the tag is unchanged

### Requirement: Slow clients do not block the gateway
Each WebSocket client SHALL have a bounded send queue (default 1000 messages); when it overflows, the oldest `tag` messages SHALL be dropped and the client SHALL receive one `{"type": "dropped", "count"}` message.

#### Scenario: Client stops reading
- **WHEN** a subscribed client stops reading while 5000 changes happen
- **THEN** other clients and connectors are unaffected and the slow client later receives a `dropped` message
