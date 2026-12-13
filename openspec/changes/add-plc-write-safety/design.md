# Design

## Where the policy is enforced

All PLC writes pass through `gw_conn_write` (API, routes, bridges, edge commands). The policy is
checked there, in the runtime, before the kind's `write`. The kinds stay unchanged and share no
code; the policy is a generic hook like the offline queue. Bridges into OPC UA also check it when
they create a node, so a point the policy forbids is read-only in OPC UA (`BadUserAccessDenied`
up front, not a failed write later).

Order of checks; the first refusal wins and is audited with its reason:

1. write freeze;
2. origin rights (OPC UA user role, token scope);
3. `mode`, then `deny`, then `allow`;
4. value limits (`values`, `min`/`max`, `max_step` against the last read value; no last value →
   `max_step` refuses until the address has been read);
5. `refuse_when` (run state from the kind's status: S7 STOP, Logix PROGRAM or fault, FINS
   PROGRAM or fatal error, ADS not RUN; Modbus has no run state and never matches);
6. rate limits (token bucket per connector, minimum interval per address);
7. four-eyes hold.

Refusals are HTTP 403 (rights, policy, freeze), 422 (limits), 409 (PLC state), 429 (rate) or
202 (held for confirmation); in OPC UA `BadUserAccessDenied`, `BadOutOfRange` or
`BadInvalidState`.

## Config

```json
"write_policy": {
  "mode": "allowlist",
  "allow": ["DB10.*", "Motor*.Setpoint"],
  "deny": ["DB10.DBX0.0"],
  "limits": {
    "Motor*.Setpoint": {"min": 0, "max": 1500, "max_step": 200},
    "Recipe.Mode": {"values": [1, 2, 3], "four_eyes": true}
  },
  "rate": {"per_second": 20, "per_address_ms": 250},
  "refuse_when": ["program", "fault"],
  "verify": true
}
```

Patterns are globs on the address as written (case-insensitive for `cip` and `ads`, whose
names are). An address with a type suffix matches without it too.

## Origin

`gw_write_req` gains `origin` (`{"kind": "api", "name": "<token name>"}`,
`{"kind": "opcua", "user": "<user>", "session": "<id>", "secure": true}`, `route`, `bridge`,
`edge_command`). A route or bridge write triggered by an OPC UA or API write carries the
original origin, so rights apply to the person, not to the route.

## Audit

One record per attempt: time, connector, address, value, previous value (last read, if any),
origin, result (`written`, `refused` with reason, `failed` with the PLC's error, `held`,
`verified`/`mismatch`). Ring buffer (`hub.audit.max_records`, default 10000), JSON log lines,
optional file with rotation (`hub.audit.file`, `max_bytes`, `keep`), and OPC UA
`AuditWriteUpdateEventType` events when `hub.audit.opcua_events` is on. The ring buffer is
paged and filtered like browse; it never blocks a write.

## Signed edge commands

The edge-fleet key already signs configs. For a write the central server adds a metric
`$cmd_sig` to the DCMD: an Ed25519 signature over a canonical text
`<edge id>\n<device>\n<timestamp ms>\n<nonce>\n<metric>=<JSON value>...` (metrics sorted by
name), plus metrics `$cmd_ts` and `$cmd_nonce`. The edge verifies with the public key from its
bootstrap file, refuses a timestamp more than `hub.edge.command_max_age_ms` (default 30000)
away from its clock and a nonce it has seen in that window (bounded set). Refusals are
reported in the edge status and audited at the edge. Clock skew is the main risk: the edge
status reports its offset to the central clock, and the docs require NTP.

The edge's local file may hold `hub.edge.writes: "off"` and a `write_policy`; the effective
policy at the edge is the intersection of local and central: local `deny`, limits and
`refuse_when` always apply, and the central config cannot switch a locally read-only edge to
writable.

## Four-eyes

`POST /connectors/{id}/write` on a four-eyes address returns 202 with `hold_id` and
`expires_at` (default 60 s). `POST /api/v1/writes/holds/{hold_id}/confirm` by a different token
(different `name`) with role `operator` executes it; `.../reject` drops it. The values are not
changed by the confirmation. OPC UA writes to such addresses are refused.

## Alternatives considered

- **Policy inside each kind**: rejected, it would repeat the same code six times and the rule is
  that kinds share no code; a runtime hook is allowed.
- **TLS client certificates on the broker instead of signed commands**: helps, and the docs
  recommend it, but it trusts every client the broker trusts. A signature ties the command to
  the central server.
- **Default to read-only now**: safest, but breaks every running config. Proposed for the next
  major version (open question below).

## Open questions

- Should the default become `allowlist` (read-only until configured) at 1.0?
- Should `refuse_when` default to `["fault"]` for kinds that report faults?
