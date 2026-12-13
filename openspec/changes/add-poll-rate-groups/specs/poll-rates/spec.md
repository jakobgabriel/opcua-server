# Spec Delta

## Purpose

A bridge polls all its points at one rate.

## ADDED Requirements

### Requirement: Points poll at their group's rate
A polled bridge SHALL poll each rate group at its own interval. An `on_demand` group SHALL be polled at its rate only while one of its points is used, and never faster than its configured rate.

#### Scenario: Nobody watches
- **WHEN** an `on_demand` group of 200 points has no subscriber, route or bridge using it
- **THEN** the connector sends no read request for it until an OPC UA client subscribes to one of its points
