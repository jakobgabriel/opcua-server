# Spec Delta

## Purpose

Softing's edgeAggregator exists because sites have many OPC UA servers (machines, PLCs with built-in servers, other gateways) and IT wants one endpoint.

## ADDED Requirements

### Requirement: Aggregated remote tree
An `opcua-to-opcua` bridge SHALL mirror the selected remote subtrees with values, types and write-back, under NodeIds derived from browse paths that stay the same when the remote server renumbers its namespaces.

#### Scenario: Remote restart
- **WHEN** the remote server restarts and its namespace index changes
- **THEN** the local NodeIds are unchanged and the values resume
