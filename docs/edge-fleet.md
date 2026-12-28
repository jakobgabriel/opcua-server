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

![The central server with its registry, bridge and deploy controller; the MQTT broker; one edge container per PLC; Kubernetes running the edges](edge-fleet.svg)

Supported PLC kinds on an edge: `ads`, `bacnet`, `cip`, `fins`, `keyence`, `melsec`, `modbus`, `panasonic`, `pccc`, `s7`, `s7plus`, `saia`, `unitronics`.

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
hierarchy. When an edge is added, deleted or moved to another UNS path, only that edge's tags move
(within about a second, from the Sparkplug connector's last BIRTH); the tags of all other edges
stay in place, so clients subscribed to them see no interruption.

### Writes

With `write_back.allow` and `confirm: true`, an OPC UA write to an edge's writable point is sent
as a DCMD. The bridge waits until the edge's DATA brings the new value back from the PLC; if that
does not happen within `timeout_ms`, the write fails and the node shows the old value again
(see [Bridges](bridges.md#write-back)). A `write_policy` in the edge's connector config is checked
at the edge, right in front of the PLC; see [Writing to PLCs safely](plc-writes.md).

### Signed write commands

The central server signs each command to a registered edge with the key that also signs the configs,
and the edge carries out only commands signed with it. Access to the broker is therefore not enough to
write to a PLC. The edge refuses a command that

- is not signed, is signed with another key or was changed on the way;
- was meant for another edge or device;
- was signed more than `command_max_age_ms` (30 s) before or after the edge's present time;
- it has already received, or that was signed before the edge started (it no longer knows which of
  those it had received).

Refused commands are counted in the edge's status (`commands.refused`, `commands.last_refusal`), which
`GET /api/v1/edges/<id>` shows at the central server, and are in the edge's log and
[audit](plc-writes.md#audit), one entry per second at most.

- **Clocks**: synchronise the central server and the edges with NTP. `commands.clock_offset_ms` is how
  far apart they were at the last command.
- **Upgrade the central server first.** An edge with this version refuses the unsigned commands of an
  older central server; older edges carry out signed commands as before. If an edge has to go first, set
  `accept_unsigned_commands` there until the central server follows.
- **What is not covered**: the values an edge publishes are not signed, and any Sparkplug host may ask
  for a rebirth, which writes nothing. Somebody who controls the broker can also hold commands back.

The signature is the last metric of the DCMD, `$cmd_sig` (a String), so the message stays valid
Sparkplug B. Commands to nodes that are not in the registry are sent without it.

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

### The machine folder in OPC UA

The folder where an edge's UNS path ends in the central namespace, its **machine folder**, shows
the edge's details as OPC UA properties, so a client browsing the plant sees which PLC is behind
a cell and whether it is healthy without calling the REST API. For each `sparkplug-to-opcua`
bridge whose `name_template` contains `{uns}`, the folder is the template up to `{uns}`: with
`{root}/{uns}/{metric}`, root `UNS` and UNS path `Acme/Plant1/Line1/Cell1` it is
`ns=<hub>;s=folder:UNS/Acme/Plant1/Line1/Cell1`.

| Property | DataType | Value |
|---|---|---|
| `EdgeId` | String | the edge id |
| `Kind` | String | the PLC connector kind (`ads`, `bacnet`, `cip`, `fins`, `keyence`, `melsec`, `modbus`, `panasonic`, `pccc`, `s7`, `s7plus`, `saia`, `unitronics`) |
| `ConfigVersion` | Int64 | the registry's version of the edge's config |
| `AppliedVersion` | Int64 | the version the edge runs; empty before its first status |
| `State` | String | `waiting_for_config`, `running`, `rejected`, `offline`, `unknown` |
| `Online` | Boolean | the edge's Sparkplug node is born and not dead |
| `PlcState` | String | the PLC connector's state on the edge |
| `LastSeen` | DateTime | the last status, BIRTH or DATA, to the second |
| `Deployment` | String | only with [deploy on click](#deploy-on-click): `not_deployed`, `pending`, `progressing`, `running`, `failed`, `removing`, `error` |

The properties are read-only (`HasProperty`, NodeId `<folder NodeId>#<Name>`). They follow the
edge: when it moves to another UNS path they move with it, and when it is deleted they go. Two
edges cannot share a UNS path: registering the second one fails with `409 uns_path_in_use`.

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
| `writes` | `on` | `off`: nothing is written to this PLC, whatever config and commands arrive; all points are read-only |
| `write_policy` | | What may be written to this PLC whatever the central server configures, see [below](#limits-set-at-the-edge) |
| `command_max_age_ms` | `30000` | How far the time of a [signed write command](#signed-write-commands) may be from this edge's clock |
| `accept_unsigned_commands` | `false` | Accept commands without a signature: anybody who can publish on the broker can then write to the PLC |

### Limits set at the edge

`write_policy` takes the keys of a connector's [write policy](plc-writes.md#write-policy). It lives in the
edge's own file, so only the plant can change it:

<!-- config: edge-write-policy -->
```json
{
  "hub": {
    "edge": {
      "id": "press-1",
      "broker": {"broker_url": "mqtt://broker.example.com:1883"},
      "central": {"public_key": "ed25519:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA="},
      "write_policy": {
        "mode": "allowlist",
        "allow": ["DB10.DBD0:real"],
        "limits": {"DB10.DBD0:real": {"min": 0, "max": 180}},
        "refuse_when": ["fault"]
      }
    }
  }
}
```

A write has to pass this policy **and** the one in the config from the central server, which can only
tighten it. If both have a rate or a largest step, the stricter one counts. Points that the edge does not
allow are read-only everywhere; the edge's status says `"writes": "limited"`. The two show up as
one policy of the connector `plc` at the edge, with the edge's own under `also`.

- An invalid policy stops the edge's start.
- `refuse_when` works only for [kinds that report a state](plc-writes.md#plc-state). For others the edge
  rejects the config, with the reason in its status.
- `four_eyes` here means that nobody can write the address through the central server: a write is
  confirmed in the REST API of the server the PLC connector runs on, the edge.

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
   state, whether `writes` are on, and the refused `commands`. The same topic carries the last will `offline`.

How a change of the tag table reaches the PLC:

```mermaid
sequenceDiagram
  autonumber
  participant Op as Operator
  participant R as Central registry
  participant B as MQTT broker
  participant E as Edge cell1-ads
  participant P as PLC
  participant H as Central bridge {uns}
  Op->>R: PUT /api/v1/edges/cell1-ads (new points)
  R->>R: version 4, sign with Ed25519
  R->>B: uns/$edge/cell1-ads/config (retained)
  B->>E: config v4
  E->>E: check signature, edge id, version > 3, secrets
  E->>E: apply: keep the PLC connection, rebuild points
  E->>E: write config_file
  E->>B: status running, applied 4 (retained)
  E->>B: Sparkplug NBIRTH/DBIRTH with the new metrics
  B->>H: births
  H->>H: places the tags at UNS/Acme/Plant1/Line1/Cell1
  P-->>E: values
  E->>B: DDATA
  B->>H: values to OPC UA
```

Objects of origin `edge` cannot be changed or deleted through the edge's REST API
(`409 managed`). `GET /api/v1/edge` on the edge shows its status. The edge still serves OPC UA
locally, which is useful for diagnosis on site; clients normally connect to the central server.

## Deployment

One edge per PLC: one Deployment (or Compose service) per PLC, each with its bootstrap file, a
small volume for `config_file` and the PLC password as a Secret in the environment. The central
server needs a volume for `hub.fleet.dir` and the signing key (or `private_key` from a Secret). See
[Helm](deployment/helm.md#an-edge-per-plc) for values. In Kubernetes the central server can also
create these objects itself:

### Deploy on click

With `hub.fleet.kubernetes`, the central server creates, updates and deletes each edge's
Kubernetes objects. Registering an edge and clicking *deploy* (or one `POST`) is all it takes to
get a running container for a PLC.

<!-- config: fleet-kubernetes -->
```json
{
  "hub": {
    "connectors": [{"id": "spb", "kind": "sparkplug",
                    "config": {"broker_url": "mqtt://mosquitto:1883", "role": "host", "host_id": "central"}}],
    "fleet": {
      "broker": {"broker_url": "mqtt://mosquitto:1883"},
      "sparkplug_connector": "spb",
      "kubernetes": {
        "image": "ghcr.io/jakobgabriel/opcua-server:1.2.0",
        "broker_secret": "edge-broker",
        "storage": {"size": "64Mi"},
        "resources": {"requests": {"cpu": "10m", "memory": "32Mi"}, "limits": {"memory": "128Mi"}},
        "node_selector": {"zone": "cells"}
      }
    }
  }
}
```

| Key | Default | Meaning |
|---|---|---|
| `enabled` | `true` | |
| `apply` | `true` | `false`: only render the objects (`GET .../manifests`), never call the API, e.g. for GitOps |
| `api_url`, `token_file`, `ca_file`, `namespace` | the pod's service account | The Kubernetes API and where the edges go |
| `timeout_ms` | `10000` | Per API request |
| `resync_s` | `30` (at least 5) | How often the state is read, missing or changed objects applied again and orphans pruned |
| `prune` | `true` | Delete objects of this fleet whose edge is gone or not deployed |
| `image` | | The `opcua-server` image the edges run (required) |
| `image_pull_policy`, `image_pull_secrets` | `IfNotPresent` | |
| `broker_url` | `hub.fleet.broker.broker_url` | The broker as the edges reach it |
| `broker_secret` | | A Secret with keys `username` and `password` for the edges' broker login (the central server never reads it) |
| `host_id` | that of `sparkplug_connector` | Sparkplug primary host the edges wait for |
| `storage` | | `{size, storage_class}`: a PersistentVolumeClaim per edge for its `config_file`; without it an `emptyDir` (the edge gets its config again from the retained message after a restart) |
| `resources` | requests cpu `10m`, memory `32Mi`; limit memory `256Mi` | Container resources |
| `node_selector`, `tolerations`, `labels` | | For every edge (an edge's own `deploy.node_selector` is merged over it) |
| `log` | level `info` | The edges' `log` section |

An edge opts in with `deploy` in its registry entry:

```json
"deploy": {"enabled": true, "secret": "cell1-ads", "node_selector": {"kubernetes.io/hostname": "ipc-cell1"}}
```

`secret` names a Secret in the namespace with one key per `${secret:<name>}` the edge uses (e.g.
`plc_password`); it is required when the edge references secrets. The values go into the pod as
`secretKeyRef`s, never through the central server. Changing `deploy` does not raise the edge's
config version.

```sh
kubectl -n plant1 create secret generic cell1-ads --from-literal=plc_password='...'
curl -s -X POST $HUB/api/v1/edges/cell1-ads/deploy -H "$AUTH" -d '{"secret":"cell1-ads"}'   # 202
curl -s $HUB/api/v1/edges/cell1-ads -H "$AUTH" | jq .status.deployment
curl -s -X DELETE $HUB/api/v1/edges/cell1-ads/deploy -H "$AUTH"                            # 202
curl -s $HUB/api/v1/edges/cell1-ads/manifests -H "$AUTH"                                   # a List
```

```mermaid
sequenceDiagram
  autonumber
  participant Op as Operator
  participant C as Central server
  participant K as Kubernetes API
  participant Pod as Edge pod
  participant B as MQTT broker
  Op->>C: POST /api/v1/edges/cell1-ads/deploy {"secret":"cell1-ads"}
  C-->>Op: 202, status.deployment pending
  C->>K: apply ConfigMap (bootstrap), PVC (with storage), Deployment
  K->>Pod: start opcua-server with hub.edge
  Pod->>B: subscribe uns/$edge/cell1-ads/config
  B->>Pod: retained signed config
  Pod->>B: status running · Sparkplug births
  loop every resync_s
    C->>K: list Deployments, Pods, ConfigMaps, PVCs
    C->>C: state running · failed (reason) · ...<br/>apply what is missing, prune orphans
  end
```

**Objects.** Per edge, named `opcua-edge-<id>` (lowercased, other characters as `-`, with a hash
suffix when that changed the id or it is too long):

- a **ConfigMap** with the edge's bootstrap file (`hub.edge` with id, broker, the registry's
  public key and host id; the REST API on `127.0.0.1` only; OPC UA on 4840);
- with `storage`, a **PersistentVolumeClaim**;
- a **Deployment** with one replica, strategy `Recreate`, running as uid 10001 with a read-only
  root file system and no capabilities, probed with `healthcheck.sh`, and restarted when its
  ConfigMap changes (a hash annotation).

All carry the labels `app.kubernetes.io/name: opcua-edge`,
`app.kubernetes.io/managed-by: opcua-server-fleet`, `opcua-server.io/fleet: <fleet id>` (from the
registry's public key, so two central servers in one namespace never touch each other's objects)
and the annotation `opcua-server.io/edge-id`. The server applies them with server-side apply
(field manager `opcua-server`) and deletes them with background propagation; deleting an edge
from the registry deletes its objects too.

**State.** Every `resync_s` the server lists the fleet's Deployments, Pods, ConfigMaps and
PersistentVolumeClaims (four requests, whatever the number of edges) and shows per edge, in
`status.deployment` and the `Deployment` property:

| `state` | Meaning |
|---|---|
| `pending` | waiting for the first apply or listing |
| `progressing` | applied, the pod is not ready yet |
| `running` | the pod is ready |
| `failed` | `reason` is the pod's: `ImagePullBackOff`, `CrashLoopBackOff`, `CreateContainerConfigError` (e.g. a missing Secret), ..., or `ProgressDeadlineExceeded` |
| `removing` | undeploy in progress |
| `error` | the API refused (`reason: api_error`, e.g. RBAC with its message), was unreachable (`unreachable`), or the objects cannot be rendered (`invalid`, e.g. secrets without `deploy.secret`) |

Failed requests are retried at the next resync. A failed listing never prunes. `GET /api/v1/fleet`
shows `kubernetes` (namespace, fleet id, `synced`, `last_error`).

**Permissions.** The server's service account needs, in the namespace: `configmaps`,
`persistentvolumeclaims` and `apps/deployments` with `get, list, create, patch, delete`, and
`pods` with `get, list`. The Helm chart creates that Role with
[`fleet.kubernetes.enabled`](deployment/helm.md#deploy-on-click).

### Sizing

An edge holds one PLC connection, its tags and a Sparkplug session. The central server holds every
edge's tags in memory, like any bridge-owned tags; browse stays paged.

Measured with `ci/load-fleet.sh`: simulated Sparkplug edges publish to Mosquitto, the central
server places their tags under `UNS/` through the `{uns}` bridge, and an OPC UA client subscribes to
probe tags and measures how long a change takes from the edge to the client. Each row ran 30 s.
The machine had 4 CPUs, 16 GB, Linux 6.18.44-fc-v1607 (Intel(R) Xeon(R) Processor @ 2.10GHz). Mosquitto, the simulated edges and the measuring client ran on
the same machine.

| Edges | Points each | Tags | Changes/s sent | Delivered/s | RSS MB placed / max | Bytes per tag | CPU cores idle / load | Latency ms p50 / p95 / p99 | Register s / births to tags s | Browse machine folder ms |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 100 | 100 | 10,000 | 1,000 | 1,020 | 88 / 88 | 6,212 | 0.09 / 0.14 | 15.7 / 26.8 / 29.2 | 0.2 / 1.33 | 0.3 |
| 100 | 100 | 10,000 | 10,000 | 10,008 | 88 / 88 | 6,224 | 0.09 / 0.54 | 15.8 / 25.5 / 29.2 | 0.24 / 1.35 | 0.4 |
| 100 | 1,000 | 100,000 | 10,000 | 10,009 | 668 / 668 | 6,707 | 0.09 / 0.71 | 17 / 28 / 30.1 | 1.03 / 14.44 | 2.8 |
| 500 | 200 | 100,000 | 10,000 | 10,010 | 683 / 683 | 6,865 | 0.09 / 0.62 | 16.6 / 29.5 / 79.6 | 1.54 / 12.03 | 1.3 |
| 1,000 | 100 | 100,000 | 10,000 | 10,008 | 689 / 689 | 6,924 | 0.10 / 0.59 | 16.8 / 34 / 97.9 | 2.22 / 11.85 | 0.3 |
| 100 | 1,000 | 100,000 | 50,000 | 44,853 | 668 / 922 | 6,705 | 0.10 / 1.65 | 399.1 / 532.4 / 532.4 | 0.95 / 14.11 | 2.3 |
| 1,000 | 100 | 100,000 | 50,000 | 46,863 | 690 / 1016 | 6,938 | 0.10 / 1.63 | 330.2 / 849.4 / 849.4 | 2.18 / 11.86 | 0.3 |

- *Delivered/s* counts the changes the bridge wrote to OPC UA tags. No change was dropped in any row.
- *Births to tags* is the time from all edges connecting until every tag exists in the address space.
- Moving one edge to another `uns_path` took 0.3–0.6 s with 100 points per edge and 1.4 s with
  1,000. The other edges' tags were not touched.
- One edge process with 1,000 Modbus registers polled every second (1,000 changes/s): 60.2 MB RSS (max 60.2 MB), 0.129 CPU cores.

**Reading the table.** Memory grows with tags, at about 6.5–7 KB per tag, whether they come from
few large or many small edges. 100,000 tags fit in about 700 MB. Up to 10,000 changes/s the server
uses under one core and keeps a change under 30 ms at p95. Around 45,000 changes/s it is at its limit
on this machine: changes queue up and latency rises to 0.3–0.9 s. That is the ceiling for one
central server here.

For planning: 500 edges with 200 tags each, changing 10,000 values a second, need about 1 GB of
memory and one core. Above that, split the edges over several central servers, for example one per
plant area.

To measure on your own hardware (a release build, Mosquitto installed):

```sh
cmake --build server/build --target opcua-server fleet_load
SCENARIOS="500x200@10000" SECONDS_PER=60 ci/load-fleet.sh server/build ./load-report
```

A scenario is `EDGESxPOINTS@CHANGES_PER_SECOND`. `fleet_load` registers the edges, plays them on
the broker (NBIRTH, DBIRTH, then DDATA at the given rate), and measures the central process: RSS,
CPU, changes delivered by the bridge, the latency from publish to an OPC UA data change on a
subscriber, and browse times. The last scenario also runs one real edge with a Modbus PLC served
by the tool.

## Security notes

- Configs are signed with Ed25519; the signature covers the exact config text. An edge never runs a
  config it cannot verify, and it ignores versions it already passed.
- Use broker ACLs: only the central server may publish `uns/$edge/+/config`; each edge may publish
  only its own `uns/$edge/<id>/status` and its Sparkplug topics.
- Keep the signing key in a Secret (`hub.fleet.private_key: "${FLEET_KEY}"`) when the central
  server runs on more than one volume or is restored from backups.
