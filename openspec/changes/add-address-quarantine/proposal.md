# Proposal

Priority: P1 (from the comparison with Kepware, Softing, Ignition and HighByte).

## Why

When a PLC refuses part of a batched read, the `s7` connector reads that range address by address, on every poll. One wrong address in a 100,000-tag project then costs extra requests every cycle and slows every other value of that PLC. Kepware's auto-demotion handles unresponsive devices; addresses need the same at a finer grain. See `openspec/research/2026-12-connectivity-servers.md`.

## What Changes

- An address that the PLC refuses (not a lost connection) is quarantined: it is left out of the batched reads for `quarantine_s` (default 60 s, doubling to 1 h while it keeps failing), and its value stays `bad` with the reason.
- The connector logs it once per quarantine, and counts quarantined addresses in its status and health object.
- A config change, a PLC program change (symbol version, block change) or a successful write ends the quarantine.
- Applies to the polled kinds: `s7`, `s7plus`, `ads`, `modbus`, `rest` (each in its own module).

## Impact

Each polled kind's read path; status counters; docs per protocol page.
