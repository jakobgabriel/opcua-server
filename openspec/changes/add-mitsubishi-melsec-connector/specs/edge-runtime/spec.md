# Spec Delta

## ADDED Requirements

### Requirement: Mitsubishi edges
An edge's PLC SHALL be allowed to be of kind `melsec`. The edge SHALL publish its points with `melsec-to-opcua`, as it does for the other PLC kinds.

#### Scenario: An edge for a Mitsubishi PLC
- **WHEN** an operator creates edge `line2-fx5` with a `melsec` PLC and three points
- **THEN** the edge config holds a `melsec` connector and a `melsec-to-opcua` bridge with those points
