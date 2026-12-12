# Changelog

Notable changes to opcua-server. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project uses
[Semantic Versioning](https://semver.org/) from its first release on.

## [Unreleased]

### Added

- **Runtime nodesets**: upload, replace and delete NodeSet2 documents through `/api/v1/nodesets`
  without a restart; uploads are kept across restarts.
- **Method bindings** (`/api/v1/method-bindings`): implement nodeset methods with a connector
  call, a write to a connector address, or tags in and tags out.
- **Modbus TCP/RTU**: the `modbus` connector kind and the `modbus-to-opcua` bridge, with batched
  polling and write-back.
- **OPC UA Studio** documentation: a guide to the web and desktop client, with a demo video.
- Community files: contributing guide, code of conduct, security policy, issue and pull request
  templates, this changelog.

### Fixed

- `nodeset_files` are loaded: the nodeset loader of open62541 is now detected at build time.
- The OPC UA client connector resolves `nsu=` addresses in namespaces the server added after
  the connection was made.
- The documentation site is deployed on every push to `main`.
- The container test stage contains the repository files the tests validate.

## 2026-12-12: the C gateway

### Added

- The gateway in C, inside the server process: tags, connectors (`opcua`, `mqtt`, `sparkplug`,
  `websocket`, `rest`), routes and bridges in six directions, with write-back, methods, events
  and quality.
- REST API with OpenAPI, WebSocket API, Server-Sent Events, health checks; tokens with `viewer`,
  `operator` and `admin` roles.
- Configuration layers: files, a `conf.d` directory, `OPCUA__*` variables and `--set`; validated
  by a JSON Schema.
- Documentation site, Kubernetes manifests (Kustomize) and a Helm chart.

### Removed

- The Python hub, CLI and examples (replaced by the C gateway).

## 2026-05-15: first version

- open62541 OPC UA server with demo content, Docker image and a Python CLI.
