# Proposal

Priority: P2 (from the comparison with Kepware, Softing, Ignition and HighByte).

## Why

What happens to a burst of writes is undefined today: each write goes to the PLC in order. Kepware lets operators choose "write only latest value" (except Booleans, so pushbuttons work) and a duty cycle between writes and reads, and users still trip over it because the behaviour is not visible. See `openspec/research/2026-12-connectivity-servers.md`.

## What Changes

- Per PLC or other device connector `writes: {"coalesce": true|false, "ordered": [patterns], "priority": "writes"|"fair"}`. The defaults (`false`, `fair`) keep today's behaviour. Kinds that publish (`mqtt`, `opcua`, ...) send every value and do not have it.
- With `coalesce`, a newer write drops the waiting one to the same address and goes to the end of the queue: what reaches the PLC is part of what was sent, in the same order, also when an address is spelled in two ways. Never dropped: Booleans, 0 and 1 (the runtime does not know the type at the address), `ordered` addresses, `max_step` addresses, confirmed four-eyes writes.
- Booleans, `ordered` addresses and method calls are barriers: nothing written before them is dropped for something after them, so a recipe is there when its start bit comes.
- With `priority: writes`, waiting writes go before the next read, for at most 1 s per read.
- Status counts `writes_coalesced`; REST answers `superseded: true` and the audit has the result `superseded`. The docs state exactly what a burst does in each setting.

## Impact

`gw_wqueue.c` (new, in the runtime, shared by all kinds), `gw_outbox.c` (the offline queue, moved out of `gw_conns.c`), schema, docs `plc-writes.md`, `connectors.md`.
