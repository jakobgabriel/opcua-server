# Proposal

Priority: P2 (from the comparison with Kepware, Softing, Ignition and HighByte).

## Why

A bridge polls all its points at one rate. Real machines mix fast values (positions, 100 ms), normal ones (1 s) and slow ones (counters, settings, 10 s+). Kepware and Ignition offer per-tag rates or tag groups, and both offer polling driven by who is watching (scan modes, leased groups). Those modes hand the rate to clients, so Kepware added scan floors. See `openspec/research/2026-12-connectivity-servers.md`.

## What Changes

- `rates` on the PLC bridges: named groups (`{"fast": 100, "normal": 1000, "slow": 10000}`); each point names its `rate` (default: the bridge's `poll_interval_ms`). Each group is batched on its own. In `ads-to-opcua`, which does not poll, a rate is the notification cycle.
- A connector answers one read after the other, so the slower groups are read in parts that take about as long as the fastest interval (at least 100 ms); the number of points in a part is learned.
- A written point is read back at once, whatever its rate and also while a poll runs; the points without a rate are polled again as before.
- Polling moves out of the eight polled bridges into the bridge runtime (`gw_bridge_poll.c`); a bridge type only says how to read a point.
- Optional `on_demand: true` per group: the group is polled at its rate only while an OPC UA monitored item, a route or a bridge uses one of its points, otherwise at `idle_ms` (or not at all). The configured rate is a floor: a client asking for faster sampling does not poll faster.
- Status reports per group: points, last poll duration, overruns (a poll that took longer than the rate).

## Impact

The polled bridge modules (each its own), `gw_ua.c` (monitored item callbacks to know what is watched), schema, docs.
