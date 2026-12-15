# Proposal

## Why

Trying the gateway needs PLCs, and showing what it is for needs a plant. The protocol emulators
exist (`server/tests/fixtures`), but only the tests start them. Nothing shows how a real line is
built: machine PLCs from several vendors at the bottom, a head PLC that controls them, a UNS that
couples everything, and a control room (Leitstand) on top. A user who wants to see that on a
laptop, or show it to others, has to assemble it themselves.

## What Changes

- `lab/`: a Docker Compose stack: the gateway, Mosquitto, `plcsim`, the line simulation in
  Node-RED, and a Leitstand in a second Node-RED. Every port on 127.0.0.1 only.
- **An extrusion line** in `lab/line.json`.
  - A Beckhoff head PLC (ADS) and eight machine PLCs: two extruders, vacuum tank, cooling bath,
    puller, online lamination, cutter, packaging.
  - The machine PLCs speak S7comm, S7CommPlus, FINS, Modbus TCP and EtherNet/IP.
  - `lab/tools/gen_lab.py` generates the gateway config and both Node-RED flows from it.
- **`plcsim`** serves the non-Modbus PLCs:
  - the repository's emulators and python-snap7 S7 servers;
  - an HTTP API to read and write a PLC by variable name (`/vars/<plc>`) and to switch it off and
    on (`/power/<plc>`).
  - The emulators take a bind address from `$EMU_HOST`. The ADS emulator takes extra symbols
    (`--symbols`), the CIP emulator extra tags (`--tags`).
- **The gateway**:
  - connects to every PLC;
  - bridges each into the UNS `acme/Werk1/Extrusion/Line3/<Machine>/<Variable>`;
  - republishes the UNS to MQTT under the same path.
- **The line simulation** (Node-RED 5):
  - one flow per machine with its physics and faults;
  - serves the two Modbus PLCs;
  - runs the head PLC's program, which reads and commands the machines only through the UNS over
    OPC UA.
- **The Leitstand** (Node-RED 5, Dashboard 2.0) is an OPC UA client of the UNS. It has three
  pages:
  - Leitstand: commands, setpoints, order, alarms and events, written to the head PLC only;
  - line dashboard: KPIs and OEE;
  - simulation: faults, PLC power, roll and blade change.
- Optional OPC UA Studio web app (`--profile studio`).
- Docs page `deployment/laptop-lab.md`.

## Impact

New `lab/` directory; the emulators gain a bind address and the ADS and CIP emulators extra
symbols and tags; docs. No change to the server.
