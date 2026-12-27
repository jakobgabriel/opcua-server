# Spec Delta

## Purpose

Connectors are modules that can be left out of a build or kept outside the server's repository.

## ADDED Requirements

### Requirement: Kinds chosen at build time
A connector module left out at build time SHALL not be compiled or listed, and a configuration that uses its kind SHALL fail validation naming the missing kind. The kinds `opcua`, `mqtt`, `sparkplug` and `websocket` SHALL be in every build.

#### Scenario: A minimal image
- **WHEN** the image is built with `CONNECTORS=s7`
- **THEN** `/connector-kinds` lists `mqtt`, `opcua`, `s7`, `sparkplug` and `websocket`, and a config with an `ads` connector is refused at start with `connector kind 'ads' is not in this build`

#### Scenario: Schemas say what the build has
- **WHEN** a build does not have the `ads` module
- **THEN** neither its config schema nor its OpenAPI document lists the bridge type `ads-to-opcua` or the edge kind `ads`

### Requirement: Connectors are separate modules
A connector module SHALL use of the server only what `server/api` declares, and no other module. The core SHALL not refer to a module by name. CI SHALL fail on a violation.

#### Scenario: One connector uses another's code
- **WHEN** a source file of `s7plus` includes a header of `s7` or calls one of its functions
- **THEN** the build or `ci/connector_modules.py` fails and names both

### Requirement: Connectors from outside the source tree
The build SHALL accept connector modules from directories outside the source tree without a change to the server's sources.

#### Scenario: A connector in its own repository
- **WHEN** the directory of a module is moved elsewhere and the server is built with `-DOPCUA_EXTRA_CONNECTORS=<that directory>`
- **THEN** the server has the connector, its bridge and their schemas, and the module's unit tests run in that build

#### Scenario: Written for another version of the interface
- **WHEN** the manifest names another `API` than `GW_CONNECTOR_API`
- **THEN** configuring the build fails and names the connector and both versions
