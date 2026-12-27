# Laptop lab

The laptop lab is a plastics extrusion line on your own machine. It starts with one command. It
shows how a control room (Leitstand) runs a line through a head PLC, and how every machine below
it is connected through opcua-server to a Unified Namespace (UNS).

- **The bottom layer is nine PLCs in six protocols.** The machines' PLCs come from Siemens,
  Omron, WAGO, Schneider and Allen-Bradley, as they do on a real line.
- **The head PLC is a Beckhoff CX5140 (ADS).** It is the line's single interface. You read the
  line's state and give its commands there. It then commands the machine PLCs.
- **opcua-server couples everything.** Every PLC variable becomes a tag of the UNS
  `acme/Werk1/Extrusion/Line3` in OPC UA, and from there goes to MQTT. Upward (data) and downward
  (commands) traffic both pass through it. No PLC talks to another directly.
- **Node-RED simulates the machines.** One flow tab per machine: extruders, vacuum tank, cooling
  bath, puller, online lamination (*Online-Kaschierung*), cutter and packaging. A further tab
  holds the head PLC's program.
- **A second Node-RED is the Leitstand and the line dashboard.** It is a mock-up of a control
  room that works: it commands the head PLC and shows what goes on on the line.

```text
 ┌─ Leitstand (Node-RED Dashboard 2.0, :1881/dashboard) ───────────────────────────────────────┐
 │ Leitstand: start / stop / reset, setpoints, order, alarms, events   Line dashboard: KPIs, OEE│
 └──────────────▲ reads the UNS ─────────────────────────────── writes Head/Cmd, Head/Set ▼────┘
                │                          OPC UA                                         │
 ┌──────────────┴─ opcua-server: UNS acme/Werk1/Extrusion/Line3/<Machine>/<Variable> ─────▼────┐
 │ OPC UA :4840   REST/WebSocket :8080   →  MQTT acme/Werk1/Extrusion/Line3/#  (mosquitto)     │
 │ connectors: ads  s7  s7plus  fins  modbus  cip      one bridge <plc>-uns per PLC            │
 └──▲──────────────▲──────────────────────────────────────────────────────────────▲───────────┘
    │ ADS          │ S7comm, S7CommPlus, FINS, Modbus TCP, EtherNet/IP              │ OPC UA
 ┌──┴───────────────────────────┐                                      ┌─────────┴────────────┐
 │ Head PLC  Beckhoff CX5140    │  its program (Node-RED "Head PLC"):  │ reads machine states │
 │ GVL_Line.*  ADS :48898       │  sequence, interlocks, ramps, KPIs ──│ writes machine Cmd/  │
 └──────────────────────────────┘                                      │ Set via the UNS      │
 ┌── machine PLCs ──────────────────────────────────────────────────────────────────────────────┐
 │ Extruder1 S7-1500 :102 │ Extruder2 S7-1200 G2 :1102 │ VacuumTank Omron NX1P2 :9600            │
 │ CoolingBath WAGO PFC200 :5020 │ Puller CompactLogix :44818 │ Lamination Modicon M241 :5021    │
 │ Cutter Micro850 :44819 │ Packaging S7-1200 :1020                                               │
 └──▲───────────────────────────────────────────────────────────────────────────────────────────┘
    │ the machines' I/O: Node-RED reads Cmd/Set and writes Act/State, every 500 ms
 ┌──┴── Node-RED (:1880): one flow per machine, physics and faults ─────────────────────────────┐
 └──────────────────────────────────────────────────────────────────────────────────────────────┘
```

Everything is in [`lab/`](https://github.com/jakobgabriel/opcua-server/tree/main/lab):

| Path | What |
|---|---|
| `lab/line.json` | The line: each PLC, its protocol, address, and variables. Everything else is generated from it. |
| `lab/docker-compose.yml` | The services. Every port is published on `127.0.0.1` only. |
| `lab/config/gateway.json` | Generated: the gateway's connectors, one bridge per PLC into the UNS, and the UNS to MQTT. |
| `lab/plcsim/` | The PLC container: the repository's protocol emulators (`server/connectors/*/tests`) and S7 servers. |
| `lab/nodered/` | The line simulation: the machine programs (`src/`), the head PLC's program, the Modbus PLCs. |
| `lab/leitstand/` | The Leitstand and the line dashboard (`src/*.vue`), and their logic (`src/*.js`). |
| `lab/tools/gen_lab.py` | Writes `gateway.json` and both `flows.json` from `line.json` and `src/`. |

## Start it

You need Docker with Compose v2: Docker Desktop on macOS or Windows, or Docker Engine on Linux.
Give it about 4 GB of memory. The first build compiles the server and takes a few minutes.

```bash
git clone https://github.com/jakobgabriel/opcua-server.git
cd opcua-server/lab
docker compose up -d --build
docker compose ps          # all services "running", plcsim, nodered and leitstand "healthy"
```

Then open:

| What | Where |
|---|---|
| **Leitstand** (start here) | <http://localhost:1881/dashboard/leitstand> |
| Line dashboard | <http://localhost:1881/dashboard/insights> |
| Simulation: faults, PLC power | <http://localhost:1881/dashboard/simulation> |
| Node-RED: the machines and the head PLC's program | <http://localhost:1880> |
| Gateway API docs (try every call) | <http://localhost:8080/api/v1/docs> with the token `lab-admin-token` |
| OPC UA | `opc.tcp://localhost:4840`, anonymous, or `operator` / `operator` |
| MQTT | `localhost:1883`, e.g. in MQTT Explorer: `acme/#` |
| plcsim API | <http://localhost:8090/vars/Puller> (any PLC name of `line.json`) |
| OPC UA Studio (optional) | <http://localhost:8088>, see [With OPC UA Studio](#with-opc-ua-studio) |

## The line

A profile line: two extruders melt the plastic, the vacuum tank calibrates the profile, the
cooling bath cools it, and the puller draws it through at line speed. The online lamination puts a
foil on it, the flying saw cuts it to length, and packaging bundles the pieces.

| Machine | PLC | Protocol, connector | Address examples |
|---|---|---|---|
| **Head** (line controller) | Beckhoff CX5140, TwinCAT 3 | ADS, `head` | `GVL_Line.cmdStart`, `GVL_Line.spLineSpeed`, `GVL_Line.stateText` |
| Extruder1 (main extruder) | Siemens S7-1500 | S7comm PUT/GET, `extruder1` | `DB1.DBX0.0`, `DB1.DBD2`, barrel zones `DB1.DBD24`… |
| Extruder2 (co-extruder) | Siemens S7-1200 G2 | S7CommPlus, `extruder2` | `"Motor_DB".enabled`, `"Data".setpoint` |
| VacuumTank | Omron NX1P2 | FINS/TCP, `vacuumtank` | `CIO0.00`, `D100` (REAL) |
| CoolingBath | WAGO PFC200 | Modbus TCP, `coolingbath` | `coil/0`, `hr/0` (× 0.1) |
| Puller | Allen-Bradley CompactLogix 5380 | EtherNet/IP, `puller` | `Cmd_Run`, `Set_Speed`, `Act_Length` |
| Lamination | Schneider Modicon M241 | Modbus TCP, `lamination` | `coil/0`, `hr/0`, `hr/1` (× 0.01) |
| Cutter (flying saw) | Allen-Bradley Micro850 | EtherNet/IP, `cutter` | `Set_CutLength`, `Cnt_Cuts` |
| Packaging | Siemens S7-1200 | S7comm PUT/GET, `packaging` | `DB1.DBW2`, `DB1.DBD12` |

Each PLC has the same parts: `Cmd/Run`, setpoints `Set/…`, a `State` (0 off, 1 starting,
2 running, 3 fault), actual values `Act/…`, counters and an `AlarmCode`. The full list, with
types, units and addresses, is `lab/line.json`.

### The UNS

Every variable is a tag `acme/Werk1/Extrusion/Line3/<Machine>/<Variable>`, 93 in all. In OPC UA
they are under `Objects/Hub/acme/Werk1/Extrusion/Line3`, with NodeIds
`nsu=urn:opcua-server:hub;s=acme/Werk1/Extrusion/Line3/Puller/Act/Speed`. On MQTT the
`uns-to-mqtt` bridge publishes the same path as topics (JSON, retained, with `$meta`). The REST
API has them under `/api/v1/tags/acme/Werk1/Extrusion/Line3/...`.

The tags are made by one bridge per PLC (`ads-to-opcua`, `s7-to-opcua`, … `-to-opcua`). The
bridge gives each point its name, type, unit, scale and whether it is writable. Writing a writable
tag writes the PLC.

### The head PLC

The head PLC is the only interface of the line upward. The Leitstand (or any other system: MES,
SCADA, a script) reads `Head/State/…`, `Head/Act/…`, `Head/Count/…`, `Head/Alarm/…` and writes
`Head/Cmd/Start|Stop|Reset`, `Head/Set/…` and `Head/Order/…`. It never writes a machine PLC
directly.

Its program, in the Node-RED tab *Head PLC*, runs every 500 ms:

1. **Reads its own variables** (the commands and setpoints that came in over ADS) and every
   machine's state from the UNS over OPC UA.
2. **Supervises.** These raise an alarm and stop the line (state *Fault*):
   - the UNS unreachable: 900;
   - a machine PLC without connection (its tags not `good`): 801–808;
   - a machine's own alarm, its `AlarmCode` (101, 201, …);
   - a start-up longer than 180 s: 950.
3. **Runs the sequence.**
   - *Stopped* → *Starting*: heat the extruders, pull the vacuum, start the cooling bath.
   - *Running*: line speed ramps up, +0.5 m/min per second; the downstream machines follow.
   - *Stopping* → *Stopped*.
   - Start and Reset are refused while an alarm is active.
   - A command bit is cleared once the program has seen it.
4. **Commands the machines** by writing their `Cmd/Run` and `Set/…` tags in the UNS.
   - Screw speed follows line speed; the co-extruder follows the main extruder by `Set/CoexRatio`.
   - Puller, lamination and cutter run at line speed; packaging uses `Set/PiecesPerBundle`.
5. **Writes the line's values back into itself**: state and text, actual line speed, output
   (kg/h), meter weight, power, good and scrap pieces, order progress, alarm. The order stops the
   line when its quantity is done.

So the coupling runs both ways through opcua-server:

- **Commands, downward**: Leitstand → OPC UA → ADS → head PLC → OPC UA → S7/FINS/Modbus/CIP →
  machine PLC.
- **Data, upward**: the same path in reverse.

### The Leitstand and the dashboard

The second Node-RED (port 1881) is an OPC UA client of the UNS like any other system. It has
three pages:

- **Leitstand**: the line state, the active alarm, and a card per machine with its PLC, protocol,
  state, connection and main values.
  - *Start*, *Stop* and *Reset* write `Head/Cmd/…`.
  - The setpoint panel writes line speed, melt temperature, cut length, co-extrusion ratio,
    pieces per bundle and the order to `Head/Set/…` and `Head/Order/…`.
  - An event log lists state changes, alarms and lost or returned PLC connections.
  - If the head PLC itself is unreachable, the page says so and disables the commands.
- **Line dashboard**: tiles for state, line speed, output, meter weight, power, specific energy,
  OEE, good and scrap pieces and the order. It also has:
  - charts of line speed, barrel temperatures and the process values;
  - OEE as availability × performance × quality;
  - a table of all nine PLCs with protocol, connection and alarm.
- **Simulation**: changes the simulated machines, not the control.
  - Inject or clear each machine's faults.
  - Switch a PLC off and on.
  - Put a new foil roll on the lamination, or a new blade in the saw.

## Things to try

**Run the line.** Open the Leitstand and click **Start**.

1. The head PLC moves to *Starting* and switches the machines on.
2. After about 30–60 s the extruders are hot and the vacuum is up, and it moves to *Running*.
3. Line speed ramps up to 8 m/min. The output settles near 140 kg/h, and the saw cuts 1.5 m
   pieces that packaging bundles by ten.

**Change a setpoint.** Set line speed to 10 m/min and click *Send setpoints to the head PLC*.
The head PLC ramps up, and the extruders' screw speed, the puller and the saw follow. The same
write from the API or any OPC UA client:

```bash
HUB=http://localhost:8080/api/v1; AUTH="Authorization: Bearer lab-admin-token"
L=acme/Werk1/Extrusion/Line3
curl -s -X PUT $HUB/tags/$L/Head/Set/LineSpeed/value -H "$AUTH" -H 'Content-Type: application/json' -d '{"value": 10}'
curl -s -X PUT $HUB/tags/$L/Head/Cmd/Start/value -H "$AUTH" -H 'Content-Type: application/json' -d '{"value": true}'
curl -s $HUB/tags/$L/Head/State/Text/value -H "$AUTH"
```

OPC UA clients must write the node's own type: `Set/LineSpeed` is a `Float` (ADS `REAL`).

**Make a machine fail.** On *Simulation*, inject *Puller 401 belt slip*.

1. The puller sets its `AlarmCode`, and the head PLC stops the line with *Fault: Puller: belt
   slip*.
2. Clear the fault, then click **Reset** in the Leitstand; the line is *Stopped* and can start
   again.

Some faults build up on their own:

- the lamination's foil roll runs empty (502, *new foil roll*);
- the saw blade wears and the pieces drift out of tolerance (scrap; *new saw blade*).

**Pull a PLC's cable.** On *Simulation*, switch the Cutter's PLC off.

1. The `cutter` connector goes to `reconnecting` and the tags turn `uncertain`.
2. The head PLC raises 807 *Cutter: no connection to its PLC*, and the event log shows it.
3. Switch it on: the connector reconnects within seconds, and **Reset** clears the alarm.

Switch the head PLC off and the Leitstand shows *NO HEAD PLC*: the control room has lost its line.

**Watch the UNS.** Subscribe to `acme/#` in MQTT Explorer, or browse
`Objects/Hub/acme/Werk1/Extrusion/Line3` in UaExpert or [OPC UA Studio](#with-opc-ua-studio).

**Look at the wire.** Each PLC is a real protocol server, so any client works:

- python-snap7 against `localhost:102` (rack 0, slot 1);
- pyads against `localhost:48898` with AMS Net ID `10.10.3.10.1.1`;
- pycomm3 against `localhost:44818`;
- pymodbus against `localhost:5020`;
- or Wireshark on the loopback interface.

**Read and write a PLC by name.** plcsim speaks each PLC's memory layout for you:

```bash
curl -s localhost:8090/vars/Extruder1                              # every variable, decoded
curl -s -X POST localhost:8090/vars/Puller -d '{"Set/Speed": 3}'   # write by name
curl -s -X POST localhost:8090/power/Cutter -d off                 # or on
```

The machine simulation overwrites the actual values twice a second, so write setpoints, or stop
the line first.

## Change the line

The line is data. Edit `lab/line.json`, for example add a variable to a machine or a whole
machine. Then regenerate and rebuild:

```bash
python3 lab/tools/gen_lab.py           # writes lab/config/gateway.json and both flows.json
python3 lab/tools/gen_lab.py --check   # fails if the generated files are out of date
docker compose up -d --build
```

A machine's behavior is the JavaScript in `lab/nodered/src/<Machine>.js`, with `_prelude.js` in
front of it. The head PLC's program is `lab/nodered/src/HeadPLC.js`. The Leitstand pages are the
Vue templates in `lab/leitstand/src/`. Edits in the Node-RED editor are lost when the container is
recreated, so make lasting changes in these files.

## How the simulation works

**The PLCs are real protocol servers.**
- plcsim runs the repository's emulators, the same ones the gateway's end-to-end tests use, and
  python-snap7 servers for S7comm:
  - ADS, with the head PLC's symbols;
  - S7CommPlus;
  - FINS;
  - EtherNet/IP, with each PLC's tags.
- The two Modbus PLCs are servers in the simulation Node-RED (`modbus-serial`).
- They hold memory and answer the requests the gateway makes. No PLC program runs in them.

**Node-RED plays the machines' sensors and actuators, every 500 ms.**
1. A machine's flow reads its PLC's commands and setpoints (`Cmd/…`, `Set/…`).
2. It moves the process: temperatures with their time constants, pressure from speed, vacuum,
   length, cuts.
3. It writes the results (`Act/…`, `State`, counters, `AlarmCode`) into the PLC.

**The head PLC's program runs in Node-RED too, as it would in TwinCAT.**
- It reads and writes its own ADS memory.
- It reaches the machines only through the UNS over OPC UA.

## Stop and reset

- Set your own API token with `HUB_ADMIN_TOKEN=… docker compose up -d`.
- Stop with `docker compose down`, adding `--profile studio` if Studio runs.
- `docker compose down` resets the line too: the PLCs start empty, with the setpoints of
  `line.json`.

## With OPC UA Studio

[OPC UA Studio](../studio.md) is the graphical client for both of the gateway's interfaces. Its web
app joins the lab as an optional service. No Studio image is published, so it is built from a
checkout of [opcua-studio](https://github.com/jakobgabriel/opcua-studio) next to this repository:

```bash
cd ..                                     # the folder that holds opcua-server
git clone https://github.com/jakobgabriel/opcua-studio.git
cd opcua-server/lab
docker compose --profile studio up -d --build     # the first Studio build takes a few minutes
```

Studio is then at <http://localhost:8088>. It is already set up for the lab:

- **OPC UA**: the endpoint is `opc.tcp://opcua-server:4840`. Click **Connect**, then open
  `Objects/Hub/acme/Werk1/Extrusion/Line3`. Click **+** next to a variable to monitor it live, or
  select it to read and write it.
- **Hub**: click **Connect hub** and leave the token empty. Studio then uses the lab token on the
  server side. You get the gateway's tags, connectors, bridges, live values and a request console.

Studio may connect only to this gateway (`AllowedEndpoints`, `Hub:AllowedUrls`). Is the checkout
somewhere else? Run `STUDIO_DIR=/path/to/opcua-studio docker compose --profile studio up -d --build`.
Without `--profile studio`, the lab neither needs nor builds Studio.

## Ports

| Port | Service |
|---|---|
| 4840 | OPC UA (gateway) |
| 8080 | REST/WebSocket API (gateway) |
| 1881 | Leitstand and dashboard (`/dashboard`), its Node-RED editor (`/`) |
| 1880 | Node-RED: the line simulation and the head PLC's program |
| 1883 | MQTT (mosquitto) |
| 48898 | ADS: the head PLC (plcsim) |
| 102, 1020 | S7comm: Extruder1, Packaging (plcsim) |
| 1102 | S7CommPlus: Extruder2 (plcsim) |
| 9600 | FINS: VacuumTank (plcsim) |
| 44818, 44819 | EtherNet/IP: Puller, Cutter (plcsim) |
| 5020, 5021 | Modbus TCP: CoolingBath, Lamination (Node-RED) |
| 8090 | plcsim API |
| 8088 | OPC UA Studio (with `--profile studio`) |

A port that is taken on your machine stops that service from starting. Change the left side of
its mapping in `docker-compose.yml`, e.g. `"127.0.0.1:11883:1883"`. The services reach each other
inside the compose network, so nothing else changes.

## Troubleshooting

- **`docker compose ps` shows a service restarting.** Look at `docker compose logs <service>`.
- **The Leitstand shows *NO DATA*.** The Leitstand cannot reach the gateway over OPC UA:
  `docker compose logs leitstand`. *NO HEAD PLC* instead means that the gateway cannot reach the
  head PLC: check the `head` connector.
- **Tags stay `uncertain` or a connector is not `running`.** `GET /api/v1/connectors` shows each
  connector's state. `docker compose logs opcua-server` has the reason.
- **The line does not start.** The Leitstand's alarm banner names the cause. A start is refused
  while an alarm is active: clear the fault on *Simulation*, then **Reset**. Each machine's flow
  in Node-RED (port 1880) shows its state under the function node.
- **Security.** The lab is for your own machine:
  - the Node-RED editors have no login;
  - the broker is anonymous;
  - the API token is a default.

  That is why every port is bound to `127.0.0.1`. Do not publish these ports on a network.
