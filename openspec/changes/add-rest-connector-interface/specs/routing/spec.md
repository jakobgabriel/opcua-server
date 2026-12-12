# Spec Delta

## Purpose

Declarative rules that move values between connectors and tags — the glue that turns separate
protocol connections into one data flow through the OPC UA server.

## ADDED Requirements

### Requirement: A route links one source to one target
A route SHALL have `id`, `enabled` (default true), `source` and `target`. Each endpoint SHALL be either `tag:<name>` or `<connector-id>:<address>`. At least one endpoint SHALL be a tag. Optional `create_tag` (default true) SHALL create a missing target tag with a datatype inferred from the first value.

#### Scenario: Connector to tag
- **WHEN** a route has source `broker1:plant/line1/speed` and target `tag:Line1/Speed`
- **THEN** every message on that topic updates tag `Line1/Speed`

#### Scenario: Connector to connector refused
- **WHEN** a route has source `broker1:a/b` and target `plc1:ns=3;s=X`
- **THEN** the route is rejected with HTTP 422 and error code `invalid_route`, and the error suggests going through a tag

### Requirement: Source acquisition mode
For a connector source the route SHALL use `subscribe` when the kind declares it, otherwise `poll` with `poll_interval_ms` (default 1000, min 50). The route MAY set `mode` explicitly; a mode the kind cannot serve SHALL be rejected.

#### Scenario: REST source polls
- **WHEN** a route's source is on a `rest` connector without `mode`
- **THEN** the hub polls the source every 1000 ms

### Requirement: Optional value transforms
A route SHALL support, applied in this order: `extract` (JSON pointer into an object value), `scale` (`value * factor + offset`), `deadband` (absolute or percent; changes smaller than it are dropped), `min_interval_ms` (drop updates faster than this, always forwarding the latest after the interval).

#### Scenario: Extract and scale
- **WHEN** a route has `extract: "/data/temp"`, `scale: {factor: 0.1, offset: 0}` and the source delivers `{"data": {"temp": 215}}`
- **THEN** the target receives `21.5`

#### Scenario: Deadband
- **WHEN** a route has `deadband: {absolute: 0.5}` and the source goes 10.0 → 10.2 → 10.6
- **THEN** the target receives 10.0 and 10.6 only

### Requirement: Route failures are isolated and visible
A failing transform or target write SHALL NOT stop the route or other routes. The route SHALL count `forwarded` and `dropped`, keep `last_error`, and set the target tag's quality to `bad` when the source reports bad quality.

#### Scenario: Transform error
- **WHEN** a route's `extract` pointer does not exist in a payload
- **THEN** that value is dropped, `dropped` increases, `last_error` names the pointer, and the next valid payload is forwarded

### Requirement: Routes do not echo
A value SHALL carry its origin (connector address or `api`). The hub SHALL never forward a value to the connector address it originated from, so a pair of routes `X → tag:A` and `tag:A → X` works as a bidirectional binding without echoing. A route whose source equals its target SHALL be refused.

#### Scenario: Bidirectional binding without echo
- **WHEN** routes `broker1:cmd/start → tag:Start` and `tag:Start → broker1:cmd/start` exist and a message arrives on `cmd/start`
- **THEN** tag `Start` updates and no message is published back to `cmd/start`

#### Scenario: Write from another origin is forwarded
- **WHEN** a client writes tag `Start` through the REST API with the same two routes in place
- **THEN** one message is published to `cmd/start`

#### Scenario: Self route refused
- **WHEN** a route has source `tag:A` and target `tag:A`
- **THEN** creation fails with error code `invalid_route`
