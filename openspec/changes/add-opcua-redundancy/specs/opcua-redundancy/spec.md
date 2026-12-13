# Spec Delta

## Purpose

Some sites require a redundant OPC UA server.

## ADDED Requirements

### Requirement: Redundant pair
Two instances configured as a redundant pair SHALL list each other in `ServerRedundancy`, report a `ServiceLevel` that clients can compare, and only the leader SHALL write to devices.

#### Scenario: Fail-over
- **WHEN** the leader instance stops
- **THEN** the other instance becomes leader within the lease time, raises its `ServiceLevel`, and accepts writes
