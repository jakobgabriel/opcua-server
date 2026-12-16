# Spec Delta

## ADDED Requirements

### Requirement: PCCC edges
An edge's PLC SHALL be allowed to be of kind `pccc`. The edge SHALL publish its points with `pccc-to-opcua`, as it does for the other PLC kinds.

#### Scenario: An edge for a MicroLogix
- **WHEN** an operator creates edge `mixer1` with a `pccc` PLC and three points
- **THEN** the edge config holds a `pccc` connector and a `pccc-to-opcua` bridge with those points
