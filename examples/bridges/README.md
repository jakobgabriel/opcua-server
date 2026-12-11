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

Chained in this order, the first three form the round trip that `ci/e2e_hub.py` checks:
a value written to `Line1/Speed` reaches the MQTT topic `uns/Plant1/Hub/Line1/Speed` within 1 s.

```bash
TOKEN=...   # an admin token of the hub
curl -X POST localhost:8080/api/v1/connectors -H "Authorization: Bearer $TOKEN" \
     -H 'content-type: application/json' \
     -d '{"id": "broker1", "kind": "mqtt", "config": {"broker_url": "mqtt://mosquitto:1883"}}'
curl -X POST localhost:8080/api/v1/bridges -H "Authorization: Bearer $TOKEN" \
     -H 'content-type: application/json' -d @examples/bridges/mqtt-to-opcua.json
```
