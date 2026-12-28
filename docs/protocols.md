# Protocols and directions

opcua-server is one C binary: an OPC UA server (open62541) with a gateway in the same process.
The gateway speaks **OPC UA, MQTT, Sparkplug B, WebSocket, HTTP, Modbus, Siemens S7 (S7comm and
S7CommPlus), Beckhoff ADS, EtherNet/IP, PCCC, Omron FINS, Mitsubishi MELSEC, Keyence KV, Panasonic FP, Saia PCD, Unitronics and BACnet/IP**, and moves data in both
directions between each of them and the OPC UA address space.

*Inbound* means into OPC UA: values, writes and calls that arrive over another protocol show up
as OPC UA nodes. *Outbound* means out of OPC UA: nodes of this server (or of any other OPC UA
server) appear in the other protocol.

## Direction matrix

| Protocol | Inbound (→ OPC UA) | Outbound (OPC UA →) |
|---|---|---|
| **OPC UA** (other servers) | `opcua` connector + routes (remote node → tag); `mqtt-to-opcua` with `map` writes into a remote server | `opcua` connector + routes (tag → remote node); every bridge accepts a remote `opcua` connector as source |
| **MQTT** 3.1.1 / 5 | `mqtt-to-opcua` bridge (topic tree → nodes); routes (topic → tag) | `opcua-to-mqtt` bridge (nodes → topic tree); routes (tag → topic) |
| **Sparkplug B** 3.0 | `sparkplug-to-opcua` bridge (host role: edge nodes → nodes) | `opcua-to-sparkplug` bridge (edge role: nodes → metrics) |
| **WebSocket** | `websocket-to-opcua` bridge (channels → nodes); routes; client API `/api/v1/ws` (write) | `opcua-to-websocket` bridge (nodes → channels); routes; client API `/api/v1/ws` (subscribe) |
| **Modbus** TCP / RTU | `modbus-to-opcua` bridge (point list, one batched poll); `modbus` connector + routes (polled register or coil → tag) | `modbus-to-opcua` write-back of `writable` points; routes (tag → holding register or coil) |
| **Siemens S7** | `s7-to-opcua` / `s7plus-to-opcua` bridges (point list, batched reads); `s7` and `s7plus` connectors + routes | write-back of `writable` points; routes (tag → data block, M, Q) |
| **Beckhoff ADS** | `ads-to-opcua` bridge (point list, device notifications); `ads` connector + routes | write-back of `writable` points; routes (tag → symbol) |
| **EtherNet/IP (CIP)** | `cip-to-opcua` bridge (point list, Multiple Service Packets); `cip` connector + routes | write-back of `writable` points; routes (tag → Logix tag, member, element or bit) |
| **PCCC** (SLC 500, MicroLogix) | `pccc-to-opcua` bridge (point list, batched typed reads); `pccc` connector + routes | write-back of `writable` points; routes (tag → N, F, L, B, ST, A, O element, T/C/R member or bit) |
| **Omron FINS** | `fins-to-opcua` bridge (point list, one batched poll); `fins` connector + routes | write-back of `writable` points; routes (tag → DM, CIO, W, H, A, EM word or bit) |
| **Mitsubishi MELSEC** (MC protocol) | `melsec-to-opcua` bridge (point list, one batched poll); `melsec` connector + routes | write-back of `writable` points; routes (tag → D, W, R, ZR, M, Y … word or bit device) |
| **Keyence KV** (Host Link) | `keyence-to-opcua` bridge (point list, batched reads); `keyence` connector + routes | write-back of `writable` points; routes (tag → DM, EM, W, MR, R, TC … word, relay or value) |
| **Panasonic FP** (MEWTOCOL-COM) | `panasonic-to-opcua` bridge (point list, batched reads); `panasonic` connector + routes | write-back of `writable` points; routes (tag → DT, LD, FL, R, Y, WR, EV … word, relay or value) |
| **Saia PCD** (Ether-S-Bus) | `saia-to-opcua` bridge (point list, batched reads); `saia` connector + routes | write-back of `writable` points; routes (tag → register, flag, output, timer or counter) |
| **Unitronics** (PCOM/TCP) | `unitronics-to-opcua` bridge (point list, batched reads); `unitronics` connector + routes | write-back of `writable` points; routes (tag → MB, MI, ML, DW, MF, output or system operand) |
| **BACnet/IP** | `bacnet-to-opcua` bridge (point list, ReadPropertyMultiple); `bacnet` connector + routes | write-back of `writable` points at a priority, `null` relinquishes; routes (tag → present-value or property) |
| **HTTP / REST** | REST API (`PUT /tags/{name}/value`, batch writes); `rest` connector polling and webhooks + routes | REST API (read, history), SSE `/api/v1/stream`; `rest` connector push + routes |

Every bridge direction and the throughput path (1000 changes/s, nothing lost) are covered by
`server/tests/test_e2e.c` against a real Mosquitto broker.

## What crosses each direction

| | Values | Quality + timestamps | Metadata (unit, range, description) | Writes back | Methods | Events |
|---|---|---|---|---|---|---|
| `opcua-to-mqtt` | yes | yes (envelope) | `<topic>/$meta` | `<topic>/set` → node | `<topic>/$call` | `<prefix>/<notifier>/$events` |
| `opcua-to-websocket` | yes | yes (envelope) | `<topic>/$meta` | `<topic>/set` → node | `<topic>/$call` | `<prefix>/<notifier>/$events` |
| `opcua-to-sparkplug` | yes | yes (`Quality` property) | metric properties | DCMD/NCMD → node | command metrics | `Events/<notifier>` metrics |
| `mqtt-to-opcua` | yes | envelope `quality` | from config (`types`) | node write → topic | `commands` → OPC UA methods | — |
| `websocket-to-opcua` | yes | envelope `quality` | from config (`types`) | node write → channel | `commands` → OPC UA methods | — |
| `sparkplug-to-opcua` | yes | yes (`Quality`, death → uncertain) | from BIRTH properties | node write → DCMD/NCMD | `Rebirth()` | — |
| routes (any connector) | yes | yes | — | via a second route | — | `opcua` events as source |

Methods are described end to end in [methods.md](methods.md); bridges in [bridges.md](bridges.md);
connector kinds in [connectors.md](connectors.md) and [sparkplug.md](sparkplug.md).

## Building blocks

- **Tags** are OPC UA variables in namespace `urn:opcua-server:hub` below `Objects/Hub`,
  created by config, the REST API, routes (`create_tag`) or bridges. Every inbound path ends in a
  tag (or a remote node); every outbound path can start at a tag or any node of any OPC UA server.
- **Connectors** are protocol endpoints: `opcua` (the built-in `local` is this server), `mqtt`,
  `sparkplug` (role `host`, `edge` or `both`), `websocket` (mode `client` or `server`), `rest`,
  `modbus` (TCP or RTU), `s7` (Siemens S7comm), `s7plus` (S7CommPlus, symbolic), `ads` (Beckhoff TwinCAT),
  `fins` (Omron), `melsec` (Mitsubishi), `keyence` (Keyence KV), `panasonic` (Panasonic FP), `saia` (Saia PCD), `unitronics` (Vision, Samba), `cip` (Allen-Bradley
  Logix over EtherNet/IP), `pccc` (SLC 500, MicroLogix) and `bacnet` (building automation).
- **Routes** move single values between a tag and a connector address, with extract, scale,
  deadband and rate limit.
- **Bridges** mirror a whole tree and follow it as items appear and disappear.

## One config per pair

Each block below is a complete configuration file. Start the server with
`opcua-server --config FILE`, and check a file with `opcua-server --validate FILE`. All of them
are validated by the unit tests.

### MQTT in and out

<!-- config: mqtt-both-ways -->
```json
{
  "hub": {
    "listen": "0.0.0.0:8080",
    "auth": {"tokens": [{"name": "admin", "role": "admin", "token_env": "HUB_ADMIN_TOKEN"}]},
    "tags": [{"name": "Line1/Setpoint", "datatype": "double"}],
    "connectors": [{"id": "broker1", "kind": "mqtt", "config": {"broker_url": "mqtt://mosquitto:1883"}}],
    "bridges": [
      {"id": "uns-in", "type": "mqtt-to-opcua",
       "source": {"connector": "broker1", "topics": ["factory/#"]},
       "target": {"root": "UNS"}},
      {"id": "hub-out", "type": "opcua-to-mqtt",
       "source": {"connector": "local", "roots": ["nsu=urn:opcua-server:hub;s=folder:Line1"]},
       "target": {"connector": "broker1", "prefix": "opcua"},
       "options": {"write_back": {"enabled": true, "allow": ["Line1/Setpoint"]}}}
    ]
  }
}
```

`factory/line2/temp` becomes the node `Objects/Hub/UNS/factory/line2/temp`; `Line1/Setpoint` is
published to `opcua/Line1/Setpoint` and can be set with `opcua/Line1/Setpoint/set`.

### Sparkplug B in and out

<!-- config: sparkplug-both-ways -->
```json
{
  "hub": {
    "listen": "0.0.0.0:8080",
    "auth": {"tokens": [{"name": "admin", "role": "admin", "token_env": "HUB_ADMIN_TOKEN"}]},
    "tags": [{"name": "Line1/Speed", "datatype": "double", "unit": "m/min"}],
    "connectors": [
      {"id": "spb-host", "kind": "sparkplug",
       "config": {"broker_url": "mqtt://mosquitto:1883", "role": "host", "host_id": "opcua-server", "groups": ["Plant1"]}},
      {"id": "spb-edge", "kind": "sparkplug",
       "config": {"broker_url": "mqtt://mosquitto:1883", "role": "edge", "group_id": "Gateway", "edge_node_id": "opcua-server"}}
    ],
    "bridges": [
      {"id": "edges-in", "type": "sparkplug-to-opcua", "source": {"connector": "spb-host"}},
      {"id": "lines-out", "type": "opcua-to-sparkplug",
       "source": {"connector": "local", "roots": ["nsu=urn:opcua-server:hub;s=folder:Line1"]},
       "target": {"connector": "spb-edge", "devices": "per_root"}}
    ]
  }
}
```

Edge nodes of group `Plant1` appear below `Objects/Hub/Sparkplug/Plant1`. The server itself is
the edge node `Gateway/opcua-server` with the device `Line1`.

### WebSocket in and out

<!-- config: websocket-both-ways -->
```json
{
  "hub": {
    "listen": "0.0.0.0:8080",
    "auth": {"tokens": [{"name": "admin", "role": "admin", "token_env": "HUB_ADMIN_TOKEN"}]},
    "tags": [{"name": "Line1/Speed", "datatype": "double"}],
    "connectors": [
      {"id": "ws-peers", "kind": "websocket", "config": {"mode": "server", "inbound_token": "change-me-0123456789"}},
      {"id": "ws-cloud", "kind": "websocket", "config": {"mode": "client", "url": "wss://cloud.example.com/ingest"}}
    ],
    "bridges": [
      {"id": "peers-in", "type": "websocket-to-opcua",
       "source": {"connector": "ws-peers", "topics": ["devices/#"]}},
      {"id": "to-cloud", "type": "opcua-to-websocket",
       "source": {"connector": "local", "roots": ["nsu=urn:opcua-server:hub;s=folder:"]},
       "target": {"connector": "ws-cloud", "prefix": "site1"}}
    ]
  }
}
```

Peers connect to `ws://host:8080/api/v1/connectors/ws-peers/ws?token=change-me-0123456789` and
send `{"topic": "devices/d1/temp", "value": 21.5}`, which becomes the node
`Objects/Hub/WebSocket/devices/d1/temp`. Every tag is sent to `wss://cloud.example.com/ingest` as
`{"topic": "site1/Hub/Line1/Speed", "value": ..., "quality": "good", "timestamp": ...}`.

### Modbus in and out

<!-- config: modbus-both-ways -->
```json
{
  "hub": {
    "listen": "0.0.0.0:8080",
    "auth": {"tokens": [{"name": "admin", "role": "admin", "token_env": "HUB_ADMIN_TOKEN"}]},
    "tags": [
      {"name": "Press1/MeltTemp", "datatype": "double", "unit": "°C"},
      {"name": "Press1/Cycles", "datatype": "uint32"},
      {"name": "Press1/Running", "datatype": "bool"},
      {"name": "Press1/Setpoint", "datatype": "double", "unit": "°C"}
    ],
    "connectors": [
      {"id": "press1", "kind": "modbus",
       "config": {"mode": "tcp", "host": "192.168.10.20", "unit_id": 1, "byte_order": "cdab", "max_gap": 4}},
      {"id": "dosing", "kind": "modbus",
       "config": {"mode": "rtu", "device": "/dev/ttyUSB0", "baud": 19200, "parity": "even", "address_base": 1}}
    ],
    "routes": [
      {"id": "melt", "source": "press1:hr/100:float32", "target": "tag:Press1/MeltTemp", "poll_interval_ms": 500},
      {"id": "cycles", "source": "press1:ir/10:uint32", "target": "tag:Press1/Cycles", "poll_interval_ms": 1000},
      {"id": "running", "source": "press1:coil/0", "target": "tag:Press1/Running", "poll_interval_ms": 200},
      {"id": "setpoint", "source": "tag:Press1/Setpoint", "target": "press1:hr/120:float32"}
    ]
  }
}
```

Polled registers and coils become tags below `Objects/Hub`; writing `Press1/Setpoint` from an OPC
UA client writes holding registers 120–121 with function 16. Routes of one connector share its
connection and are read one after the other.

### Another OPC UA server, and HTTP

<!-- config: opcua-and-rest -->
```json
{
  "hub": {
    "listen": "0.0.0.0:8080",
    "auth": {"tokens": [{"name": "admin", "role": "admin", "token_env": "HUB_ADMIN_TOKEN"}]},
    "tags": [{"name": "PLC1/Temperature", "datatype": "double"}, {"name": "MES/Order", "datatype": "string"}],
    "connectors": [
      {"id": "plc1", "kind": "opcua", "config": {"endpoint_url": "opc.tcp://plc1:4840"}},
      {"id": "mes", "kind": "rest", "config": {"base_url": "https://mes.example.com", "inbound": true, "inbound_token": "change-me"}}
    ],
    "routes": [
      {"id": "plc-temp", "source": "plc1:ns=3;s=Line1.Temperature", "target": "tag:PLC1/Temperature"},
      {"id": "temp-to-mes", "source": "tag:PLC1/Temperature", "target": "mes:POST /api/temperature", "min_interval_ms": 1000},
      {"id": "order-in", "source": "mes:/order", "target": "tag:MES/Order", "mode": "subscribe"}
    ]
  }
}
```

The PLC's temperature is subscribed into a tag and pushed to the MES once per second at most; the
MES posts orders to `POST /api/v1/connectors/mes/inbound/order` with `X-Hub-Token: change-me`.
