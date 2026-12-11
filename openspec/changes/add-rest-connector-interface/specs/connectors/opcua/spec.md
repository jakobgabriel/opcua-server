# Spec Delta

## Purpose

Connects the hub as a client to external OPC UA servers so their variables can be browsed, read,
written and subscribed, and mirrored into tags on the local server.

## ADDED Requirements

### Requirement: OPC UA connector configuration
The `opcua` kind SHALL accept `endpoint_url` (`opc.tcp://`), `security_policy` (`None`, `Basic256Sha256`, `Aes128_Sha256_RsaOaep`, `Aes256_Sha256_RsaPss`), `security_mode` (`None`, `Sign`, `SignAndEncrypt`), `auth` (`anonymous`, `username` with `username`/`password` (secret), or `certificate`), optional client certificate/key paths, `session_timeout_ms` and `publishing_interval_ms` (default 500). It SHALL declare capabilities `read`, `write`, `subscribe`, `browse`.

#### Scenario: Secure connection
- **WHEN** an `opcua` connector is configured with `Basic256Sha256`/`SignAndEncrypt` and username auth against a server that trusts the hub's client certificate
- **THEN** the connector reaches `running`

#### Scenario: Untrusted server certificate
- **WHEN** the remote server certificate is not in the hub's trust list and `trust_server_cert` is false
- **THEN** the connector enters `failed` with `last_error` stating the certificate is untrusted

### Requirement: OPC UA addresses are NodeIds
The address part SHALL be an OPC UA NodeId string (`ns=<n>;i=|s=|g=|b=…`) or `nsu=<uri>;…`. Namespace URIs SHALL be resolved after each connect so that index changes on the remote server do not break addresses written with `nsu=`.

#### Scenario: Namespace URI address
- **WHEN** a route uses `plc1:nsu=urn:acme:line;s=Speed` and the remote server assigns that URI index 4
- **THEN** the connector reads `ns=4;s=Speed`

### Requirement: Subscriptions use OPC UA monitored items
For a subscribe-mode route the connector SHALL create a monitored item with the route's sampling interval and deadband (pushed down as an OPC UA DataChangeFilter when supported) and SHALL re-create monitored items after reconnect.

#### Scenario: Reconnect restores monitored items
- **WHEN** the remote server restarts
- **THEN** after the connector returns to `running`, data changes on previously subscribed nodes reach their tags again

### Requirement: Browse returns child references
`GET /connectors/{id}/browse?node=<NodeId>` SHALL return the node's forward hierarchical references, each with NodeId, BrowseName, DisplayName, NodeClass and, for variables, DataType; default `node` SHALL be the Objects folder.

#### Scenario: Browse root
- **WHEN** a client browses a running `opcua` connector without `node`
- **THEN** the response lists the children of `i=85`

### Requirement: The local server is reachable as a connector
The hub SHALL offer a built-in connector with id `local` of kind `opcua` bound to the local server, so routes and direct reads can address any existing local node (demo nodes, simulators, loaded nodesets) as `local:<NodeId>`.

#### Scenario: Read a simulator
- **WHEN** a client posts `{"addresses": ["nsu=urn:opcua-server:demo;s=Sine"]}` to `/api/v1/connectors/local/read`
- **THEN** it receives the current simulator value with quality `good`
