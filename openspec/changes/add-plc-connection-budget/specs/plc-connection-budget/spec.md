# Spec Delta

## Purpose

PLCs have few connection resources (an S7-1200 has a handful for HMI/PG/OPC).

## ADDED Requirements

### Requirement: Connection limits are named
When a device refuses a connection for lack of connection resources, the connector SHALL report `connection_limit` in its status, and two connectors to the same host and port SHALL produce a warning.

#### Scenario: A full S7-1200
- **WHEN** an S7-1200 accepts TCP but rejects the session because its connections are used up
- **THEN** the connector's status says `connection_limit` instead of a generic connect error
