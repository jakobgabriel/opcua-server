# Spec Delta

## Purpose

Exposes historical data of any node a connector can reach, not only hub tags.

## ADDED Requirements

### Requirement: Historical reads through connectors
A connector kind MAY declare capability `history`. The `opcua` kind SHALL declare it and implement raw history reads. `GET /api/v1/connectors/{id}/history?address=&from=&to=&limit=` (default `limit` 1000, maximum 10000) SHALL return `{"items": [value records]}` in timestamp order, requiring the `viewer` role. A node without history SHALL give 409 `history_unavailable` with the server's status name.

#### Scenario: History of a hub tag node read through the local connector
- **WHEN** tag `Line1/Speed` was written three times and a client reads `/connectors/local/history?address=nsu=urn:opcua-server:hub;s=Line1/Speed`
- **THEN** the three values are returned in timestamp order

#### Scenario: Node without history
- **WHEN** a client reads history of `nsu=urn:opcua-server:demo;s=Sine`, which is not historized
- **THEN** the response is 409 with code `history_unavailable`
