# Spec Delta

## ADDED Requirements

### Requirement: Saia edges
An edge's PLC SHALL be allowed to be of kind `saia`. The edge SHALL publish its points with `saia-to-opcua`, as it does for the other PLC kinds.

#### Scenario: An edge for a PCD
- **WHEN** an operator creates edge `hvac1` with a `saia` PLC and three points
- **THEN** the edge config holds a `saia` connector and a `saia-to-opcua` bridge with those points
