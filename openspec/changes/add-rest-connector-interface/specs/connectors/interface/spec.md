# Spec Delta

## Purpose

Defines the one protocol-neutral contract every connector (OPC UA, MQTT, REST and future kinds)
fulfils, so the hub can create, configure, observe and exchange data with any protocol the same way.

## ADDED Requirements

### Requirement: Connector kinds are discovered from a registry
The hub SHALL keep a registry of connector kinds. Each kind SHALL register a unique lowercase identifier, a human-readable title, a version, its capability set and a JSON Schema for its instance configuration. The kinds `opcua`, `mqtt` and `rest` SHALL be registered by default.

#### Scenario: Built-in kinds are listed
- **WHEN** a client calls `GET /api/v1/connector-kinds`
- **THEN** the response contains entries with ids `opcua`, `mqtt` and `rest`, each with `title`, `version`, `capabilities` and `config_schema`

#### Scenario: Unknown kind is rejected
- **WHEN** a client creates a connector with `"kind": "modbus"` and no such kind is registered
- **THEN** the request fails with HTTP 422 and error code `unknown_connector_kind`

### Requirement: Connectors declare their capabilities
Each connector kind SHALL declare which of these capabilities it supports: `read`, `write`, `subscribe`, `publish`, `browse`, `inbound`. The hub SHALL refuse any operation or route that needs a capability the connector's kind does not declare.

#### Scenario: Browse on a kind without browse
- **WHEN** a client calls `GET /api/v1/connectors/{id}/browse` on an `mqtt` connector
- **THEN** the request fails with HTTP 409 and error code `capability_not_supported` naming `browse`

#### Scenario: Route needs write on target
- **WHEN** a route targets a connector address on a connector whose kind does not declare `write` or `publish`
- **THEN** the route is rejected with HTTP 422 and error code `capability_not_supported`

### Requirement: Connector instances are validated against their kind's schema
A connector instance SHALL consist of `id` (unique, `[a-z0-9][a-z0-9-_]{0,62}`), `kind`, `enabled` (default true), optional `description` and a `config` object. The hub SHALL validate `config` against the kind's schema before storing it and SHALL report every violation with its JSON pointer.

#### Scenario: Invalid config
- **WHEN** a client creates an `mqtt` connector whose `config` has no `broker_url`
- **THEN** the request fails with HTTP 422, error code `invalid_config`, and a detail entry whose pointer is `/config/broker_url`

#### Scenario: Duplicate id
- **WHEN** a client creates a connector whose `id` already exists
- **THEN** the request fails with HTTP 409 and error code `already_exists`

### Requirement: Connectors follow a common lifecycle
Every connector SHALL be in exactly one state: `stopped`, `starting`, `running`, `degraded`, `reconnecting` or `failed`. Enabled connectors SHALL start when the hub starts or when they are created; disabled connectors SHALL stay `stopped`. Changing a connector's config SHALL restart it with the new config.

#### Scenario: Enabled connector starts
- **WHEN** an enabled connector is created and its endpoint is reachable
- **THEN** its state moves from `starting` to `running` and the change is visible in `GET /api/v1/connectors/{id}`

#### Scenario: Disable stops the connector
- **WHEN** a client calls `POST /api/v1/connectors/{id}/stop` or sets `enabled` to false
- **THEN** the connector releases its network resources and its state becomes `stopped`

#### Scenario: Config update restarts
- **WHEN** a client replaces a running connector's `config`
- **THEN** the connector passes through `starting` and runs with the new config, and routes bound to it keep their bindings

### Requirement: Connectors reconnect with backoff
When a connector loses its remote endpoint it SHALL enter `reconnecting` and retry with exponential backoff (initial 1 s, factor 2, max 60 s, with jitter, all configurable per instance). A connector that cannot be started because its config is unusable SHALL enter `failed` and not retry.

#### Scenario: Broker goes away and comes back
- **WHEN** a running `mqtt` connector's broker becomes unreachable and is reachable again 10 s later
- **THEN** the connector shows `reconnecting` during the outage and returns to `running` without operator action, and its subscriptions are restored

#### Scenario: Unusable config fails permanently
- **WHEN** an `opcua` connector's `endpoint_url` has an unsupported scheme
- **THEN** the connector state is `failed` with `last_error` describing the cause, and no retries happen

### Requirement: Connectors report health and statistics
Each connector SHALL expose `state`, `since` (timestamp of last state change), `last_error` (message and timestamp, or null), and counters `values_in`, `values_out`, `errors`. Counters SHALL reset only when the hub restarts.

#### Scenario: Status after traffic
- **WHEN** a running `mqtt` connector has received 5 messages that were routed to tags
- **THEN** `GET /api/v1/connectors/{id}/status` reports `values_in` of at least 5 and `state` `running`

### Requirement: Values carry one protocol-neutral shape
Every value exchanged with a connector SHALL be a record with `value` (JSON scalar, array or object), `quality` (`good`, `uncertain` or `bad`), `source_ts` (RFC 3339, from the source when it supplies one) and `server_ts` (RFC 3339, set by the hub on receipt). Connectors SHALL map protocol-specific status codes to these three quality levels.

#### Scenario: OPC UA bad status maps to bad quality
- **WHEN** an `opcua` connector receives a value with status `BadCommunicationError`
- **THEN** the value record has `quality` `bad` and keeps the original code in `status_detail`

#### Scenario: Missing source timestamp
- **WHEN** an `mqtt` payload carries no timestamp
- **THEN** `source_ts` equals `server_ts`

### Requirement: Addresses are strings interpreted by the connector kind
A connector address SHALL be a string written as `<connector-id>:<address>`, where the part after the first colon follows the kind's documented syntax (for example an OPC UA NodeId, an MQTT topic, or an HTTP path with optional JSON pointer). The hub SHALL ask the connector to validate an address before a route using it is accepted.

#### Scenario: Valid address
- **WHEN** a route names source `plc1:ns=3;s=Line1.Speed` and `plc1` is an `opcua` connector
- **THEN** the address is accepted

#### Scenario: Malformed address
- **WHEN** a route names source `plc1:ns=;;` on an `opcua` connector
- **THEN** the route is rejected with HTTP 422 and error code `invalid_address`

### Requirement: Secrets in connector config are write-only
Fields that a kind's schema marks as secret (passwords, tokens, private keys) SHALL be accepted on create and update but SHALL be returned as `"***"` on every read, and SHALL NOT appear in logs.

#### Scenario: Password masked on read
- **WHEN** a client reads an `mqtt` connector created with `"password": "s3cret"`
- **THEN** the response shows `"password": "***"`

#### Scenario: Masked value keeps the secret
- **WHEN** a client updates the connector and sends `"password": "***"`
- **THEN** the stored password stays `s3cret`
