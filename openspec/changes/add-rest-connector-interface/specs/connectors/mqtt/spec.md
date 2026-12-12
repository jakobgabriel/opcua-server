# Spec Delta

## Purpose

Connects the hub to MQTT brokers so topics can feed tags and tag changes can be published,
e.g. to bridge the OPC UA server into a Unified Namespace.

## ADDED Requirements

### Requirement: MQTT connector configuration
The `mqtt` kind SHALL accept `broker_url` (`mqtt://` or `mqtts://`, port defaulting to 1883/8883), `protocol_version` (`3.1.1` or `5`, default `5`), `client_id` (default generated, stable across restarts), optional `username`/`password` (secret), TLS options (CA file, client cert/key, `insecure_skip_verify` default false), `keepalive_s` (default 30), `clean_start` (default true), `default_qos` (0–2, default 1) and optional last-will. It SHALL declare `subscribe`, `publish` and `write`.

#### Scenario: TLS connection
- **WHEN** a connector uses `mqtts://broker:8883` with a CA file that signed the broker certificate
- **THEN** the connector reaches `running`

### Requirement: MQTT addresses are topics
The address part SHALL be an MQTT topic. Source addresses MAY contain `+` and `#` wildcards; target addresses SHALL NOT. A wildcard source route SHALL map each matching topic to a tag whose name is derived by the route's `tag_template` (default: target tag name + `/` + the wildcard-matched topic levels).

#### Scenario: Wildcard fan-in
- **WHEN** a route has source `broker1:plant/+/speed`, target `tag:Speed` and messages arrive on `plant/l1/speed` and `plant/l2/speed`
- **THEN** tags `Speed/l1` and `Speed/l2` are created and updated

#### Scenario: Wildcard target refused
- **WHEN** a route targets `broker1:plant/#`
- **THEN** creation fails with error code `invalid_address`

### Requirement: Payload formats
The connector SHALL support payload `format` per route: `json` (default; a bare JSON value, or an object from which `value`, `quality` and `timestamp` keys are taken when present), `raw` (UTF-8 string). Sparkplug B is handled by the separate `sparkplug` connector kind, not by this one. On publish with `json`, it SHALL send `{"value": …, "quality": …, "timestamp": …}`.

#### Scenario: Envelope payload
- **WHEN** a message `{"value": 7, "quality": "good", "timestamp": "2026-12-11T10:00:00Z"}` arrives on a routed topic
- **THEN** the tag value is 7 with `source_ts` `2026-12-11T10:00:00Z`

#### Scenario: Non-JSON payload with json format
- **WHEN** a payload `abc` arrives on a route with `format: json`
- **THEN** the value is dropped and counted as an error on the route

### Requirement: Publishing options
Publish targets SHALL honour per-route `qos` and `retain` (default false). The connector SHALL queue up to `max_queue` (default 10000) outgoing messages while `reconnecting` and drop the oldest beyond that, counting drops.

#### Scenario: Retained publish
- **WHEN** a route publishes tag `Line1/Speed` to `plant/l1/speed` with `retain: true`
- **THEN** a client subscribing later to `plant/l1/speed` immediately receives the last value
