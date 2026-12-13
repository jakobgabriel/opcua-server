# Spec Delta

## ADDED Requirements

### Requirement: Expanded structure and array points
An `ads-to-opcua` point with `expand: true` SHALL become one typed variable per leaf member of the symbol, named `<point>/<member>/…` with array indexes as path segments, each subscribed with its own device notification. The members SHALL be browsed from the connector after every connect, so that online changes and downloads are followed. A point with `expand` SHALL be refused with `scale` or `offset`, or with a raw `ig=` address.

#### Scenario: A structure becomes typed variables
- **WHEN** a bridge declares `{"name": "M", "address": "GVL.motor", "expand": true}` and `GVL.motor` is an `ST_Motor` with `speed REAL` and `running BOOL`
- **THEN** the variables `M/speed` (Float) and `M/running` (Boolean) appear with the PLC's values

#### Scenario: An array of structures
- **WHEN** a point expands `GVL.motors : ARRAY [1..2] OF ST_Motor`
- **THEN** the variables `Motors/1/speed` … `Motors/2/running` appear

#### Scenario: An online change
- **WHEN** the PLC's symbol version changes
- **THEN** the connector reconnects, the bridge browses the members again, and the members follow the PLC

#### Scenario: Expand with a scale
- **WHEN** a point has `expand: true` and `scale: 2`
- **THEN** the bridge is refused with 422

### Requirement: Misbehaving ADS peers
The `ads` connector SHALL survive PLCs that answer with lying lengths, error codes, unknown invoke ids, corrupted notification streams and symbol tables, truncated, split and duplicated frames, stalls and resets, without memory errors, and SHALL reconnect when the connection breaks, including while it is still starting.

#### Scenario: The connection breaks during the start
- **WHEN** the PLC sends bytes that are not AMS/TCP right behind its answer to the connector's last start request
- **THEN** the connector reconnects and values flow on the new connection
