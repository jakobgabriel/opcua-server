# Spec Delta

## ADDED Requirements

### Requirement: Fleet load test
The project SHALL provide a load generator that simulates a given number of edges with a given number of points each on an MQTT broker, publishes Sparkplug births and data at a given total change rate, and reports for the central part: memory per tag and per edge, CPU, delivered changes per second, latency from publish to an OPC UA data change notification, the time to register the edges and to place their tags, and the time of a browse page.

#### Scenario: 100,000 tags
- **WHEN** `ci/load-fleet.sh` runs 100 edges with 1,000 points each at 10,000 changes per second
- **THEN** it reports the central part's memory, CPU, delivered rate and latency percentiles in JSON and Markdown

### Requirement: Edge footprint
The load generator SHALL measure one real edge process with a PLC of a given number of points: its memory and CPU while it polls and publishes.

#### Scenario: One edge with 1,000 points
- **WHEN** the load test runs an edge with 1,000 Modbus registers
- **THEN** it reports the edge's resident memory and CPU

### Requirement: Sizing guidance
The documentation SHALL state the measured numbers, the machine they were measured on, and how to repeat the measurement.

#### Scenario: Planning a site
- **WHEN** an engineer plans 500 PLCs with 200 tags each
- **THEN** the docs give the central part's measured memory and CPU for a comparable scenario and the command to measure it on their hardware
