# Spec Delta

## Purpose

Lets operators add information models and give their methods behaviour while the server runs.

## ADDED Requirements

### Requirement: Configured nodesets load
When open62541 provides `UA_Server_loadNodeset`, the server SHALL load every file in `nodeset_files` before startup and list it in `GET /api/v1/nodesets` with `origin: "config"` and its load status.

#### Scenario: Example nodeset
- **WHEN** the server starts with `nodeset_files` listing `DemoExtensions.NodeSet2.xml`
- **THEN** an OPC UA client reads "Hello from a user-supplied nodeset" from its `Greeting` variable

### Requirement: Runtime upload
`POST /api/v1/nodesets` (admin) SHALL load a NodeSet2 document given as JSON `{id, xml}` or as an XML body with `?id=`. It SHALL refuse a document whose nodes exist already with 409 `node_exists`, a document that is not NodeSet2 with 422 `invalid_nodeset`, and a document the loader rejects with 422 `load_failed`, leaving no nodes of the refused document behind.

#### Scenario: Duplicate upload
- **WHEN** a nodeset with id `a` is loaded and the same document is uploaded as `b`
- **THEN** the request fails with 409 and the title names nodeset `a`

#### Scenario: Persisted upload
- **WHEN** `hub.persist` is on, a nodeset was uploaded and the server restarts
- **THEN** the nodeset is listed as `loaded` again and its nodes exist

### Requirement: Method bindings
`POST /api/v1/method-bindings` (admin) SHALL implement the method node named by `method` with the action `connector_call`, `write` or `tags`. A binding whose method node does not exist SHALL be `unbound` and SHALL bind when a nodeset brings the node; deleting the nodeset SHALL make it `unbound` again.

#### Scenario: Tags action
- **WHEN** method `Scale(value, factor) -> (result, label)` is bound with `inputs: [Calc/Value, Calc/Factor]`, `outputs: [Calc/Result, Calc/Label]` and a client calls `Scale(3, 2)`
- **THEN** `Calc/Value` is 3, `Calc/Factor` is 2 and the outputs are the values of `Calc/Result` and `Calc/Label`

#### Scenario: Connector call
- **WHEN** the method is bound with `connector_call` to `local` and `nsu=urn:opcua-server:demo;s=Add`
- **THEN** calling it with (3, 2) returns 5
