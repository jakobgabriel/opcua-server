# Tasks

## 1. Separation
- [x] 1.1 Connector API in `server/api`, core-only headers for the rest
- [x] 1.2 One directory per connector with manifest, schemas, sources, unit tests, fuzz targets, emulator
- [x] 1.3 `s7plus` without code of `s7`
- [x] 1.4 Registry generated from the manifests; bridge schemas, bridge types and edge kinds put together from the modules
- [x] 1.5 API version checked at configure time

## 2. Selection
- [x] 2.1 `OPCUA_CONNECTORS` and `OPCUA_EXTRA_CONNECTORS`
- [x] 2.2 Validation message for a missing kind
- [x] 2.3 Dockerfile build argument

## 3. Checks and docs
- [x] 3.1 `ci/connector_modules.py` (sources, symbols), `ci/connector_modules.sh` (no modules; one from outside the tree), `ci/connector_schemas.py`; CI
- [x] 3.2 Example module `examples/connector-memory`
- [x] 3.3 Docs, CHANGELOG
