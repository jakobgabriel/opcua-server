# Proposal

Priority: P3 (from the comparison with Kepware, Softing, Ignition and HighByte).

## Why

PLCs have few connection resources (an S7-1200 has a handful for HMI/PG/OPC). Every gateway instance, every connector to the same PLC and every redundant pair uses one. A refused connection today looks like any other connect failure. See `openspec/research/2026-12-connectivity-servers.md`.

## What Changes

- Docs per protocol: how many connections a connector uses, typical limits per CPU family, and how to see them (TIA Portal connection resources, TwinCAT ADS routes).
- A connect refused for lack of resources is recognised where the protocol says so (S7: connection refused after TCP accept / COTP reject; ADS: route or port errors) and reported as `connection_limit` in status, health and `/readyz`.
- A warning when two connectors point at the same host and port.

## Impact

Connect paths of `s7`, `s7plus`, `ads`, `modbus`; `gw_conns.c` for the duplicate check; docs.
