# Bridge examples

One bridge config per direction. Each file is a bridge object: send it to
`POST /api/v1/bridges`, or put it in `hub.bridges[]` of the config file. The connectors it
names must exist first. See [docs/bridges.md](../../docs/bridges.md) for every option.

| File | Direction | Connectors it needs |
|---|---|---|
| `opcua-to-sparkplug.json` | Tags under `Objects/Hub/Line1` → Sparkplug device `Line1` | `local` (built in), `spb-edge` (`sparkplug`, role `edge`) |
| `sparkplug-to-opcua.json` | Sparkplug group `Plant1` → nodes under `Objects/Hub/Sparkplug` | `spb-host` (`sparkplug`, role `host`) |
| `opcua-to-mqtt.json` | Nodes under `Objects/Hub/Sparkplug/Plant1` → MQTT topics under `uns/` | `local`, `broker1` (`mqtt`) |
| `mqtt-to-opcua.json` | MQTT `factory/line2/#` → nodes under `Objects/Hub/UNS`, plus the OPC UA method `UNS/Line2/Reset(reason)` | `broker1` |
| `opcua-to-websocket.json` | Nodes under `Objects/Hub/Line1` → WebSocket topics under `plant/`, write-back allowed for `Line1/Setpoint` | `local`, `ws-dash` (`websocket`) |
| `fins-to-opcua.json` | DM words (REAL, INT, UDINT, a string), a CIO bit, a work bit and a BCD timer of an Omron press → nodes under `Objects/Hub/FINS/press2`, with writable setpoint, door bit and recipe | `press2` (`fins`) |
| `cip-to-opcua.json` | Logix tags of a line (a UDT member, a BOOL member, a program tag, a scaled DINT, a bit, a STRING, a REAL array) → nodes under `Objects/Hub/CIP/line1`, with writable setpoint, motor flag and recipe | `line1` (`cip`) |
| `modbus-to-opcua.json` | Holding/input registers, a discrete input and a coil of a press → nodes under `Objects/Hub/Modbus/press1`, scaled, with writable setpoint and heater coil | `press1` (`modbus`) |
| `websocket-to-opcua.json` | WebSocket topics `devices/#` → nodes under `Objects/Hub/WebSocket`, plus the OPC UA method `WebSocket/Devices/Identify(device)` | `ws-dash` |

Chained in this order, the first three form a round trip: a value written to
`Line1/Speed` reaches the MQTT topic `uns/Plant1/Hub/Line1/Speed`. Every
direction is exercised against a real broker by `server/tests/test_e2e.c`;
`test_gw_core` checks that every file here validates against the schema.

```bash
TOKEN=...   # an admin token of the API
curl -X POST localhost:8080/api/v1/connectors -H "Authorization: Bearer $TOKEN" \
     -H 'content-type: application/json' \
     -d '{"id": "broker1", "kind": "mqtt", "config": {"broker_url": "mqtt://mosquitto:1883"}}'
curl -X POST localhost:8080/api/v1/bridges -H "Authorization: Bearer $TOKEN" \
     -H 'content-type: application/json' -d @examples/bridges/mqtt-to-opcua.json
```
