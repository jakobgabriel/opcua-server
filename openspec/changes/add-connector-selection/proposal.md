# Proposal

Priority: P3 (from the comparison with Kepware, Softing, Ignition and HighByte), extended from choosing
connectors to separating their code.

## Why

Every connector kind was compiled into the one binary. A site that uses only S7 and MQTT still shipped Modbus, ADS and more, with their attack surface. Softing ships one container per protocol family, which keeps images small but multiplies deployments; build-time selection gives the small footprint with one binary. See `openspec/research/2026-12-connectivity-servers.md`.

The connector code should also be separable later: moved to a repository, a licence or a release cycle of its own. That was not possible. All connectors lay in one directory with the core and saw every internal header, `s7plus` used the codec of `s7`, and a new kind had to be entered in eight places in the core (kind table, bridge table, schema list, edge map, CMake sources, resources and fuzz targets, the main schema).

## What Changes

- Each PLC and device connector is a module, `server/connectors/<kind>/`: codec, kind, bridge, `kind.json`, `bridge.json`, unit tests, fuzz targets, emulator and a manifest, `connector.cmake`.
- `server/api` holds the connector API, the only headers a module sees, with a version (`GW_CONNECTOR_API`) that the build compares with the manifest.
- The build generates the registry from the manifests. The core puts the bridge types, their schemas and the kinds an edge can run together from it, in the config schema and the OpenAPI document.
- `OPCUA_CONNECTORS` chooses the modules of the tree, `OPCUA_EXTRA_CONNECTORS` adds directories outside it; the image takes `--build-arg CONNECTORS`.
- A config that uses a kind left out is refused with `connector kind '<kind>' is not in this build`.
- `s7plus` has its own decoder for the elementary S7 types.
- CI checks the boundary in the sources and in the compiled symbols, and builds the server without modules and with a module from outside the tree.

`opcua`, `mqtt`, `sparkplug` and `websocket` stay in the core: edge mode, the fleet and the WebSocket API are built on them.

Not included: loading connectors at run time. It would need a stable binary interface and would load code from disk on a machine network.

## Impact

`server/CMakeLists.txt`, `server/cmake`, `server/api`, `server/connectors`, `gw_modules.c`, `gw_config.c`, `gw_bridges.c`, the edge messages, Dockerfile, CI, the lab's paths to the emulators, docs `connector-modules.md`, `connectors.md`, `development.md`, `architecture.md`, `deployment/docker.md`. No change to configurations, the REST API or the behaviour of a build with all modules.
