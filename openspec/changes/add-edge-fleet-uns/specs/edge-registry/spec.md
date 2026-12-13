# Spec Delta

## ADDED Requirements

### Requirement: Central registry of edges
The central part SHALL hold the single source of truth for every edge: its id, UNS path, Sparkplug group, connector kind and config, tag table (points), further source and bridge options, and config version. It SHALL persist the registry with one file per edge and serve it at `/api/v1/edges`.

#### Scenario: Adding a PLC
- **WHEN** an operator creates edge `plant1-line3-plc17` with an `s7plus` connector and 500 points
- **THEN** the registry stores it with version 1 and publishes its signed config, retained, on `uns/$edge/plant1-line3-plc17/config`

#### Scenario: Changing one point
- **WHEN** an operator changes one point of that edge
- **THEN** only that edge's file is rewritten and its config is published again with the next version

### Requirement: Rollout state and drift
The central part SHALL show per edge the wanted and applied config version, its state from the status topic, when it was last seen, and whether its Sparkplug BIRTH matches the registry.

#### Scenario: An edge that did not apply
- **WHEN** an edge reports `applied: 41` while the registry wants 42
- **THEN** `GET /api/v1/edges/{id}` shows the edge as not up to date, with the edge's reported reasons

#### Scenario: Drift
- **WHEN** an edge's DBIRTH lacks a metric the registry declares
- **THEN** the edge is flagged as drifted and the missing metric is named
