# Tasks

## 1. Loader
- [x] 1.1 CMake: `check_symbol_exists(UA_Server_loadNodeset …)` → `OPCUA_HAVE_NODESETLOADER`; `srv_nodeset_loader_load` per file; config nodesets reported to the gateway
- [x] 1.2 Verify `nodeset_files` load (e2e: a node of `DemoExtensions.NodeSet2.xml` reads over OPC UA)

## 2. Nodesets API
- [x] 2.1 NodeSet2 scanner (namespaces, node ids as `nsu=`, methods with browse/display name and parent; comments, CDATA, entities); unit tests
- [x] 2.2 Load on the server thread with a pre-check for existing nodes and cleanup on failure or partial load
- [x] 2.3 `GET/POST /nodesets`, `GET/PUT/DELETE /nodesets/{id}`, `GET /nodesets/{id}/xml`; JSON or XML bodies; config nodesets read-only
- [x] 2.4 Persistence: files under `<state dir>/nodesets`, restore after the server loop starts

## 3. Method bindings
- [x] 3.1 `gw_ua_bind_method` / `gw_ua_unbind_method` for existing nodes
- [x] 3.2 Argument discovery (HasProperty InputArguments/OutputArguments), output type mapping, states bound/unbound/disabled/error
- [x] 3.3 Actions `connector_call`, `write`, `tags`; status mapping; call counters
- [x] 3.4 API, validation (one binding per method, gateway namespace refused, connector and addresses checked), persistence, refresh on nodeset changes

## 4. Tests and docs
- [x] 4.1 e2e `test_nodesets`: config nodeset, upload, conflicts, rejected document, all three actions, restart, replace, delete/re-upload, unbind
- [x] 4.2 valgrind over `test_nodesets`: nothing definitely lost in the server's code (one leak inside open62541's loader on a rejected document)
- [x] 4.3 `docs/nodesets.md`, `rest-api.md`, `methods.md`, `features.md`, `development.md`, `config-reference.md`, `nodesets/README.md`, README, website sidebar
