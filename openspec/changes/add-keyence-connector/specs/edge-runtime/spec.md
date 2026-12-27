# Spec Delta

## ADDED Requirements

### Requirement: Keyence edges
An edge's PLC SHALL be allowed to be of kind `keyence`. The edge SHALL publish its points with `keyence-to-opcua`, as it does for the other PLC kinds.

#### Scenario: An edge for a KV
- **WHEN** an operator creates edge `cell1` with a `keyence` PLC and three points
- **THEN** the edge config holds a `keyence` connector and a `keyence-to-opcua` bridge with those points
