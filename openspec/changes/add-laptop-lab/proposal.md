# Proposal

## Why

Trying the gateway needs PLCs. The protocol emulators exist (`server/tests/fixtures`), but only the
tests start them, bound to 127.0.0.1, and nothing produces changing process values. A user who
wants to see S7, S7CommPlus, ADS, FINS, CIP, Modbus, Sparkplug B and MQTT end to end on a laptop
has to assemble that themselves.

## What Changes

- `lab/`: a Docker Compose stack with the gateway, Mosquitto, Node-RED and `plcsim`.
- `plcsim` runs the repository's emulators (S7CommPlus, ADS, FINS, CIP) and a python-snap7 S7
  server in one container, with an HTTP API (`/poke/<device>`, `/state/<device>`) to change and read
  their memory. The emulators take a bind address from `$EMU_HOST` (default 127.0.0.1, as before).
- Node-RED plays a bottling line: a process model writes the machines' values once a second into the
  PLCs, serves the capper as a Modbus TCP server (modbus-serial), is a Sparkplug B edge node (the
  mixer), publishes energy on plain MQTT, reads the setpoints back from the PLCs and takes
  start/stop/fault/reset commands.
- The gateway config connects to every device, bridges all of them into OPC UA under `Lab/`,
  `Sparkplug/` and `UNS/`, and republishes `Lab/` to MQTT under `uns/`.
- Optional OPC UA Studio web app (`--profile studio`), built from a checkout of opcua-studio and
  limited to the lab's gateway.
- Docs page `deployment/laptop-lab.md`.

## Impact

New `lab/` directory; one line in each of the four emulators; docs. No change to the server.
