# Spec Delta

## Purpose

Carries OPC UA events and alarms to MQTT and Sparkplug, building on `events:<NodeId>` subscriptions
(`add-opcua-feature-parity`).

## ADDED Requirements

### Requirement: Events to MQTT
An `opcua → mqtt` bridge MAY list `events.notifiers` (NodeIds, default none) with optional `fields` and `min_severity`. Each event SHALL be published, not retained, to `<prefix>/<notifier path>/$events` as the event JSON object with QoS `events.qos` (default 1).

#### Scenario: Server events on MQTT
- **WHEN** a bridge with prefix `ua` lists notifier `i=2253` and the server emits an event
- **THEN** a message with that event's `Message`, `Severity` and `Time` is published on `ua/Server/$events`

### Requirement: Events to Sparkplug
An `opcua → sparkplug` bridge MAY list `events.notifiers`. Each notifier SHALL appear in DBIRTH as metric `Events/<notifier name>` (String), and each event SHALL be sent as a DDATA update of that metric holding the event JSON, with the metric timestamp set to the event `Time`.

#### Scenario: Alarm reaches the SCADA host
- **WHEN** a condition on a bridged notifier fires with severity 800
- **THEN** the host receives a DDATA whose `Events/<notifier>` value is JSON with `Severity` 800

### Requirement: Event loss is visible
Events SHALL be queued per bridge, with at most `events.max_queue` (default 1000) held while the broker is unreachable. Events dropped beyond that SHALL be counted in the bridge statistics as `events_dropped`.

#### Scenario: Broker outage
- **WHEN** the broker is down while 1500 events arrive
- **THEN** the first 500 are dropped, `events_dropped` is 500 and the remaining 1000 are published after reconnect
