# Spec Delta

## Purpose

Defines the versioned REST control plane through which clients manage and use the OPC UA server at
runtime: tags, connectors, routes, health and the API's own machine-readable description.

## ADDED Requirements

### Requirement: The API is versioned and self-describing
All resources SHALL live under `/api/v1`. The hub SHALL serve its OpenAPI 3.1 document at `/api/v1/openapi.json`, and that document SHALL include the config schema of every registered connector kind.

#### Scenario: OpenAPI document
- **WHEN** a client calls `GET /api/v1/openapi.json`
- **THEN** it receives a valid OpenAPI 3.1 document describing every endpoint in this spec

### Requirement: Tag endpoints
The API SHALL provide `GET/POST /tags`, `GET/PUT/DELETE /tags/{name}`, `GET/PUT /tags/{name}/value` and `POST /tags/values` for batch reads and writes with per-item results.

#### Scenario: Batch write
- **WHEN** a client posts `{"writes": [{"name": "A", "value": 1}, {"name": "B", "value": "x"}]}` to `/api/v1/tags/values` and `B` is `int32`
- **THEN** the response is HTTP 207 with per-item results: `A` succeeded, `B` failed with `type_mismatch`

### Requirement: Connector endpoints
The API SHALL provide `GET/POST /connectors`, `GET/PUT/PATCH/DELETE /connectors/{id}`, `POST /connectors/{id}/start` and `/stop`, `GET /connectors/{id}/status`, `GET /connectors/{id}/browse`, `POST /connectors/{id}/read` and `POST /connectors/{id}/write`, plus `GET /connector-kinds` and `GET /connector-kinds/{kind}`.

#### Scenario: Direct connector read
- **WHEN** a client posts `{"addresses": ["ns=3;s=Line1.Speed"]}` to `/api/v1/connectors/plc1/read`
- **THEN** the response holds one value record per address, read live from the remote server

#### Scenario: Delete connector with routes
- **WHEN** a client deletes a connector that routes still reference
- **THEN** the request fails with HTTP 409 and `code` `in_use`, listing the route ids, unless `?cascade=true` is given

### Requirement: Route endpoints
The API SHALL provide `GET/POST /routes` and `GET/PUT/DELETE /routes/{id}`, where reading a route includes its `forwarded`, `dropped` and `last_error` statistics.

#### Scenario: Route statistics
- **WHEN** a route has forwarded 10 values
- **THEN** `GET /api/v1/routes/{id}` shows `forwarded` of 10

### Requirement: Collections are paginated and filterable
List endpoints SHALL accept `limit` (default 100, max 1000), `cursor`, and a `prefix` filter on name or id, and SHALL return `items` plus `next_cursor` (null on the last page).

#### Scenario: Paging tags
- **WHEN** 250 tags exist and a client lists `/api/v1/tags?limit=100`
- **THEN** it receives 100 items and a non-null `next_cursor`, and the third page returns 50 items with `next_cursor` null

### Requirement: Errors use one format
Every error response SHALL be `application/problem+json` (RFC 9457) with `type`, `title`, `status`, a machine-readable `code`, and optional `errors` list of `{pointer, message}`.

#### Scenario: Not found
- **WHEN** a client requests `/api/v1/tags/Does/Not/Exist`
- **THEN** the response is HTTP 404 with `code` `not_found`

### Requirement: The API requires authentication
Except `/healthz`, `/readyz` and `/api/v1/openapi.json`, every request SHALL carry a bearer token. Tokens SHALL have a role: `viewer` (GET only, plus `POST /connectors/{id}/read`), `operator` (viewer plus tag value writes and connector writes), or `admin` (everything). The hub SHALL refuse to start with authentication disabled unless the config sets `hub.auth.allow_anonymous: true`, and SHALL log a warning when it does.

#### Scenario: Missing token
- **WHEN** a request to `/api/v1/tags` has no `Authorization` header and anonymous access is off
- **THEN** the response is HTTP 401 with `code` `unauthorized`

#### Scenario: Insufficient role
- **WHEN** an `operator` token is used to `DELETE /api/v1/connectors/plc1`
- **THEN** the response is HTTP 403 with `code` `forbidden`

### Requirement: Values can be streamed
The API SHALL provide `GET /api/v1/stream` as Server-Sent Events, filtered by `tags` (comma-separated names or prefixes ending in `*`), emitting one event per tag value change and a `connector` event per connector state change.

#### Scenario: Live tag updates
- **WHEN** a client opens `/api/v1/stream?tags=Line1/*` and tag `Line1/Speed` changes
- **THEN** the client receives an event of type `tag` whose data holds the tag name and its value record

### Requirement: Health endpoints
`GET /healthz` SHALL return 200 while the hub process is alive. `GET /readyz` SHALL return 200 only when the hub is connected to the local OPC UA server and every enabled connector is `running` or `degraded`, otherwise 503 with the failing components listed.

#### Scenario: Not ready while connector fails
- **WHEN** an enabled connector is `failed`
- **THEN** `/readyz` returns 503 and lists that connector

### Requirement: Runtime changes can be persisted
Tags, connectors and routes created or changed through the API SHALL survive a hub restart when `hub.persist` is true, by writing them to the hub state file. Objects declared in the startup config SHALL be marked `origin: config` and SHALL NOT be deletable through the API unless persistence is on.

#### Scenario: Restart keeps API-created connector
- **WHEN** `hub.persist` is true, a client creates connector `broker1`, and the hub restarts
- **THEN** `broker1` exists after restart with the same config

#### Scenario: Config-declared object protected
- **WHEN** `hub.persist` is false and a client deletes a connector with `origin` `config`
- **THEN** the response is HTTP 409 with `code` `declared_in_config`
