# Spec Delta

## Purpose

Commissioning, factory acceptance tests and dashboard work often happen before the machine exists.

## ADDED Requirements

### Requirement: Simulated connector
A connector with `simulate: true` SHALL not contact its device, SHALL accept every address its kind accepts, and SHALL answer reads with stored or generated values and store writes. Its status SHALL say that it is simulated.

#### Scenario: FAT without the PLC
- **WHEN** an `s7-to-opcua` bridge runs on a connector with `simulate: true`
- **THEN** its OPC UA variables have good values, a write reads back, and the connector status says `simulated`
