# Spec Delta

## Purpose

Describes a node well enough to use it: its data type and access for reads and writes, and its argument
signature for method calls.

## ADDED Requirements

### Requirement: Node description
For kinds with `browse`, `GET /api/v1/connectors/{id}/node?address=` SHALL return the node's `node_class`, `browse_name`, `display_name`, `description`, and for variables `datatype`, `value_rank`, `access` and `user_access` (lists of `read`, `write`, `history_read`, `history_write`) and `historizing`; for methods `executable` and `input_arguments`/`output_arguments` as `[{name, datatype, value_rank, description}]`.

#### Scenario: Describe a method
- **WHEN** a viewer requests the node `nsu=urn:opcua-server:demo;s=Add` of connector `local`
- **THEN** the response has `node_class` `Method` and `input_arguments` named `a` and `b` of datatype `Double`

#### Scenario: Describe a read-only variable
- **WHEN** a viewer requests `nsu=urn:opcua-server:demo;s=Sine`
- **THEN** `datatype` is `Double` and `user_access` contains `read` but not `write`
