# Spec Delta

## ADDED Requirements

### Requirement: Unitronics edges
An edge's PLC SHALL be allowed to be of kind `unitronics`. The edge SHALL publish its points with `unitronics-to-opcua`, as it does for the other PLC kinds.

#### Scenario: An edge for a Unitronics PLC
- **WHEN** an operator creates edge `press4` with a `unitronics` PLC and three points
- **THEN** the edge config holds a `unitronics` connector and a `unitronics-to-opcua` bridge with those points
