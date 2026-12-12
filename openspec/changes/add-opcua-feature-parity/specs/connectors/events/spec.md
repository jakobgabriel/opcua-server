# Spec Delta

## Purpose

Makes OPC UA events (including alarms and conditions) available over REST and as route sources, so they can
reach tags, MQTT and other systems.

## ADDED Requirements

### Requirement: Event subscriptions
A connector kind MAY declare capability `events`. For the `opcua` kind, the source address `events:<NodeId>` SHALL subscribe to events notified by that node, and each event SHALL be delivered as a value that is a JSON object with the selected fields (default: `EventId` (base64), `EventType`, `SourceNode`, `SourceName`, `Time`, `ReceiveTime`, `Message`, `Severity`) and `source_ts` equal to `Time`. A route MAY set `fields` to select other `BaseEventType` fields and `min_severity` to filter.

#### Scenario: Server events routed into a tag
- **WHEN** a route has source `local:events:i=2253` and target `tag:Events/Server`
- **THEN** within one event period the tag `Events/Server` (datatype `json`) holds an object with `Message` "Periodic demo event from OPC UA Server" and `Severity` 200

#### Scenario: Severity filter
- **WHEN** the same route sets `min_severity: 500`
- **THEN** no event with lower severity reaches the tag

### Requirement: Event stream endpoint
`GET /api/v1/connectors/{id}/events?node=<NodeId>` SHALL stream events of that node as Server-Sent Events (`event: opcua-event`), requiring the `viewer` role and the `events` capability, until the client disconnects.

#### Scenario: Stream server events
- **WHEN** a viewer opens `/api/v1/connectors/local/events?node=i=2253`
- **THEN** it receives an `opcua-event` within one event period
