# Spec Delta

## Purpose

Connects the gateway to WebSocket peers: external WebSocket servers (client mode) and WebSocket
clients that connect to the gateway (server mode), so values flow in and out over WebSocket.

## ADDED Requirements

### Requirement: WebSocket connector configuration
The `websocket` kind SHALL accept `mode` (`client` or `server`, default `client`), `format` (`json` default, or `raw`), `topic_pointer` (default `/topic`), `value_pointer` (default: the envelope rules of the `mqtt` kind) and `max_queue` (default 10000). It SHALL declare `subscribe`, `publish` and `write`, plus `inbound` in server mode.

#### Scenario: Kind is listed
- **WHEN** a client calls `GET /api/v1/connector-kinds/websocket`
- **THEN** the response lists capabilities `subscribe`, `publish`, `write` and the config schema

### Requirement: Client mode settings
In client mode the kind SHALL require `url` (`ws://` or `wss://`) and accept `headers`, `subprotocol`, `auth` (`none`, `bearer` with secret token, `basic` with secret password), TLS options, `on_connect` (JSON messages sent after each connect) and `ping_interval_s` (default 30).

#### Scenario: Client mode without url
- **WHEN** a `websocket` connector in client mode has no `url`
- **THEN** creation fails with code `invalid_config` and pointer `/config/url`

### Requirement: Server mode settings
In server mode the kind SHALL require `inbound_token` (secret) and accept `max_clients` (default 32).

#### Scenario: Server mode without token
- **WHEN** a server-mode connector has no `inbound_token`
- **THEN** creation fails with code `invalid_config` and pointer `/config/inbound_token`

### Requirement: Channels are addresses
The address part SHALL be a channel: `/`-separated levels; source addresses MAY use `+` and `#` like MQTT, target addresses SHALL NOT. An incoming JSON message SHALL be routed to the channel found at `topic_pointer`; with `format: raw`, or when the message has no channel, it SHALL be routed to the channel `""` (address `<id>:`).

#### Scenario: Wildcard source
- **WHEN** a route has source `ws1:plant/+/speed` and the peer sends `{"topic": "plant/l1/speed", "value": 3}`
- **THEN** tag `<target>/l1` receives 3

### Requirement: Outbound messages
A write or publish to a channel SHALL send one text frame `{"topic": <channel>, "value", "quality", "timestamp"}` (or the bare value with `format: raw`). In client mode messages SHALL be queued up to `max_queue` while reconnecting (oldest dropped and counted); in server mode they SHALL be sent to every connected client.

#### Scenario: Broadcast to connected clients
- **WHEN** a server-mode connector has two clients connected and a route publishes tag `A` to channel `line1/a`
- **THEN** both clients receive `{"topic": "line1/a", "value": …}`

### Requirement: Client mode reconnects
In client mode the connector SHALL follow the common lifecycle and backoff, resend its `on_connect` messages after every connect and send WebSocket pings every `ping_interval_s`.

#### Scenario: Server restarts
- **WHEN** the external WebSocket server restarts
- **THEN** the connector shows `reconnecting`, then `running`, and sends its `on_connect` messages again

### Requirement: Server mode accepts authenticated clients
In server mode the gateway SHALL accept WebSocket upgrades at `/api/v1/connectors/{id}/ws` carrying the `inbound_token` as header `X-Hub-Token` or query parameter `token`; others SHALL be refused with HTTP 401. Messages from connected clients SHALL be inbound values.

#### Scenario: Wrong token
- **WHEN** a client opens `/api/v1/connectors/ws-in/ws?token=wrong`
- **THEN** the upgrade is refused with 401
