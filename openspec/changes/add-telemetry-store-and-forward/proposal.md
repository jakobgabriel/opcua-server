# Proposal

Priority: P1 (from the comparison with Kepware, Softing, Ignition and HighByte).

## Why

While a broker is unreachable, the MQTT and Sparkplug connectors keep at most `max_queue` messages in memory; a restart loses them. Softing's suites store and forward to disk; Kepware's MQTT agent drops data when its buffer fills, which is a common complaint. Telemetry should survive outages and restarts. Commands must not: a setpoint replayed later is dangerous, which is why `max_queue` defaults to 0 for writes. See `openspec/research/2026-12-connectivity-servers.md`.

## What Changes

- An optional disk buffer for northbound telemetry of `mqtt` and `sparkplug` connectors and the `opcua-to-mqtt` / `opcua-to-sparkplug` bridges: `buffer: {"dir": ..., "max_bytes": ..., "max_age_s": ...}`.
- Messages are appended while the peer is down and replayed in order with their original source timestamps when it returns, at a configurable rate, before live data (or interleaved, configurable).
- Never buffered: writes, commands, method calls, NCMD/DCMD, `$set`; anything with a target value.
- Bounded by bytes and age; when full, the oldest is dropped and counted (`buffer_dropped`). The buffer survives restarts and tolerates a torn last record.
- Sparkplug: replayed metrics go out as historical (`is_historical`), as the specification requires.

## Impact

New `gw_buffer.[ch]` (append-only segment files), hooks in the two connector kinds and bridges, schema, docs `connectors.md`, `bridges.md`, `sparkplug.md`, `deployment` (a volume for the buffer).
