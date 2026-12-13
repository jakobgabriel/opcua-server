# Spec Delta

## ADDED Requirements

### Requirement: Edge properties on the machine folder
The central part SHALL give the folder at each registered edge's UNS path read-only OPC UA properties `EdgeId`, `Kind`, `ConfigVersion`, `AppliedVersion`, `State`, `Online`, `PlcState` and `LastSeen`, and `Deployment` when the edge is deployed by the central part, for every `sparkplug-to-opcua` bridge whose name template places edges with `{uns}`.

#### Scenario: Browsing a machine
- **WHEN** a client browses the folder `UNS/Acme/Plant1/Line1/Cell1` of edge `cell1-ads` that runs version 3
- **THEN** it finds the properties `EdgeId = "cell1-ads"`, `Kind = "ads"`, `ConfigVersion = 3`, `AppliedVersion = 3`, `State = "running"` and `Online = true` next to the machine's variables

### Requirement: Properties follow the edge
The properties SHALL be updated when the edge's status, Sparkplug state, registry entry or deployment state changes, and SHALL be removed when the edge is deleted or its folder disappears.

#### Scenario: An edge stops
- **WHEN** the edge's container stops and its NDEATH and offline status arrive
- **THEN** `Online` becomes false and `State` becomes `offline`, and a client subscribed to them is notified

#### Scenario: A new version
- **WHEN** an operator changes the edge's points
- **THEN** `ConfigVersion` shows the new version at once and `AppliedVersion` follows when the edge reports it

#### Scenario: An edge is deleted
- **WHEN** an operator deletes the edge
- **THEN** its properties are removed with its folder

### Requirement: One edge per UNS path
The registry SHALL refuse to give an edge a UNS path that another edge has, with `409 uns_path_in_use`.

#### Scenario: A copied entry
- **WHEN** an operator registers edge `cell1-copy` with the UNS path of `cell1-ads`
- **THEN** the request fails with `409 uns_path_in_use` and nothing is stored
