# Proposal

Priority: P2 (from the comparison with Kepware, Softing, Ignition and HighByte).

## Why

What happens to a burst of writes is undefined today: each write goes to the PLC in order. Kepware lets operators choose "write only latest value" (except Booleans, so pushbuttons work) and a duty cycle between writes and reads, and users still trip over it because the behaviour is not visible. See `openspec/research/2026-12-connectivity-servers.md`.

## What Changes

- Per connector `writes: {"coalesce": true|false, "priority": "writes"|"fair"}`.
- With `coalesce`, queued writes to the same address are replaced by the newest, except Booleans and addresses marked as pulses; with `priority: writes`, pending writes go before the next read.
- Status counts `writes_coalesced`. The docs state exactly what a burst does in each setting.

## Impact

`gw_conns.c` (the write queue is in the runtime, shared by all kinds), schema, docs `connectors.md`.
