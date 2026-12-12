# Tasks

## 1. Contract and runtime

- [x] 1.1 Add capabilities `call`, `events`, `history`, optional `Connector.call/history/describe` and runtime wrappers with capability checks and error mapping; verify unit tests with the memory kind (409 for missing capabilities)

## 2. OPC UA implementation

- [x] 2.1 `opcua.call` with parent-object lookup, InputArguments coercion (by name or position), output naming and status mapping; verify integration tests for Add, Echo, type mismatch, missing argument
- [x] 2.2 `events:<NodeId>` subscriptions with field selection and `min_severity`; verify a route from `local:events:i=2253` fills a json tag and the filter drops events
- [x] 2.3 `opcua.history` and `opcua.describe`; verify history of a hub tag node via `local`, 409 for Sine, and descriptions of Add and Sine

## 3. API and docs

- [x] 3.1 Endpoints `/call` (operator), `/events` SSE, `/history`, `/node` (viewer) with OpenAPI; verify API tests incl. 403 for viewer call and SSE event arrival
- [x] 3.2 Feature coverage table and examples in `docs/rest-api.md` and `docs/connectors.md`; verify the curl examples against a running hub
