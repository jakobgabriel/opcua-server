# Proposal

Priority: P2 (from the comparison with Kepware, Softing, Ignition and HighByte).

## Why

Commissioning, factory acceptance tests and dashboard work often happen before the machine exists. Kepware lets a device run simulated. Here a bridge without its PLC only shows bad values. See `openspec/research/2026-12-connectivity-servers.md`.

## What Changes

- `simulate: true` on any connector: it does not connect, accepts every valid address, answers reads with stored values (initial value by type, or `simulate_values`) and stores writes, so write-back round-trips.
- Optional generators per address (`sine`, `ramp`, `counter`, `random`) reuse the server's simulator definitions.
- Simulated connectors are marked as such in status, health objects and the log, so nobody mistakes them for live data.

## Impact

The runtime (`gw_conns.c`) substitutes a generic simulation for the kind's I/O; the kind still validates addresses. Schema, docs.
