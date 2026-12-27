# Proposal

Priority: P1 (from the comparison with Kepware, Softing, Ignition and HighByte).

## Why

When a PLC refuses part of a batched read, the `s7` connector reads that range address by address, on every poll. One wrong address in a 100,000-tag project then costs extra requests every cycle and slows every other value of that PLC. Kepware's auto-demotion handles unresponsive devices; addresses need the same at a finer grain. See `openspec/research/2026-12-connectivity-servers.md`.

## What Changes

- An address that the PLC refuses (not a timeout, a busy device or a lost connection) is quarantined: polls leave it out for `quarantine_s` (default 60 s, doubling to 1 h while it keeps failing, 0 switches it off), and its value stays `bad` with the reason.
- The connector logs it once per quarantine, and its status has the number of quarantined addresses and the first 20 with reason and time of the next try. (A health node for it belongs to `add-gateway-health-nodes`.)
- A config change, a reconnect, a program change the connector can see (ADS symbol version, a changed `s7plus` catalog, STOP to RUN or another mode change), a successful write, or a good answer to a read that is not a poll ends the quarantine.
- The bookkeeping is one generic hook of the runtime around a kind's read (`gw_quarantine.c`); each kind only marks the values its device refused. Applies to every PLC kind: `s7`, `s7plus`, `ads`, `modbus`, `fins`, `melsec`, `cip`, `pccc`, `bacnet`. Not to `rest`: it reads one URL per route, so a failing one costs the others nothing, and a 404 is often temporary.
- `modbus` also remembers register ranges the device does not have, so its batches do not span them: without that, the neighbours of a quarantined register would be joined across it and refused again.

## Impact

Each polled kind's read path; status counters; docs per protocol page.
