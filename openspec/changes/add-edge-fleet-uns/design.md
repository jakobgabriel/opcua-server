# Design: one container per PLC, a Unified Namespace, one central OPC UA namespace

## Overview

```
 PLC ──► edge container ──┐                          ┌──► central opcua-server ──► OPC UA clients
 PLC ──► edge container ──┼──► MQTT broker (UNS) ◄───┤      (registry, one namespace)   (SCADA, MES,
 PLC ──► edge container ──┘    spBv1.0/… + uns/$edge │                                   historians)
   …   (one per PLC)                                 └──► other UNS consumers (MQTT)
```

- **Edge container**: the same image in edge mode. One PLC connector (`s7`, `s7plus`, `ads`,
  `modbus`, …), its source bridge writing local tags, an `opcua-to-sparkplug` bridge publishing
  them, a `sparkplug` connector in role `edge`. No OPC UA server, a local REST API for health only.
- **Broker**: any MQTT 3.1.1/5 broker, clustered for availability (HiveMQ, EMQX, Mosquitto with a
  bridge). It is the UNS: the current state of every machine, readable by any consumer.
- **Central part**: `opcua-server` with a `sparkplug` connector in role `host`, the edge registry,
  and the UNS placement of the host bridge. It is the only OPC UA server OPC UA clients use.

Sparkplug B carries the data because it already gives what a fleet needs: a BIRTH that declares
every metric with type, unit and range; deaths that mark data stale; rebirth on request; aliases;
and a primary host STATE so edges know whether the central part is listening. The gateway already
implements host and edge.

## Identity

Each edge has one id, unique in the fleet, e.g. `plant1-line3-plc17`. It is:

- the Sparkplug edge node id; the Sparkplug group id comes from the registry (one group per site
  or area, Sparkplug ids may not contain `/`);
- the key in the registry;
- the name of its config and status topics;
- the name of its Helm release and Deployment.

The UNS path (`Enterprise/Site/Area/Line/Cell`) and the machine name are attributes of the edge in
the registry, not of its topic. Moving a PLC to another line changes the registry entry; the edge
keeps its id, its alias table and its broker credentials.

## The edge's files

```
/etc/opcua-edge/bootstrap.json    (read-only, from a ConfigMap/Secret; written once)
/data/edge-config.json            (the last config received and applied; written by the edge)
/data/state.json                  (bdSeq, aliases, applied version; already the hub state file)
/data/buffer/                     (store and forward, add-telemetry-store-and-forward)
```

`bootstrap.json` is all an edge needs to be deployed:

```json
{
  "edge_id": "plant1-line3-plc17",
  "broker": {"url": "mqtts://uns.example:8883", "username": "plant1-line3-plc17",
             "password": "${EDGE_BROKER_PASSWORD}", "ca": "/etc/opcua-edge/ca.pem"},
  "central": {"host_id": "central", "public_key": "ed25519:9b2f…"},
  "secrets": {"plc_password": "${PLC_PASSWORD}"}
}
```

`edge-config.json` is the edge's part of the registry, as received:

```json
{
  "edge_id": "plant1-line3-plc17",
  "version": 42,
  "issued": "2026-12-13T10:00:00Z",
  "sparkplug": {"group_id": "Plant1", "edge_node_id": "plant1-line3-plc17"},
  "connector": {"kind": "s7plus", "config": {"host": "10.3.17.10", "password": "${secret:plc_password}"}},
  "points": [
    {"name": "Motor", "address": "Data.motor", "expand": true, "writable": true, "poll_group": "fast"},
    {"name": "Temp", "address": "Data.temperature", "unit": "°C", "poll_group": "slow"}
  ],
  "poll_groups": {"fast": 100, "slow": 1000},
  "signature": "ed25519:…"
}
```

- **Secrets never travel in the config.** A config references them (`${secret:name}`), and the
  edge resolves them from its bootstrap file (from a Kubernetes Secret or the environment).
- **Startup without the central part.** The edge starts from `edge-config.json` when it exists, so
  a restarted edge reads its PLC and buffers data while the broker or the central part is down.
  Without the file (first start) it waits for its config and reports `waiting_for_config`.

## Config distribution

Topics, outside the Sparkplug namespace (`spBv1.0/` is reserved by the specification):

| Topic | Publisher | Retained | Content |
|---|---|---|---|
| `uns/$edge/{edge_id}/config` | central | yes, QoS 1 | the signed config above |
| `uns/$edge/{edge_id}/status` | edge | yes, QoS 1, also its last will | `{"applied": 42, "state": "running", "errors": [], "since": …}` |

Flow:

1. An operator changes a tag table in the central part (REST, import, UI). The registry stores the
   change, gives the edge's config the next version, signs it and publishes it retained.
2. The edge receives it (now, or on its next connect, because it is retained), and checks: its own
   `edge_id`, a version newer than the applied one, the signature against the bootstrap key, the
   schema, and a dry run of the connector and bridge validation.
3. It writes the file atomically (temporary file, `fsync`, rename), applies it with the existing
   reconcile (only changed points are touched, the PLC connection stays up when the connector
   config did not change), and publishes its status with `applied: 42`.
4. The new tag table goes out as a new DBIRTH; the central part's namespace follows.
5. A config the edge refuses (bad signature, schema, validation) is not written. The edge keeps
   running the last good one and reports `state: "rejected"` with the reasons.

The central part shows per edge: wanted version, applied version, state, last seen. Edges whose
BIRTH does not match the registry (a metric missing, a different type) are flagged as drifted.

Why over the broker and not by the edge pulling from the central REST API: the edge already holds
a broker connection, it connects outbound only (zones, firewalls), a retained message reaches an
edge that was offline when the change was made, and the central part does not need to be
reachable from every cell. The REST API stays the way operators and tools change the registry.

Why signed: a config decides which addresses are written. Broker ACLs (an edge may read only its
own config topic and publish only its own Sparkplug node and status topic) are necessary but sit
outside the gateway; a signature checked against a key the edge got at deployment makes a forged
or replayed config useless even with a misconfigured broker. Versions only go up, so an old
config cannot be replayed.

## One namespace in the central part

Today `sparkplug-to-opcua` places tags at `{root}/{group}/{node}/{device}/{metric}`. With the
registry it places them at the edge's UNS path instead:

```
Objects/Hub/UNS/Enterprise/Plant1/Assembly/Line3/Cell2/PLC17/Motor/speed
```

- **NodeIds** are string NodeIds in one namespace, the gateway namespace `urn:opcua-server:hub`,
  built from the UNS path: `ns=<hub>;s=UNS/Plant1/Assembly/Line3/Cell2/PLC17/Motor/speed`. The
  placement is the `{uns}` placeholder of the `sparkplug-to-opcua` name template
  (`{root}/{uns}/{metric}`), resolved by the edge's node id through a runtime hook. They do not depend on the
  Sparkplug group, the edge's container or its aliases, so clients keep their subscriptions when
  an edge is redeployed.
- **Folders** are ISA-95 levels from the registry; each machine folder carries the edge's
  properties (edge id, PLC kind, applied config version, online).
- **Types** come from the BIRTH (datatype, unit as `EngineeringUnits`, range as `EURange`,
  writable from the registry's `writable`).
- **Quality**: NDEATH, DDEATH or the edge's status going offline make the machine's values
  `UncertainLastUsableValue`; the PLC connector's own quality (PLC in STOP, a bad address) arrives
  per metric with the Sparkplug `Quality` property, as today.
- **Reads** are answered from memory: no OPC UA read goes to a PLC. **Writes** become DCMD to the
  edge, which writes the PLC. Bridge writes into OPC UA are asynchronous (the OPC UA write is
  accepted at once); with `write_back.confirm` the write counts as done when the new value comes
  back in DDATA, else after `write_back.timeout_ms` it is recorded as `write_failed` and the node
  shows its previous value again. Sparkplug has no write acknowledgement; the returning value is
  the acknowledgement.
- **Browse** stays in memory and paged, as for 100,000 PLC symbols today.

Edges not in the registry (a test edge, a third-party Sparkplug node) can still be placed by the
plain `{group}/{node}` rule below a separate folder, so nothing on the broker is hidden.

## Persistence

- **Central, single source of truth**: the registry (edges, UNS paths, connector configs, tag
  tables, poll groups, versions). Stored as one file per edge below the state directory
  (`state/edges/{edge_id}.json`), so changing one PLC rewrites one small file and not a file of
  millions of points. Exported and imported as JSON or CSV (`add-point-import-export`).
- **Central, last values**: not needed for correctness. After a restart the central part requests
  rebirths (Sparkplug primary host STATE), and every edge publishes its current values. An optional
  write-behind snapshot shortens the gap.
- **Edge**: the received config file, the Sparkplug state, and the store-and-forward buffer. An
  edge is disposable: delete it, deploy it again with the same bootstrap file, and it receives its
  config again.

## Deployment

- **Phase 1**: Helm `mode: edge`, one release per PLC, values = the bootstrap file. Any GitOps tool
  can then deploy hundreds of edges from a list.
- **Phase 2**: the central part, given a Kubernetes service account, creates and deletes edge
  Deployments, Secrets and ConfigMaps from the registry ("deploy on click"), and shows their pod
  state next to their Sparkplug state.
- Resource budget per edge: one process, one PLC, an OPC UA server on its own variables only. Target (to measure, task 6.2):
  below 20 MB RSS and a few millicores at 1,000 points per second.

## Scale

Planning numbers to verify with a load test (task 6.2):

| | Small | Large |
|---|---|---|
| Edges (PLCs) | 200 | 2,000 |
| Tags per edge | 500 | 2,000 |
| Tags in the central namespace | 100,000 | 4,000,000 |
| Changes per second, central | 20,000 | 200,000 |

The small case fits one central instance. The large case does not fit one OPC UA server: shard the
central part by Sparkplug group (one central instance per site), and put an aggregating server
(`add-opcua-aggregation-bridge`) or a site-level OPC UA endpoint per shard in front of clients.
The registry stays one, and each shard serves the edges of its groups.

## Alternatives considered

- **Plain MQTT with JSON instead of Sparkplug**: simpler payloads, but no BIRTH (types, units,
  writable), no death certificate, no rebirth. The central part would have to rebuild them, and
  every consumer would have to agree on a schema. `mqtt-to-opcua` stays available for third-party
  publishers.
- **Edges with their own OPC UA servers, aggregated centrally**: keeps OPC UA end to end, but every
  central read and subscription crosses into the cell, needs an inbound connection to each edge,
  and gives non-OPC UA consumers nothing. Kept as an option for single machines
  (`add-opcua-aggregation-bridge`).
- **Edges pulling config over HTTP**: needs the central part reachable from every cell and a poll
  interval; the retained message gives the same with the connection the edge already has.

## Decisions taken while building

- **Registry changes** use the existing `admin` role; reading is `viewer`.
- **UNS paths** are free `/`-separated paths, no fixed depth.
- **No plain-JSON MQTT mirror** in this change; an `opcua-to-mqtt` bridge in the central part can
  provide one.
- **The edge keeps its OPC UA server.** The edge's pipeline is PLC → `<kind>-to-opcua` →
  local OPC UA variables → `opcua-to-sparkplug`, reusing the existing bridges unchanged; the
  bridges reach each other through the built-in `local` connector, so the server stays. It serves
  only the edge's variables and is useful for diagnosis on site.
- **The four objects an edge builds** (connector `plc`, bridge `points`, connector `uns`, bridge
  `publish`) have origin `edge`; the edge's REST API refuses to change them (`409 managed`) and
  they are not written to its state file.
- **The dry run** before applying is the schema and the connector and bridge checks
  (`gw_conns_check`, `gw_bridges_check`). Checks that need the PLC happen while applying; if
  applying fails, the previous config is restored and the new one reported `rejected`.
- **The registry module** is `gw_fleet.[ch]`; signing is `gw_sign.[ch]` (Ed25519 through
  OpenSSL); the MQTT session that both the registry and the edge use is `gw_link.[ch]`.
- **Not in this change**: CSV import/export (`add-point-import-export`), machine folder properties
  (task 4.2), Helm-created edge Deployments (phase 2) and the load test (task 6.2).
