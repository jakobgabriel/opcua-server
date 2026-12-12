# Spec Delta

## Purpose

The integration gateway (tags, connectors, routes, bridges, REST API) runs inside the C OPC UA
server process: one binary, one language, no OPC UA session between gateway and server.

## ADDED Requirements

### Requirement: One binary serves OPC UA and the gateway
The `opcua-server` binary SHALL serve OPC UA and, when the config has a `hub` section with `enabled` not false, the gateway's HTTP API on `hub.listen` (default `0.0.0.0:8080`). The product SHALL contain no Python code; the gateway SHALL be written in C.

#### Scenario: Gateway starts with the server
- **WHEN** the binary starts with a config whose `hub.listen` is `127.0.0.1:18080`
- **THEN** OPC UA clients can connect on the endpoint port and `GET http://127.0.0.1:18080/healthz` returns 200

#### Scenario: Gateway disabled
- **WHEN** the config has no `hub` section
- **THEN** the binary serves only OPC UA and opens no HTTP port

### Requirement: Config compatibility
The gateway SHALL read the `hub` section of the existing config schema (connectors, tags, routes, bridges, auth tokens, persistence, `write_batch_ms`, `method_timeout_ms`). Settings that only applied to a separate hub process (`hub.server.*` client session) SHALL be ignored with a warning in the log. The binary SHALL validate the whole file against the schema at startup and with `--validate <file>`, reporting every error with its JSON pointer.

#### Scenario: Validate a config file
- **WHEN** `opcua-server --validate config.json` runs on a file whose connector lacks `broker_url`
- **THEN** the process exits non-zero and prints the error with pointer `/hub/connectors/0/config/broker_url`

### Requirement: Tags are nodes without an OPC UA session
The gateway SHALL create, update and delete the nodes of tags in `urn:opcua-server:hub` through the server API in-process, keeping every `tag-registry` requirement (NodeIds, folders, DataTypes, properties, history, access). Writes by OPC UA clients SHALL reach the gateway; the gateway's own writes SHALL NOT be reported back as client writes.

#### Scenario: Client write reaches routes
- **WHEN** an OPC UA client writes a readwrite tag node that a route publishes to MQTT
- **THEN** the MQTT message is published once

### Requirement: Gateway methods are completed in-process
Methods that bridges create on the server (MQTT `commands`, Sparkplug `Rebirth()`) SHALL be asynchronous method nodes completed by the gateway. A call SHALL return the handler's status and outputs, or `BadTimeout` after `hub.method_timeout_ms` (default 15000). The server SHALL NOT expose `Hub/_Calls` or `HubMethodCallEventType`.

#### Scenario: Command call
- **WHEN** an OPC UA client calls an MQTT command method and the device answers on the response topic
- **THEN** the call returns Good with the answer's outputs

### Requirement: Threads do not share mutable state
The gateway SHALL exchange work between the OPC UA server thread, the gateway thread, the HTTP thread and connector threads only through queues, and a slow or blocked connector SHALL NOT delay values of other connectors or OPC UA service calls.

#### Scenario: Blocked REST endpoint
- **WHEN** a `rest` connector's endpoint takes 5 s to answer
- **THEN** values arriving over MQTT reach their tags within 100 ms meanwhile
