# Tasks

## 1. Runtime
- [ ] 1.1 Origin on write requests through API, routes, bridges and edge commands
- [ ] 1.2 `write_policy` schema (shared definition in every PLC kind's schema) and config checks
- [ ] 1.3 Policy check in `gw_conn_write`: mode, allow/deny, limits, refuse_when, rate, verify
- [ ] 1.4 Run state from each PLC kind for `refuse_when` (status the kinds already read)
- [ ] 1.5 Bridges: points the policy forbids are read-only nodes

## 2. Rights
- [ ] 2.1 OPC UA: `auth.writes`, `auth.writes_need_encryption`, roles on tags and bridges
- [ ] 2.2 REST: token scopes for connectors and tag patterns

## 3. Audit, freeze, four-eyes
- [ ] 3.1 Audit records, ring buffer, `GET /api/v1/audit/writes`, log lines, optional file
- [ ] 3.2 OPC UA `AuditWriteUpdateEventType` events
- [ ] 3.3 Write freeze (REST, persisted, health node)
- [ ] 3.4 Four-eyes holds (REST)

## 4. Edges
- [ ] 4.1 Signed write commands at the central server
- [ ] 4.2 Verification at the edge: signature, age, nonce; status and audit of refusals
- [ ] 4.3 Local write switch and policy at the edge, intersected with the central one

## 5. Tests
- [ ] 5.1 Unit tests: patterns, limits, rate limiter, canonical command text, signatures
- [ ] 5.2 e2e: each refusal path for API, route, bridge and OPC UA writes; audit contents;
      freeze; four-eyes; forged, unsigned, expired and replayed edge commands
- [ ] 5.3 Fuzz the signed command parser and the policy config; chaos: forged DCMDs

## 6. Docs
- [ ] 6.1 `docs/plc-writes.md` ("Writing to PLCs safely") with PLC-side settings per kind
- [ ] 6.2 security.md, rest-api.md, bridges.md, edge-fleet.md, connector pages, connector
      reference, config schema, OpenAPI, CHANGELOG
