# Proposal

## Why

Every PLC and device connector kind can write today: `modbus`, `s7`, `s7plus`, `ads`, `fins`,
`melsec`, `cip`, `pccc` and `bacnet`.
A write reaches a PLC by four paths:

- the REST API (`POST /connectors/{id}/write`, role `operator`);
- a route from a tag to a PLC address, so any OPC UA, REST or WebSocket write to that tag;
- a bridge point with `writable: true`, written from OPC UA;
- an edge's writable point: an OPC UA write at the central server becomes a Sparkplug DCMD.

The protection is coarse:

- **OPC UA writes have no user rights.** Every session that may open the endpoint, anonymous ones
  too when `auth.anonymous` is on, can write every writable tag and bridge point. Only the
  hub's own node management has a role.
- **Connectors have no write limit.** An operator token can write any address of any connector,
  any value the type holds, as often as it likes.
- **Edge commands are not authenticated.** An edge's config is signed (Ed25519), but its DCMDs
  are not: anyone who can publish on the broker can write to every edge's PLC.
- **Writes are not audited.** Who wrote what, and the value before, are not recorded.
- **Nothing stops writes in a hurry.** There is no switch to freeze all writes during an incident.

A PLC write moves a machine. These gaps matter more than for any other data the server handles.

## What Changes

- **Write policy per connector** (`write_policy`, every PLC kind, enforced in the connector
  runtime before the kind sees the write, so every path goes through it):
  - `mode`: `read_only`, `allowlist` or `open`;
  - `allow` and `deny` address patterns;
  - value limits per address pattern: `min`, `max`, `max_step` (largest change from the current
    value), `values` (an enumeration);
  - a rate limit per connector and a minimum interval per address;
  - `refuse_when`: refuse writes while the PLC is in PROGRAM/STOP mode or has a fault, asked
    right before the write;
  - methods that change the device need a `call:<method>` entry;
  - `verify`: read the address back after the write and report a mismatch.
- **Who wrote it.** Every write carries its origin through the runtime: API token name, OPC UA
  user (or `anonymous`), route, bridge or edge command.
- **OPC UA write rights.** `auth.writes` says who may write from OPC UA: `anyone`,
  `authenticated` or `role` (users with role `operator` or `hub`). `auth.writes_need_encryption`
  refuses writes on unencrypted sessions. `write_tags` limits a user to tags by pattern.
- **REST token scopes.** A token can be limited to connectors and tag patterns.
- **Write audit.** Every write attempt, allowed or refused, as a JSON log line (`audit/write`), in
  a ring buffer at `GET /api/v1/audit/writes` (admin), and optionally as OPC UA
  `AuditWriteUpdateEventType` events.
- **Write freeze.** `POST /api/v1/writes/freeze` and `/unfreeze` (admin): every PLC write is
  refused until unfrozen; the state survives a restart (with `hub.persist`) and shows in
  `/healthz` and the health nodes.
- **Four-eyes writes** (optional per address pattern): a write is held until a second, different
  token confirms it within a time limit. Such addresses are not writable from OPC UA.
- **Signed edge commands.** The central server signs each write it sends to an edge (Ed25519,
  the fleet key) over the topic, the payload, a timestamp and a nonce. The edge refuses unsigned,
  forged, expired or replayed commands. The edge's local config can turn writes off or narrow
  the write policy, and the central config cannot widen it.
- **Docs**: a page "Writing to PLCs safely", with the settings on the PLC side for each kind
  (S7 protection levels and PUT/GET, S7-1500 access levels, ADS routes, Logix keyswitch and
  External Access, Omron FINS write protection, Modbus segmentation).

## Impact

- Runtime: `gw_write_policy.c`, `gw_write_guard.c`, `gw_audit.c`, `gw_api_writes.c` (new),
  `gw_conn.h` (hooks of the kinds), `gw_conns.c`,
  `gw_bridges.c`, `gw_ua.c` (write rights), the HTTP API (scopes, audit, freeze),
  `gw_edge.c` and the Sparkplug edge/host path (signed commands). The kinds do not change,
  apart from two hooks: `plc_state` (for `refuse_when`) and `call_writes` (which methods write).
- Config schema (`hub.audit`), OpenAPI. `write_policy` is added to the schema of every device kind
  by the runtime, so the kinds' documents do not repeat it.
- **Delivery in slices.** The first slice has the policy, the audit (REST, log, file) and the
  freeze, the second the OPC UA write rights and token scopes, the third signed edge
  commands, the fourth four-eyes writes and an edge's local policy, the fifth OPC UA audit events and the refusal at once during a freeze; `tasks.md` says what is done.
- **Compatibility.** Defaults keep today's behaviour (no policy: open, `auth.writes: anyone`),
  with a startup warning for each PLC connector without a write policy. The `secure` profile
  defaults to `allowlist` with an empty list (read only) and `auth.writes: role`. Signed edge
  commands need central and edges on the new version; an edge accepts unsigned commands only with
  `hub.edge.accept_unsigned_commands: true`, which is logged as a warning.
- Out of scope: PLC-side user management, CIP Security / S7 TLS certificates beyond what the
  kinds already do, interlocks that depend on other tags' values (that belongs in the PLC).
