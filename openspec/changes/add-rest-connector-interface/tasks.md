# Tasks

## 1. Server: role-restricted node management (C)

- [x] 1.1 Add optional `role` to `auth.username_password[]` entries and `auth.allow_node_management_all` to `ramp_config.c`/`ramp_config.h` and `config/schema/opcua-ramp.schema.json`; verify existing `config/*.json` still validate with `opcua-ramp validate`
- [x] 1.2 Wrap `allowAddNode`/`allowAddReference`/`allowDeleteNode`/`allowDeleteReference` in `ramp_security.c` to allow only `role: hub` sessions inside `urn:opcua-ramp:hub`; verify with an asyncua test in `ci/` that anonymous AddNodes gets `BadUserAccessDenied` and the hub user succeeds
- [x] 1.3 Document the restriction and escape hatch in `docs/security.md` and `docs/config-reference.md`; verify the documented config snippet passes schema validation

## 2. Hub package scaffolding

- [x] 2.1 Create `hub/` package `opcua-ramp-hub` (pyproject, Python ≥ 3.11, deps FastAPI, uvicorn, pydantic, jsonschema, asyncua, aiomqtt, httpx; ruff + pytest config) and verify `pip install -e hub[dev]` and `pytest hub` (empty) succeed
- [x] 2.2 Add `hub` section to `config/schema/opcua-ramp.schema.json` and a hub config loader with env-var indirection for secrets; verify unit tests load `config/default.json` (no hub) and a new `config/hub.json` example

## 3. Connector interface and runtime

- [x] 3.1 Implement `ValueRecord`, `Capability`, quality mapping helpers and the `Connector` ABC + `ConnectorContext` (design D3); verify unit tests for value/quality/timestamp defaults
- [x] 3.2 Implement the kind registry over entry-point group `opcua_ramp_hub.connectors`; verify a test-only dummy kind registered via entry point is discovered and an unknown kind raises `unknown_connector_kind`
- [x] 3.3 Implement instance validation (id pattern, JSON Schema with JSON-pointer errors) and secret masking/merge for `x-secret` fields; verify tests for `invalid_config`, `already_exists`, `"***"` on read and masked-value-keeps-secret
- [x] 3.4 Implement the runtime lifecycle state machine, backoff reconnection, permanent vs transient errors and counters; verify with the dummy connector that a transient failure goes `reconnecting`→`running` and a permanent one stays `failed`
- [x] 3.5 Write `docs/connectors.md` (contract, lifecycle, address syntax, how to ship a third-party kind); verify the dummy-kind example in the doc is the same code the test uses

## 4. Tag registry and local OPC UA projection

- [x] 4.1 Implement tag model, name validation and datatype coercion; verify unit tests for `invalid_name`, numeric-string coercion and `type_mismatch`
- [x] 4.2 Implement the local-server session (hub user), namespace registration, folder/variable creation, deletion with empty-folder cleanup, and full re-sync at startup (D4); verify an integration test against the real server container that tags appear/disappear as nodes with correct DataType and EngineeringUnits
- [x] 4.3 Implement batched value writes (20 ms tick) and the write-detection subscription with echo suppression (D6); verify integration tests: REST-written value readable by asyncua within 100 ms, asyncua write updates the tag, `access: read` tag returns `BadUserAccessDenied` for non-hub clients
- [x] 4.4 Implement tag history passthrough when `historizing.enabled`; verify integration test returns 3 written values in order

## 5. Routing

- [x] 5.1 Implement route model and validation (endpoint parsing, at-least-one-tag, self-route, capability and address checks, mode selection); verify unit tests for `invalid_route`, `capability_not_supported`, `invalid_address`
- [x] 5.2 Implement the transform pipeline (extract, scale, deadband, min_interval) and per-route task/queue with `forwarded`/`dropped`/`last_error`; verify unit tests for the spec scenarios (extract+scale → 21.5, deadband 10.0/10.6, missing pointer dropped)
- [x] 5.3 Implement origin tracking and no-echo forwarding plus lazy tag creation; verify the bidirectional-binding scenarios with the dummy connector

## 6. Management API

- [x] 6.1 Implement app factory, problem+json errors, bearer-token auth with roles and the anonymous guard; verify API tests for 401, 403 and the refusal to start without auth
- [x] 6.2 Implement `tags`, `connector-kinds`, `connectors` (incl. start/stop/status/browse/read/write) and `routes` endpoints with pagination; verify API tests for each spec scenario, including 207 batch writes and paging 250 tags
- [x] 6.3 Implement `/api/v1/stream` (SSE) and `/healthz`/`/readyz`; verify tests that a tag change produces a `tag` event and a failed connector makes `/readyz` 503
- [x] 6.4 Implement state-file persistence (atomic, debounced) and `origin: config` protection; verify restart test keeps an API-created connector and `declared_in_config` is returned when persistence is off
- [x] 6.5 Verify `/api/v1/openapi.json` validates as OpenAPI 3.1 (openapi-spec-validator in tests) and includes every kind's config schema; write `docs/rest-api.md` with curl examples that the e2e job runs

## 7. Connectors: opcua, mqtt, rest

- [ ] 7.1 Implement `opcua` connector (config/security/auth, NodeId and `nsu=` addresses, read/write, monitored items with deadband, browse, re-subscribe after reconnect) and the built-in `local` connector; verify integration tests against the server container, including restart recovery and reading `nsu=urn:opcua-ramp:demo;s=Sine`
- [ ] 7.2 Implement `mqtt` connector (MQTT 3.1.1/5, TLS, wildcards + `tag_template`, json/raw formats, qos/retain, bounded offline queue); verify integration tests against Mosquitto for fan-in, envelope payloads, retained publish and broker restart
- [ ] 7.3 Implement `rest` connector (base_url/auth/TLS, `METHOD path#pointer` addresses, polling, outbound writes with retries, inbound webhook with `X-Hub-Token`); verify tests with a local test HTTP server for poll+pointer, 503-retry and webhook 202/401

## 8. Packaging, CLI and docs

- [ ] 8.1 Add `docker/Dockerfile.hub` and `compose/compose.hub.yml` (hub depends on server health, internal network, hub user secret); verify `docker compose -f compose/docker-compose.yml -f compose/compose.hub.yml up` and `curl localhost:8080/readyz` returns 200
- [ ] 8.2 Add `opcua-ramp up --hub/--hub-port/--hub-token` to the Python CLI; verify `python/tests/test_cli.py` covers the new flags
- [ ] 8.3 Update README feature matrix/quickstart and `docs/architecture.md` diagram; verify the README quickstart commands run as written

## 9. End-to-end verification

- [ ] 9.1 Extend `ci/e2e.sh` and `.github/workflows/e2e.yml`: start server + hub + Mosquitto, create an MQTT connector and route via REST, publish to MQTT, read the value via OPC UA, write via OPC UA and observe the MQTT publish; verify the workflow passes in CI
- [ ] 9.2 Add a throughput check (1 000 tag changes/s for 30 s via MQTT → tag → OPC UA subscription, no drops); verify it passes on the CI runner and record the numbers in `docs/connectors.md`

## Workflow follow-up

- Review the proposal, specs and design; then run the apply workflow.
- Archive the change after implementation and review so the specs move to `openspec/specs/`.
