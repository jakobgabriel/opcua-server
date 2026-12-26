# Tasks

## 1. Runtime
- [x] 1.1 Origin on writes through API, OPC UA, routes, bridges, methods and edge commands
- [x] 1.2 `write_policy` schema (added by the runtime to every device kind) and config checks
- [x] 1.3 Policy check in the connector runtime: mode, allow/deny, methods, limits, max_step, rate,
      verify; again for writes from the offline queue
- [x] 1.4 `refuse_when`: each kind asks its PLC for the state right before a write
- [x] 1.5 Bridges: points the policy forbids are read-only nodes; a changed policy applies live

## 2. Rights
- [x] 2.1 OPC UA: `auth.writes`, `auth.writes_need_encryption`, `write_tags` per user
- [x] 2.2 REST and WebSocket: token scopes for connectors and tag patterns
- [ ] 2.3 A synchronous status for OPC UA writes that a freeze refuses

## 3. Audit, freeze, four-eyes
- [x] 3.1 Audit records, ring buffer, `GET /api/v1/audit/writes`, log lines, optional file
- [ ] 3.2 OPC UA `AuditWriteUpdateEventType` events
- [x] 3.3 Write freeze (REST, persisted, `/healthz`)
- [ ] 3.4 Write freeze in the health nodes
- [x] 3.5 Four-eyes holds (REST)

## 4. Edges
- [x] 4.1 Signed write commands at the central server
- [x] 4.2 Verification at the edge: signature, age, nonce; status and audit of refusals
- [x] 4.3 Local write switch at the edge (`hub.edge.writes`)
- [x] 4.4 Local write policy at the edge, intersected with the central one

## 5. Tests
- [x] 5.1 Unit tests: patterns, limits, steps, rate limiter, state, read-back, audit (`test_writes`)
- [x] 5.2 e2e: each refusal path for API, route, bridge and OPC UA writes; audit contents; freeze
      over a restart; live policy change; queued writes; PLC state of seven kinds
- [x] 5.3 Fuzz the policy config (`fuzz_write_policy`); chaos: policies, freeze and audit
- [x] 5.4 Unit tests and e2e of OPC UA write rights and token scopes
- [x] 5.5 Signed commands: unit tests (every byte changed, expired, replayed, another key, unsigned),
      e2e with commands recorded on the broker, fuzzing of the check, chaos with forged DCMDs
- [x] 5.6 Unit tests, fuzz, chaos and e2e of four-eyes writes
- [x] 5.7 Unit tests, fuzz and e2e of the local policy at the edge

## 6. Docs
- [x] 6.1 `docs/plc-writes.md` ("Writing to PLCs safely") with PLC-side settings per kind
- [x] 6.2 security.md, rest-api.md, bridges.md, edge-fleet.md, connectors.md, connector
      reference, config schema, OpenAPI, CHANGELOG for the first slice
- [x] 6.3 The same for write rights, token scopes and signed edge commands
- [ ] 6.4 The same for the later slices
