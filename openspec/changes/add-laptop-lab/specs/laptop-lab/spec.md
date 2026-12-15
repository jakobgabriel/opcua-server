# Spec Delta

## Purpose

A laptop lab that shows a production line built on the gateway: machine PLCs of several protocols,
a head PLC that controls them, a UNS over OPC UA, and a Leitstand on top.

## ADDED Requirements

### Requirement: One command starts the lab
`docker compose up -d --build` in `lab/` SHALL start the gateway, a broker, the PLCs, the line
simulation and the Leitstand, with every port published on 127.0.0.1 only.

#### Scenario: The UNS is live
- **WHEN** the lab has run for a few seconds
- **THEN** every variable of `lab/line.json` is a `good` tag
  `acme/Werk1/Extrusion/Line3/<Machine>/<Variable>` in OPC UA, and MQTT carries it under the same
  topic

### Requirement: The head PLC is the line's interface
The Leitstand SHALL command the line only through the head PLC (ADS), and the head PLC SHALL
command the machine PLCs only through the UNS.

#### Scenario: Start the line
- **WHEN** the Leitstand writes `Head/Cmd/Start`
- **THEN** the head PLC switches the machines on through their `Cmd/Run` tags, moves through
  Starting to Running, and the line speed ramps to `Head/Set/LineSpeed`

#### Scenario: A setpoint
- **WHEN** `Head/Set/LineSpeed` is written through OPC UA or the REST API
- **THEN** the head PLC writes the new speeds to the extruders, the puller, the lamination and the
  cutter, and `Head/Act/LineSpeed` follows

### Requirement: Faults stop the line
The head PLC SHALL stop the line with an alarm when a machine reports an alarm or its PLC is not
reachable, and SHALL refuse Start and Reset while an alarm is active.

#### Scenario: A machine fault
- **WHEN** a fault is injected into the puller
- **THEN** the head PLC goes to Fault with the puller's alarm, and after the fault is cleared a
  Reset returns it to Stopped

#### Scenario: A PLC switched off
- **WHEN** a machine PLC is switched off
- **THEN** its connector reconnects in the background, the head PLC raises that PLC's connection
  alarm, and the Leitstand shows it; when the PLC is back, the connector recovers on its own

#### Scenario: The head PLC unreachable
- **WHEN** the head PLC is switched off
- **THEN** the Leitstand shows that the head PLC is not reachable and disables its commands
