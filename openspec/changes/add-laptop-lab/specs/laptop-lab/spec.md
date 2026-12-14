# Spec Delta

## Purpose

A laptop lab that runs the gateway against simulated PLCs of every supported protocol.

## ADDED Requirements

### Requirement: One command starts the lab
`docker compose up -d --build` in `lab/` SHALL start the gateway, a broker, Node-RED and the
simulated PLCs, with every port published on 127.0.0.1 only.

#### Scenario: Values from every protocol
- **WHEN** the lab has run for a few seconds
- **THEN** the gateway's tags under `Lab/` (S7, S7CommPlus, ADS, FINS, CIP, Modbus), `Sparkplug/` and
  `UNS/` change and are `good`, and `uns/Lab/#` carries them on MQTT

### Requirement: Writes reach the process
A setpoint written through OPC UA or the REST API SHALL change the simulated machine.

#### Scenario: Filler setpoint
- **WHEN** an OPC UA client writes 90.0 to `Lab/filler/Setpoint`
- **THEN** the value lands in DB1 of the S7 PLC, Node-RED reads it back, and `Lab/filler/Speed`
  approaches 90

#### Scenario: Sparkplug write-back
- **WHEN** `Sparkplug/Lab/NodeRED/Mixer/Setpoint/Rpm` is written
- **THEN** Node-RED receives a DCMD and the mixer's `AgitatorRpm` follows

### Requirement: Commands drive the line
Node-RED SHALL take `start`, `stop`, `fault` and `reset` from its buttons and from MQTT `lab/cmd`.

#### Scenario: Stop
- **WHEN** `stop` is published to `lab/cmd`
- **THEN** the `Running` points become false and the speeds go to zero
