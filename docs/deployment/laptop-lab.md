# Laptop lab

The laptop lab runs the gateway against a simulated bottling line, one command on your own
machine. Node-RED runs the process and drives PLCs of every protocol the gateway speaks. The
gateway puts all of it into one OPC UA address space and republishes it to MQTT.

```text
                     ┌──────────────── Node-RED (the process) ────────────────┐
                     │ line model, 1 s:  speeds → setpoints, counters, temps   │
                     │ Capper  = Modbus TCP server        :5020                │
                     │ Mixer   = Sparkplug B edge  Lab/NodeRED/Mixer           │
                     │ Energy  = MQTT factory/line1/energy/*                   │
                     └──────┬───────────────────────────────▲──────────────────┘
          values: POST /poke │                 setpoints: GET /state (every 1 s)
                     ┌──────▼───────────────────────────────┴──────────────────┐
                     │ plcsim                                                   │
                     │ Filler     Siemens S7 (S7comm, python-snap7)   :102      │
                     │ Oven       Siemens S7-1500 (S7CommPlus)        :1102     │
                     │ Packer     Beckhoff TwinCAT (ADS)              :48898    │
                     │ Palletizer Omron (FINS TCP/UDP)                :9600     │
                     │ Conveyor   Allen-Bradley Logix (EtherNet/IP)   :44818    │
                     └──────────────────────────▲───────────────────────────────┘
                                                │ s7, s7plus, ads, fins, cip, modbus, sparkplug, mqtt
                     ┌──────────────────────────┴───────────────────────────────┐
                     │ opcua-server: OPC UA :4840   REST/WebSocket :8080         │
                     │ Lab/…  Sparkplug/…  UNS/…  →  MQTT uns/Lab/…              │
                     └───────────────────────────────────────────────────────────┘
                                         mosquitto :1883
```

Everything is in [`lab/`](https://github.com/jakobgabriel/opcua-server/tree/main/lab):

| Path | What |
|---|---|
| `lab/docker-compose.yml` | The four services. Every port is published on `127.0.0.1` only. |
| `lab/config/gateway.json` | The gateway's connectors and bridges, layered over `config/hub.json`. |
| `lab/nodered/` | The Node-RED image and its flow (`flows.json`) and settings. |
| `lab/plcsim/` | The PLC container: the repository's protocol emulators (`server/tests/fixtures`) and an S7 server. |
| `lab/mosquitto.conf` | The broker (anonymous, inside the compose network). |

## Start it

You need Docker with Compose v2: Docker Desktop on macOS or Windows, or Docker Engine on Linux.
Give it about 4 GB of memory. The first build compiles the server and takes a few minutes.

```bash
git clone https://github.com/jakobgabriel/opcua-server.git
cd opcua-server/lab
docker compose up -d --build
docker compose ps          # four services, all "running"
```

Then open:

| What | Where |
|---|---|
| Node-RED editor (the process) | <http://localhost:1880> |
| Gateway API docs (try every call) | <http://localhost:8080/api/v1/docs> with the token `lab-admin-token` |
| OPC UA | `opc.tcp://localhost:4840`, anonymous, or `operator` / `operator` |
| MQTT | `localhost:1883`, e.g. in MQTT Explorer: `uns/#`, `spBv1.0/#`, `factory/#` |
| plcsim API | <http://localhost:8090/state/s7> (also `s7plus`, `ads`, `fins`, `cip`) |
| OPC UA Studio (optional) | <http://localhost:8088>, see [With OPC UA Studio](#with-opc-ua-studio) |

## With OPC UA Studio

[OPC UA Studio](../studio.md) is the graphical client for both of the gateway's interfaces. Its web
app joins the lab as an optional service. No Studio image is published, so it is built from a
checkout of [opcua-studio](https://github.com/jakobgabriel/opcua-studio) next to this repository:

```bash
cd ..                                     # the folder that holds opcua-server
git clone https://github.com/jakobgabriel/opcua-studio.git
cd opcua-studio && git checkout claude/web-ui-remove-engel && cd ..   # the web app is on this branch until it is merged
cd opcua-server/lab
docker compose --profile studio up -d --build     # the first Studio build takes a few minutes
```

Studio is then at <http://localhost:8088>. It is already set up for the lab:

- **OPC UA**: the endpoint is `opc.tcp://opcua-server:4840`. Click **Connect**, then open
  `Objects/Hub/Lab`. Click **+** next to a variable to monitor it live, or select it to read and
  write it.
- **Hub**: click **Connect hub** and leave the token empty. Studio then uses the lab token on the
  server side. You get the gateway's tags, connectors, routes, bridges, live values and a request
  console.

Studio may connect only to this gateway (`AllowedEndpoints`, `Hub:AllowedUrls`). Is the checkout
somewhere else? Run `STUDIO_DIR=/path/to/opcua-studio docker compose --profile studio up -d --build`.
Without `--profile studio`, the lab neither needs nor builds Studio.

## Stop and reset

Set your own API token with `HUB_ADMIN_TOKEN=… docker compose up -d`. Stop with
`docker compose down`, adding `--profile studio` if Studio runs. `docker compose down -v` also
resets your Node-RED edits and Studio's data.

## What you see

The line starts on its own. After a few seconds the gateway shows these tags (in OPC UA under
`Objects/Hub/…`, in the API under `GET /api/v1/tags`):

| Machine | Protocol (connector) | Tags | Writable |
|---|---|---|---|
| Filler | S7comm (`filler`, DB1) | `Lab/filler/Speed`, `Temperature`, `Count`, `Running`, `Fault` | `Setpoint` (Float, bottles/min) |
| Oven | S7CommPlus (`oven`, `"Data"`, `"Motor_DB"`) | `Lab/oven/Temperature`, `Batches`, `Running`, `FanSpeed` | `Setpoint` (°C) |
| Packer | ADS (`packer`) | `Lab/packer/Packs`, `MotorTemp`, `Running`, `Motor/speed`, `Motor/running`, `Motor/count`, `Motor/name` | `Setpoint` (packs/min) |
| Palletizer | FINS (`palletizer`) | `Lab/palletizer/Load`, `Layers`, `Pallets`, `Running` | `LayersPerPallet` |
| Conveyor | EtherNet/IP (`conveyor`) | `Lab/conveyor/Speed`, `Count`, `Running` | `Setpoint` (m/min × 10) |
| Capper | Modbus TCP (`capper`, Node-RED) | `Lab/capper/Speed`, `Torque`, `Count`, `Running` | `Setpoint` (caps/min) |
| Mixer | Sparkplug B (`spb-host`, Node-RED) | `Sparkplug/Lab/NodeRED/Mixer/Level`, `Temperature`, `AgitatorRpm`, `Running` | `Setpoint/Rpm` |
| Energy | MQTT (`broker`) | `UNS/factory/line1/energy/power_kw`, `energy_kwh` | |

The `lab-to-uns` bridge republishes everything under `Lab/` to MQTT as `uns/Lab/<machine>/<tag>`
(JSON, retained, with `$meta`).

## Things to try

**Change a setpoint.** Write it from any OPC UA client (UaExpert, [OPC UA Studio](#with-opc-ua-studio)),
or with the API:

```bash
HUB=http://localhost:8080/api/v1; AUTH="Authorization: Bearer lab-admin-token"
curl -s -X PUT $HUB/tags/Lab/filler/Setpoint/value -H "$AUTH" -H 'Content-Type: application/json' -d '{"value": 60}'
curl -s $HUB/tags/Lab/filler/Speed/value -H "$AUTH"      # follows within a few seconds
```

The write goes through the `s7` connector into DB1 of the PLC. Node-RED reads the setpoint back
from the PLC and the filler slows down. Every other `Setpoint` works the same way. The mixer's
setpoint goes back to Node-RED as a Sparkplug DCMD.

OPC UA clients must write the node's own type. An S7 `REAL` is a `Float`, not a `Double`.

**Stop, fault, reset.** Click the buttons in the Node-RED flow, or publish to MQTT:

```bash
docker compose exec mosquitto mosquitto_pub -t lab/cmd -m stop     # start, stop, fault, reset
```

`fault` stops the filler, the packer and the capper and sets `Lab/filler/Fault`.

**Look at the wire.** Each PLC is a real protocol server, so any client works. For example:
python-snap7 against `localhost:102`, pymodbus against `localhost:5020`, pycomm3 against
`localhost:44818`, or Wireshark on the loopback interface.

**Poke a PLC yourself.** plcsim changes memory in each emulator's own format, one change a line:

```bash
curl -X POST localhost:8090/poke/cip    -d 'Speed 12.5'                    # tag, JSON value
curl -X POST localhost:8090/poke/s7     -d '1 0 42C80000'                  # DB, byte offset, hex (100.0)
curl -X POST localhost:8090/poke/s7plus -d '1 0 42C80000'                  # "Data".temperature
curl -X POST localhost:8090/poke/ads    -d 'MAIN.counter 2A000000'         # symbol, little-endian hex
curl -X POST localhost:8090/poke/fins   -d 'D10 0003'                      # area+word, hex words
```

The line model overwrites its own values on the next second, so poke something it does not drive,
or stop the line first.

**Add your own machine.** Add a connector and a bridge to `lab/config/gateway.json`, or add them
at runtime through the API or Studio. Then extend the `Line model` function in Node-RED. The tags
each emulator offers are listed at the top of its file in `server/tests/fixtures/`.

## How the simulation works

- **Node-RED is the process, not the PLC.** The `Line model` function runs once a second. It moves
  each machine towards its setpoint and sends the new values to plcsim (`POST /poke/<device>`).
  plcsim writes them into the PLC's memory, and the gateway reads them over the real protocol.
- **Two protocols are served by Node-RED itself.** The capper is a Modbus TCP server, the
  `modbus-serial` package in a function node on port 5020. The mixer is a Sparkplug B edge node,
  `node-red-contrib-mqtt-sparkplug-plus`.
- **Setpoints come back from the PLCs.** Every second Node-RED reads `GET /state/<device>`. A
  setpoint still at zero, as on a fresh PLC, gets its default. Any other value is what you, or the
  gateway, wrote.

Node-RED has no S7, ADS, FINS or EtherNet/IP *server* nodes that act as a PLC. So plcsim plays
the PLCs and Node-RED writes into them. plcsim uses the same emulators as the gateway's end-to-end
tests, plus the python-snap7 server for S7comm. They answer the requests the gateway makes. They
are not complete PLCs: no PLC program runs, and S7 has DB1 and DB2 of 256 bytes.

## Ports

| Port | Service |
|---|---|
| 4840 | OPC UA (gateway) |
| 8080 | REST/WebSocket API (gateway) |
| 1880 | Node-RED editor |
| 1883 | MQTT (mosquitto) |
| 5020 | Modbus TCP (Node-RED, the capper) |
| 102, 1102 | S7comm, S7CommPlus (plcsim) |
| 48898 | ADS (plcsim) |
| 9600 tcp/udp | FINS (plcsim) |
| 44818 | EtherNet/IP (plcsim) |
| 8090 | plcsim API |
| 8088 | OPC UA Studio (with `--profile studio`) |

A port that is taken on your machine stops that service from starting. Change the left side of
its mapping in `docker-compose.yml`, e.g. `"127.0.0.1:11883:1883"`. The services reach each other
inside the compose network, so nothing else changes.

## Troubleshooting

- **`docker compose ps` shows a service restarting.** Look at `docker compose logs <service>`.
- **Tags stay `uncertain` or a connector is not `running`.** `GET /api/v1/connectors` shows each
  connector's state. `docker compose logs opcua-server` has the reason.
- **Nothing moves.** Check that the Node-RED flow is deployed: the `Line model` node shows
  "running, … bottles/min". Check that plcsim answers: `curl localhost:8090/healthz`.
- **Security.** The lab is for your own machine. The Node-RED editor has no login, the broker is
  anonymous and the API token is a default. That is why every port is bound to `127.0.0.1`. Do
  not publish these ports on a network.
