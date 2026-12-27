# Design

## Where the policy is enforced

Every write and method call on a connector passes `gw_conn_run` (API, routes, bridges, edge
commands, gateway methods). For kinds with `.device = true` the runtime puts `gw_write_guard.c` in
front of the kind. The kinds share no code; the guard is a generic hook like the offline queue.
Bridges into OPC UA also ask the policy when they create a node, so a point the policy forbids is
read-only in OPC UA (`BadUserAccessDenied` up front, not a failed write later).

Order of checks; the first refusal wins and is audited with its reason.

On the gateway thread, when the write is accepted:

1. write freeze;
2. token scope (the rights of OPC UA users are checked before, see below);
3. `mode`, then `deny`, then `allow`;
4. value limits (`values`, `min`/`max`);
5. rate limits (token bucket per connector, minimum interval per address);
6. four-eyes hold - later slice.

On the connector's I/O thread, right before the write:

7. write freeze again (the write may have waited behind slow reads);
8. `refuse_when`: the kind asks the PLC for its state now (`plc_state`). The state the kind saw at
   its last read is not used: it can be arbitrarily old, and a connector nobody reads from never
   refreshes it. No answer: nothing is written (502);
9. `max_step` against the present value, read now for the same reason. Unreadable: nothing is
   written (502);
10. after the write, with `verify`: read back and compare (REAL rounding and string padding do not
    count as a difference).

Writes from the offline queue pass 1 to 4 again when they are sent.

Refusals are HTTP 403 (rights, policy, freeze), 422 (limits), 409 (PLC state), 429 (rate) or
202 (held for confirmation).

**OPC UA clients.** Client writes are applied asynchronously: the server has answered Good before
the gateway sees the value. So a refused value, a freeze or a route to a forbidden address does not
reach the client as a status; the bridge point goes back to the PLC's value.

## Config

```json
"write_policy": {
  "mode": "allowlist",
  "allow": ["DB10.DBD0:real", "Motor*.Setpoint", "call:set_clock"],
  "deny": ["DB10.DBX0.0"],
  "limits": {
    "Motor*.Setpoint": {"min": 0, "max": 1500, "max_step": 200},
    "Recipe.Mode": {"values": [1, 2, 3]}
  },
  "rate": {"per_second": 20, "per_address_ms": 250},
  "refuse_when": ["program", "fault"],
  "verify": true
}
```

- `mode` is required when there is a policy; no policy means open, as before.
- Patterns know `*` and `?` only and ignore case for every kind. `[` is literal, since addresses
  have array indexes. They match the address as written, type suffix included: guessing at
  equivalent spellings would suggest a protection that overlapping addresses defeat anyway. The docs
  say that only an allowlist with exact addresses is a boundary.
- Members of a structure written as an object are checked under `<address>.<member>`.
- Methods that change the device need `call:<method>` in `allow`, in every mode; `*` does not cover
  them. `refuse_when` does not apply to them, so that a stopped PLC can be started.
- `refuse_when` is only in the schema of kinds that report a state, so it cannot be set in vain.
- A changed policy is applied without a reconnect; bridges with points it affects are rebuilt.

## Origin

`gw_value.by` carries who wrote a value as `<kind>:<name>`: `api:<token>`, `opcua:<user>` (or
`anonymous`), `connector:<id>:<address>`, `method:<id>`, `bridge:<id>`. It stays with the value
through tags, routes and bridges, so the audit names the person, not the route; `via` names the
route or bridge. A write through the built-in `local` connector comes back as a client write of the
gateway's own user; a short-lived map keeps who made it. open62541 1.4 does not pass the session to
asynchronous methods, so a method call is known by its method only.

## Rights

**OPC UA.** The rights of a session are worked out once, in the access control's `activateSession`
(user, role, security mode of the endpoint), and looked up in `getUserAccessLevel` and
`getUserExecutable`. So the client gets the status at once and sees the node as read-only. Methods
are included, since a method can write to a device; those of namespace 0 are not. `write_tags` is on
the user rather than `write_roles` on tags and bridges: there are only two roles, and "this panel may
write this line" is one entry in one place. The library asks the same hook for a read of
`UserAccessLevel` and for a write, so these refusals cannot be told apart and are not audited.

**REST.** Scopes are checked for tags in the API and for connectors in the guard, by the token named
in `gw_value.by`, so that they also hold for values that come through a route or bridge.

## Audit

One record per attempt: time, connector, address, value, previous value (when it was read),
read-back, origin, via and result (`written`, `verified`, `queued`, `refused`, `failed`,
`mismatch`), with code and message. Ring buffer (`hub.audit.max_records`, default 10000), log lines
(`hub.audit.log`, at most 20 per second) and an optional file with rotation (`file`, `max_bytes`,
`keep`), written on a thread of its own so that a slow disk does not hold up a write; what it cannot
take is counted. A file that cannot be opened stops the start. The ring is paged and filtered by
sequence number. `hub.audit.opcua_events` also sends
OPC UA `AuditWriteUpdateEventType` events of the Server object, at most 50 per second. It is off by default:
open62541 lets every session subscribe, so anybody who may connect sees who writes what.

## Signed edge commands

The edge-fleet key already signs configs. The central server appends one metric, `$cmd_sig`, to a
DCMD or NCMD for a registered edge: `v1:<time ms>:<nonce>:<Ed25519 signature>`. The signature is over
a purpose line, the topic (group, edge, device), time and nonce, and **the exact payload bytes before
the metric**. The metric has a fixed length and is always last, so the edge cuts it off and checks the
bytes it received. A canonical text of names and values was the first idea; it needs both sides to
print every datatype alike (float32, 64-bit integers), and a difference would refuse a good command
or, worse, let two payloads share a signature.

The edge checks form, time (`hub.edge.command_max_age_ms`, default 30000), "not before this edge
started" and nonce before the signature, because anybody on the broker can send. Nonces are kept in
two generations of twice the maximum age; only correctly signed commands add one. They are not kept
over a restart, hence the start-time rule; what remains is a command signed by a central clock running
ahead of the edge's, replayed right after an edge restart, within that offset.

A rebirth request writes nothing and stays open to every Sparkplug host. Commands to nodes outside
the registry are not signed. Old edges ignore the extra metric; new edges refuse an old central
server, hence "central first" and `accept_unsigned_commands`.

Refusals are counted and reported once per second (log, audit, status), so a flood of forged commands
cannot push everything else out of the audit. The status has the offset between the clocks.

`hub.edge.writes: "off"` replaces the write policy of the edge's PLC connector with read-only before
it is built, so the points are read-only nodes and nothing gets through by another way.
`hub.edge.write_policy` is intersected with the central one. Two allowlists of patterns cannot be
written as one, so a policy can have a second layer, `also`: every question to the policy is asked to
both, and the stricter answer counts (smallest step and rate, longest pause, either `verify`,
`refuse_when` or `four_eyes`). The edge puts its own policy there while it builds the connector, over
anything the central document has under that name, however often it has it.

## Four-eyes

`POST /connectors/{id}/write` on a four-eyes address returns 202 with `hold_id` and `expires_at`
(`confirm_within_s` of the policy, default 60 s). `POST /api/v1/writes/holds/{hold_id}/confirm` by a
different token (different `name`) with role `operator` and the connector in its scopes executes it;
`.../reject` drops it, one's own too. The value is not changed by the confirmation.

The holds are a module of their own (`gw_write_holds.c`): in memory, at most 200, 20 per token, with a
random id and a timer each. The guard decides: a write that needs a second person is put on hold only
when the caller said that it can answer so (the REST write); from everywhere else, and from the offline
queue, it is refused with `needs_confirmation`. A confirmed write runs through the whole guard again,
with the scopes of both tokens, and is never queued offline. The confirmation is used up whatever
comes of it, so nothing is written twice. A hold remembers the instance of the connector: one made
anew under the same id is another. Bridge points of such an address are read-only nodes, so an OPC UA
client is told at once. A limit on `call:` with `four_eyes` is a config error rather than ignored.

## Alternatives considered

- **Policy inside each kind**: rejected, it would repeat the same code nine times and the rule is
  that kinds share no code; a runtime hook is allowed.
- **TLS client certificates on the broker instead of signed commands**: helps, and the docs
  recommend it, but it trusts every client the broker trusts. A signature ties the command to
  the central server.
- **Default to read-only now**: safest, but breaks every running config. Proposed for the next
  major version (open question below).

## Open questions

- Should the default become `allowlist` (read-only until configured) at 1.0?
- Should `refuse_when` default to `["fault"]` for kinds that report faults?
