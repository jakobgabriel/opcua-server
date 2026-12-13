# Spec Delta

## Purpose

Operators and SCADA systems watch OPC UA, not the REST API.

## ADDED Requirements

### Requirement: Connector health in OPC UA
Each connector SHALL be an object in the OPC UA address space with `State`, `LastError`, `Since`, the value and error counters, a writable `Enabled`, and `DeviceHealth` as in OPC 10000-100. The values SHALL change when the connector's state changes.

#### Scenario: A PLC goes away
- **WHEN** the S7 connector `press1` loses its PLC
- **THEN** an OPC UA client subscribed to `press1/DeviceHealth` receives FAILURE and `State` reads `reconnecting`
