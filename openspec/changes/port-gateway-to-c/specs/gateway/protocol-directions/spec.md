# Spec Delta

## Purpose

Every protocol the gateway speaks works in both directions: it can bring values, events and
method calls in, and take them out.

## ADDED Requirements

### Requirement: OPC UA in both directions
The gateway SHALL take values in from remote OPC UA servers (`opcua` connector sources, `opcua-to-*` bridges on a remote connector) and from local OPC UA clients (writes to tag nodes), and SHALL send values out to remote servers (`opcua` connector targets, `mqtt-to-opcua` `map` mode) and to local clients (subscriptions on tag nodes).

#### Scenario: Remote OPC UA server as target
- **WHEN** a route has source `tag:Line1/Setpoint` and target `plc1:ns=3;s=Setpoint` on an `opcua` connector
- **THEN** writing the tag writes the remote node

### Requirement: MQTT and Sparkplug B in both directions
MQTT SHALL be inbound through routes and `mqtt-to-opcua` and outbound through routes and `opcua-to-mqtt`. Sparkplug B SHALL be inbound as a host application (`sparkplug-to-opcua`) and outbound as an edge node (`opcua-to-sparkplug`).

#### Scenario: Sparkplug in and out
- **WHEN** a `sparkplug-to-opcua` bridge and an `opcua-to-sparkplug` bridge run on the same broker
- **THEN** a metric of an external edge node appears as an OPC UA node, and a local OPC UA variable appears as a metric of the gateway's edge node

### Requirement: REST and WebSocket in both directions
REST SHALL be inbound by polling and webhooks and outbound by pushing to HTTP endpoints. WebSocket SHALL be inbound and outbound through the `websocket` connector (client and server modes), its bridges and the `/api/v1/ws` API.

#### Scenario: WebSocket round trip
- **WHEN** a WebSocket client sends a value on a channel routed to a tag, and another route publishes that tag to a second channel
- **THEN** the second channel's subscribers receive the value

### Requirement: The direction matrix is documented
`docs/protocols.md` SHALL list every protocol with its inbound and outbound mechanisms, the values, methods and events each carries, and a config example for each direction.

#### Scenario: Reader looks up WebSocket outbound
- **WHEN** a reader opens `docs/protocols.md`
- **THEN** the WebSocket row names the `websocket` connector, `opcua-to-websocket` and `/api/v1/ws`, with an example
