# Spec Delta

## Purpose

What happens to a burst of writes is undefined today: each write goes to the PLC in order.

## ADDED Requirements

### Requirement: Write bursts
With `coalesce` on, queued writes to the same non-Boolean address SHALL be replaced by the newest one. Boolean writes SHALL always be sent in order.

#### Scenario: A slider dragged
- **WHEN** an operator sends 100 setpoint writes in 50 ms to a PLC that answers in 20 ms
- **THEN** the PLC receives at most 3 writes and ends with the last value
