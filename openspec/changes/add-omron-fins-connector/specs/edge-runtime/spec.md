# Spec Delta

## ADDED Requirements

### Requirement: Omron edges
An edge's PLC SHALL be allowed to be of kind `fins`. The edge SHALL publish its points with `fins-to-opcua`, as it does for the other PLC kinds.

#### Scenario: An edge for an Omron PLC
- **WHEN** an operator creates edge `line2-omron` with a `fins` PLC and three points
- **THEN** the edge config holds a `fins` connector and a `fins-to-opcua` bridge with those points
