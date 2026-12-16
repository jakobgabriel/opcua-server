# Spec Delta

## ADDED Requirements

### Requirement: BACnet edges
An edge's PLC SHALL be allowed to be of kind `bacnet`. The edge SHALL publish its points with `bacnet-to-opcua`, as it does for the other PLC kinds.

#### Scenario: An edge for a building controller
- **WHEN** an operator creates edge `hall3-ahu` with a `bacnet` PLC and three points
- **THEN** the edge config holds a `bacnet` connector and a `bacnet-to-opcua` bridge with those points
