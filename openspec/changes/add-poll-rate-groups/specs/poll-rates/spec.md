# Spec Delta

## Purpose

Real machines mix fast, normal and slow values: each point of a PLC bridge is read at its own rate, and a slow group does not hold up a fast one.

## ADDED Requirements

### Requirement: Points poll at their group's rate
A PLC bridge SHALL poll the points of each of its `rates` at that interval, and points without a `rate` at `poll_interval_ms`. A `rate` that is not in `rates` SHALL be refused with 422. The bridge status SHALL give points, polls, errors, overruns and the last duration per rate.

#### Scenario: Three rates
- **WHEN** a bridge has points at 100 ms, 1 s and 10 min
- **THEN** within 3 s they are read about 30 times, 3 times and once

### Requirement: A slow group does not hold up a fast one
The groups slower than the fastest SHALL be read in parts that take about as long as the fastest interval, but at least 100 ms.

#### Scenario: A large slow group
- **WHEN** a slow group takes the device 15 s to answer
- **THEN** the fast group is polled several times a second meanwhile

### Requirement: Written points are read back
After a successful write a polled bridge SHALL read the written point at once, whatever its rate and whether or not a poll is running, and poll the points without a rate.

#### Scenario: A slow setpoint
- **WHEN** a client writes a point that is polled every 10 minutes
- **THEN** the tag has the PLC's value after the write, without a poll of its group

### Requirement: Groups polled on demand
A group with `on_demand` SHALL be polled at its rate only while one of its points is used, and never faster than its configured rate.

#### Scenario: Nobody watches
- **WHEN** an `on_demand` group of 200 points has no subscriber, route or bridge using it
- **THEN** the connector sends no read request for it until an OPC UA client subscribes to one of its points
