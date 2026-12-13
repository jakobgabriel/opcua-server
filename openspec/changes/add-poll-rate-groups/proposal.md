# Proposal

Priority: P2 (from the comparison with Kepware, Softing, Ignition and HighByte).

## Why

A bridge polls all its points at one rate. Real machines mix fast values (positions, 100 ms), normal ones (1 s) and slow ones (counters, settings, 10 s+). Kepware and Ignition offer per-tag rates or tag groups, and both offer polling driven by who is watching (scan modes, leased groups). Those modes hand the rate to clients, so Kepware added scan floors. See `openspec/research/2026-12-connectivity-servers.md`.

## What Changes

- `rates` on polled bridges: named groups (`{"fast": 100, "normal": 1000, "slow": 10000}`); each point names its `rate` (default: the bridge's `poll_interval_ms`). Each group is batched on its own.
- Optional `on_demand: true` per group: the group is polled at its rate only while an OPC UA monitored item, a route or a bridge uses one of its points, otherwise at `idle_ms` (or not at all). The configured rate is a floor: a client asking for faster sampling does not poll faster.
- Status reports per group: points, last poll duration, overruns (a poll that took longer than the rate).

## Impact

The polled bridge modules (each its own), `gw_ua.c` (monitored item callbacks to know what is watched), schema, docs.
