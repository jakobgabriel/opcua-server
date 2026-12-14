# Spec Delta

## Purpose

Keeps the gateway running, and its values honest, when peers send broken input or go away.

## ADDED Requirements

### Requirement: No crash on outside input
The server SHALL NOT exit, and SHALL show no AddressSanitizer or UndefinedBehaviorSanitizer report, for any HTTP request, WebSocket frame, MQTT or Sparkplug payload, Modbus response, OPC UA value, NodeSet2 document or configuration document it receives.

#### Scenario: Chaos run
- **WHEN** `ci/chaos.sh` runs against the sanitizer build
- **THEN** `/healthz` answers after every phase, the process exits cleanly on SIGTERM, and no sanitizer report is written

#### Scenario: Empty payload
- **WHEN** a peer publishes an empty MQTT payload or an OPC UA server returns an empty string
- **THEN** the value is processed as an empty string and the server keeps running

### Requirement: Quality on source loss
For a route from a connector to a tag, when the connector becomes `reconnecting`, `failed` or `stopped`, or a poll of the source fails, the server SHALL keep each target tag's last value and source timestamp and set its quality according to the route's `source_loss`: `uncertain` (default) with status `UncertainLastUsableValue`, `bad` with status `BadCommunicationError`, or `keep` unchanged. The next value from the source SHALL be written with its own quality even when a deadband would drop it.

#### Scenario: Broker restart
- **WHEN** a route subscribes `mq:sl/a` into `tag:SL/A`, a value arrived, and the broker stops
- **THEN** `SL/A` has quality `uncertain`, status detail `UncertainLastUsableValue` and the last value
- **WHEN** the broker comes back and the same value is published again
- **THEN** `SL/A` is `good`

#### Scenario: Bad policy
- **WHEN** a poll route has `source_loss: "bad"` and the Modbus device disappears
- **THEN** the tag has quality `bad` and status detail `BadCommunicationError`

### Requirement: PLC connectors survive shop-floor faults
Each PLC connector kind (s7, s7plus, ads, fins, cip, modbus) SHALL notice a lost PLC, keep the
other PLCs running, settle every write, and recover on its own.

#### Scenario: A pulled cable
- **WHEN** the traffic to one PLC stops while its connection stays open
- **THEN** within 6 s its tags are no longer `good`, the other PLCs' tags keep updating, a write to
  it ends applied or failed (never pending or silently lost), and its tags are `good` again within
  12 s of the cable being back

#### Scenario: A PLC leaves RUN or restarts
- **WHEN** a PLC is restarted, switched to STOP/PROGRAM or reports a major fault
- **THEN** the connector reports it, and recovers without a restart of the gateway
