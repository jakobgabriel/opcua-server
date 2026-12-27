# Spec Delta

## ADDED Requirements

### Requirement: Panasonic edges
An edge's PLC SHALL be allowed to be of kind `panasonic`. The edge SHALL publish its points with `panasonic-to-opcua`, as it does for the other PLC kinds.

#### Scenario: An edge for an FP
- **WHEN** an operator creates edge `feeder1` with a `panasonic` PLC and three points
- **THEN** the edge config holds a `panasonic` connector and a `panasonic-to-opcua` bridge with those points
