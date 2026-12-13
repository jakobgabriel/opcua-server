# Spec Delta

## ADDED Requirements

### Requirement: EtherNet/IP edges
An edge's PLC SHALL be allowed to be of kind `cip`. The edge SHALL publish its points with `cip-to-opcua`, as it does for the other PLC kinds.

#### Scenario: An edge for a CompactLogix
- **WHEN** an operator creates edge `line4-logix` with a `cip` PLC and three points
- **THEN** the edge config holds a `cip` connector and a `cip-to-opcua` bridge with those points
