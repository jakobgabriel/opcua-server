# Spec Delta

## Purpose

While a broker is unreachable, the MQTT and Sparkplug connectors keep at most `max_queue` messages in memory; a restart loses them.

## ADDED Requirements

### Requirement: Telemetry survives outages
With `buffer` set, telemetry published while the peer is unreachable SHALL be stored on disk and delivered in order, with its original timestamps, when the peer returns, also after a restart. Writes and commands SHALL never be buffered.

#### Scenario: Broker down and server restart
- **WHEN** the broker is down for 30 s while 300 values are published and the server restarts in between
- **THEN** the broker receives all 300 messages once, in order, with their original timestamps
