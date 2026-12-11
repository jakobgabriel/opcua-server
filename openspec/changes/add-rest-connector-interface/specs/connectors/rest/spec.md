# Spec Delta

## Purpose

Connects the hub to HTTP/JSON systems: polling or pushing to external REST APIs, and receiving
pushed data through per-connector webhook endpoints.

## ADDED Requirements

### Requirement: REST connector configuration
The `rest` kind SHALL accept optional `base_url` (`http://` or `https://`), default `headers`, `auth` (`none`, `basic` with secret password, `bearer` with secret token, `api_key` with header name and secret value), `timeout_ms` (default 5000), TLS options, and `inbound` (enable webhook, default false, with optional secret `inbound_token`). It SHALL declare `read`, `write` and, when `inbound` is enabled, `inbound`.

#### Scenario: Missing base_url without inbound
- **WHEN** a `rest` connector has neither `base_url` nor `inbound` enabled
- **THEN** creation fails with error code `invalid_config`

### Requirement: REST addresses are method, path and pointer
The address part SHALL be `[METHOD ]<path>[#<json-pointer>]`, where METHOD defaults to `GET` for sources and `POST` for targets, `path` is relative to `base_url`, and the pointer selects the value inside the JSON response.

#### Scenario: Poll with pointer
- **WHEN** a route polls `mes:/api/orders/current#/quantity` and the response is `{"quantity": 120}`
- **THEN** the target tag becomes 120

### Requirement: Outbound writes send a JSON body
For a target address the connector SHALL send the value record as JSON (or only `value` when the route sets `body: value`) and SHALL treat any 2xx as success; other statuses and timeouts SHALL count as errors and be retried up to `retries` times (default 2) with backoff.

#### Scenario: Server error retried
- **WHEN** the target returns 503 twice then 200
- **THEN** the write succeeds and the route's `forwarded` count increases by one

### Requirement: Inbound webhook
When `inbound` is enabled the hub SHALL accept `POST /api/v1/connectors/{id}/inbound/<path>` with a JSON body, authenticated by `inbound_token` (header `X-Hub-Token`) instead of an API token, and SHALL feed it to routes whose source is `<id>:<path>`. Routes from a connector that also has `base_url` poll by default and SHALL set `mode: subscribe` to take webhooks.

#### Scenario: Webhook updates tag
- **WHEN** a client posts `{"value": 3}` to `/api/v1/connectors/mes/inbound/scrap` with the right token and a route maps `mes:/scrap` to `tag:Line1/Scrap`
- **THEN** the response is 202 and tag `Line1/Scrap` becomes 3

#### Scenario: Wrong webhook token
- **WHEN** the token is missing or wrong
- **THEN** the response is 401 and no tag changes
