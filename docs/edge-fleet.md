# Edge fleet: one container per PLC

With many PLCs, run **one small `opcua-server` container per PLC** (an *edge*) and one central
`opcua-server` that clients connect to. The PLCs still appear in **one OPC UA namespace** on the
central server, each at its place in the plant hierarchy (its *UNS path*).

- The **tag tables live centrally.** The central server keeps a registry with each edge's PLC
  connection, points and UNS path. It is the single source of truth.
- **The registry sends each edge its config** over MQTT, signed. The edge checks the config, keeps
  it in a small local file and applies it. After a restart it runs from that file, even while the
  broker or the central server is down.
- **The edges publish Sparkplug B.** The central server's `sparkplug-to-opcua` bridge places each
  edge's values at its UNS path. Writes from OPC UA clients go back to the PLC as Sparkplug
  commands and are confirmed when the PLC's value returns.

```text
 OPC UA clients                 central opcua-server
 ──────────────▶  UNS/Acme/Plant1/Line1/Cell1/Counter ...
                  ├─ hub.fleet: registry (edges, points, UNS paths) ─┐ signed config, retained
                  └─ sparkplug-to-opcua bridge, {uns} template ◀──┐   │  uns/$edge/<id>/config
                                                    Sparkplug B  │   ▼
                                       ┌──────────── MQTT broker ─────────────┐
                                       │   ▲ status (retained, last will)     │
                         edge cell1-ads ┘   uns/$edge/<id>/status   edge cell2-mb ┘
                         ads ⇄ PLC                                  modbus ⇄ PLC
```

Supported PLC kinds on an edge: `ads`, `modbus`, `s7`, `s7plus`.

## The central server

`hub.fleet` turns on the registry. The central server also needs a Sparkplug **host** connector
and a `sparkplug-to-opcua` bridge whose name template uses `{uns}`:

<!-- config: flexible -->
```json
{
  "hub": {
    "state_file": "/data/state.json",
    "fleet": {
      "broker": {"broker_url": "mqtt://mosquitto:1883"},
      "sparkplug_connector": "spb"
    },
    "connectors": [
      {"id": "spb", "kind": "sparkplug",
       "config": {"broker_url": "mqtt://mosquitto:1883", "role": "host", "host_id": "central"}}
    ],
    "bridges": [
      {"id": "uns", "type": "sparkplug-to-opcua",
       "source": {"connector": "spb"},
       "target": {"root": "UNS", "name_template": "{root}/{uns}/{metric}"},
       "options": {"write_back": {"enabled": true, "allow": ["*"], "confirm": true, "timeout_ms": 5000}}}
    ]
  }
}
```

| Key | Default | Meaning |
|---|---|---|
| `enabled` | `true` | |
| `broker` | | Broker settings as for the `mqtt` connector kind (`broker_url`, `username`, `password`, `tls`, ...) |
| `dir` | `<dir of hub.state_file>/edges`, else `/data/edges` | One file per edge |
| `key_file` | `<dir of hub.state_file>/fleet-signing.key` | Ed25519 signing key; generated (mode 0600) when missing |
| `private_key` | | The signing key itself (`ed25519:<base64>`, e.g. `${FLEET_KEY}` from a Secret); overrides `key_file` |
| `client_id` | `opcua-server` | MQTT client id of the registry's session |
| `sparkplug_connector` | | The Sparkplug connector (role `host` or `both`) whose BIRTHs show which edges are online and whether they drifted |

The registry's public key is in `GET /api/v1/fleet`. Every edge needs it.

### Placing edges in the namespace: `{uns}`

In a `sparkplug-to-opcua` template, `{uns}` is the UNS path of the edge node that sent the value,
from the registry, e.g. `Acme/Plant1/Line1/Cell1`. Tags are in the gateway namespace
(`urn:opcua-server:hub`) with string NodeIds from the tag names, so with the template above the
edge `cell1-ads`'s point `Counter` is
`ns=<hub>;s=UNS/Acme/Plant1/Line1/Cell1/Counter`.

Sparkplug nodes that are **not** in the registry, or registered without a `uns_path`, go below
`<target.unregistered>/<group>/<node>` (default `Unregistered`), e.g.
`UNS/Unregistered/Plant1/cell9/...`, so a forgotten or foreign edge never mixes with the plant
hierarchy. When an edge is added, deleted or moved to another UNS path, the bridges using `{uns}`
are rebuilt and the tags move.

### Writes

With `write_back.allow` and `confirm: true`, an OPC UA write to an edge's writable point is sent
as a DCMD. The bridge waits until the edge's DATA brings the new value back from the PLC; if that
does not happen within `timeout_ms`, the write fails and the node shows the old value again
(see [Bridges](bridges.md#write-back)).

## Registering edges

The registry is managed through the REST API (role `admin` for changes, `viewer` to read):

```json
{
  "id": "cell1-ads",
  "description": "Cell 1 press, CX5140",
  "uns_path": "Acme/Plant1/Line1/Cell1",
  "group_id": "Plant1",
  "device_id": "PLC",
  "connector": {
    "kind": "ads",
    "config": {
      "host": "10.10.1.20",
      "ams_net_id": "10.10.1.20.1.1",
      "route": {"username": "Administrator", "password": "${secret:plc_password}"}
    }
  },
  "points": [
    {"name": "Counter", "address": "MAIN.counter", "datatype": "int32"},
    {"name": "Temp", "address": "MAIN.temp", "writable": true},
    {"name": "Motor", "address": "GVL.motor", "expand": true}
  ],
  "options": {"deadband": {"absolute": 0.1}}
}
```

| Field | Meaning |
|---|---|
| `id` | Edge id (`[A-Za-z0-9._-]`, at most 128): the Sparkplug edge node id and the key in the registry |
| `uns_path` | Where the edge's values appear, `/`-separated (Enterprise/Site/Area/Line/Cell/...) |
| `group_id` | Sparkplug group the edge publishes in |
| `device_id` | Sparkplug device the points are published as (default `PLC`) |
| `connector` | The PLC connection: `kind` and `config` as for that [connector kind](connectors.md) |
| `points` | As for the kind's `<kind>-to-opcua` bridge (`source.points`), with `writable`, `expand`, `datatype`, ... |
| `source`, `options` | Further keys of that bridge's `source` (e.g. `poll_interval_ms`) and `options` (e.g. `deadband`) |

**Secrets never go into the registry.** Secret fields (passwords, keys) must be written as
`${secret:<name>}`; the edge fills them in from its own bootstrap file. A literal secret is
refused with `422 invalid_edge`.

Every change is checked like a connector and a bridge of that kind would be (schema, addresses,
templates) before it is stored; errors answer `422 invalid_edge` with JSON pointers.

```sh
curl -s -X POST $HUB/api/v1/edges -H "$AUTH" -H 'Content-Type: application/json' -d @cell1-ads.json  # 201
curl -s $HUB/api/v1/edges -H "$AUTH"                     # paged: limit, cursor, prefix
curl -s $HUB/api/v1/edges/cell1-ads -H "$AUTH"
curl -s -X PUT $HUB/api/v1/edges/cell1-ads/points -H "$AUTH" -d @points.json   # only the tag table
curl -s -X DELETE $HUB/api/v1/edges/cell1-ads -H "$AUTH"                       # 204
```

Each change that alters the edge's config raises its **version** by one; a `PUT` with the same
content keeps it. Deleting an edge leaves a tombstone in its file, so an edge created again with
that id continues above the old version and an old config can never be replayed to it.

### Status and drift

`GET /api/v1/edges/{id}` shows the entry and its `status`:

```json
"status": {
  "wanted": 3, "applied": 3, "up_to_date": true,
  "state": "running", "errors": [], "plc": "running",
  "last_seen": "2026-12-13T10:15:02.120Z", "online": true,
  "drift": {"drifted": false, "missing": []}
}
```

- `wanted` is the registry's version, `applied` what the edge runs; `state` and `errors` come from
  the edge's status message (`rejected` with reasons when the edge refused a config).
- `online` follows the edge's Sparkplug BIRTH and DEATH on `sparkplug_connector`.
- `drift` compares the edge's last BIRTH with the registry: points without a metric are listed in
  `missing` (an `expand` point counts as present when any metric below it exists); a different
  Sparkplug group is shown as `group`.

`GET /api/v1/fleet` sums up: public key, number of edges, how many are up to date and online, and
the broker session.

## The edge

An edge is the same `opcua-server` image with `hub.edge` in a small bootstrap file. It needs no
tag table: that comes from the registry.

<!-- config: flexible -->
```json
{
  "endpoint": {"port": 4840},
  "hub": {
    "edge": {
      "id": "cell1-ads",
      "broker": {"broker_url": "mqtt://mosquitto:1883"},
      "central": {"public_key": "ed25519:A6EHv/POEL4dcN0Y50vAmWfk1jCbpQ1fHdyGZBJVMbg=", "host_id": "central"},
      "secrets": {"plc_password": "${PLC_PASSWORD}"}
    }
  }
}
```

| Key | Default | Meaning |
|---|---|---|
| `id` | | The edge id, as registered |
| `broker` | | Broker settings as for the `mqtt` connector kind |
| `central.public_key` | | The registry's key from `GET /api/v1/fleet`; configs signed with another key are refused |
| `central.host_id` | | Sparkplug primary host id of the central server: the edge publishes NBIRTH only while that host is online |
| `config_file` | `<dir of hub.state_file>/edge-config.json`, else `/data/edge-config.json` | Where the last applied config is kept (put it on a volume) |
| `secrets` | | Values for `${secret:<name>}` in the config; use `${ENV}` references here |

What the edge does:

1. **At start** it loads `config_file` if there is one and runs it; otherwise it waits
   (`waiting_for_config`).
2. It subscribes `uns/$edge/<id>/config`, where the registry keeps the edge's current config
   retained. A message is applied only when:
   - its Ed25519 signature matches `central.public_key`;
   - its `edge_id` is this edge's id;
   - its `version` is higher than the one running (older or equal versions are ignored, so a
     replayed config changes nothing);
   - it validates, all its `${secret:...}` references are known, and the connector and bridge
     checks pass.
3. **Applying** builds four objects, all of origin `edge`:
   - connector `plc` of the configured kind;
   - bridge `points` (`<kind>-to-opcua`) into the edge's local OPC UA server, below the device id;
   - connector `uns` (Sparkplug, role `edge`, node id = edge id);
   - bridge `publish` (`opcua-to-sparkplug`), with write-back for writable points.

   An unchanged PLC connection is kept while points change: a new tag table does not reconnect to
   the PLC. If applying fails, the previous config is restored. The config is written to
   `config_file` (atomically) once it runs.
4. It publishes its status retained on `uns/$edge/<id>/status`: `state` (`waiting_for_config`,
   `running`, `rejected`, `offline`), `applied`, `rejected` and `errors`, the PLC connector's
   state. The same topic carries the last will `offline`.

Objects of origin `edge` cannot be changed or deleted through the edge's REST API
(`409 managed`). `GET /api/v1/edge` on the edge shows its status. The edge still serves OPC UA
locally, which is useful for diagnosis on site; clients normally connect to the central server.

## Deployment

One edge per PLC: one Deployment (or Compose service) per PLC, each with its bootstrap file, a
small volume for `config_file` and the PLC password as a Secret in the environment. The central
server needs a volume for `hub.fleet.dir` and the signing key (or `private_key` from a Secret). See
[Helm](deployment/helm.md#an-edge-per-plc) for values.

Sizing: an edge holds one PLC connection, its tags and a Sparkplug session. The central server
holds every edge's tags in memory, like any bridge-owned tags; browse stays paged.

## Security notes

- Configs are signed with Ed25519; the signature covers the exact config text. An edge never runs a
  config it cannot verify, and it ignores versions it already passed.
- Use broker ACLs: only the central server may publish `uns/$edge/+/config`; each edge may publish
  only its own `uns/$edge/<id>/status` and its Sparkplug topics.
- Keep the signing key in a Secret (`hub.fleet.private_key: "${FLEET_KEY}"`) when the central
  server runs on more than one volume or is restored from backups.
