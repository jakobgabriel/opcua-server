# Design: machine folder properties, deploy on click, load test

## Machine folder properties

The machine folder of an edge is where its UNS path ends in the central namespace. For each
`sparkplug-to-opcua` bridge whose name template contains `{uns}`, it is the template up to and
including `{uns}`, expanded: `{root}/{uns}/{metric}` with root `UNS` and UNS path
`Acme/Plant1/Line1/Cell1` gives the folder `UNS/Acme/Plant1/Line1/Cell1`
(NodeId `ns=<hub>;s=folder:UNS/Acme/Plant1/Line1/Cell1`).

Properties (HasProperty, read-only, NodeId `<folder NodeId>#<Name>`):

| Name | DataType | Value |
|---|---|---|
| `EdgeId` | String | the edge id |
| `Kind` | String | PLC connector kind (`ads`, `modbus`, `s7`, `s7plus`) |
| `ConfigVersion` | Int64 | the registry's version (wanted) |
| `AppliedVersion` | Int64 | what the edge reports, empty before its first status |
| `State` | String | `waiting_for_config`, `running`, `rejected`, `offline`, `unknown` |
| `Online` | Boolean | its Sparkplug node is born and not dead |
| `PlcState` | String | the PLC connector's state on the edge |
| `LastSeen` | DateTime | last status, BIRTH or DATA |
| `Deployment` | String | with `hub.fleet.kubernetes`: the deployment state |

How it is built:

- **A generic hook in `gw_ua`**: `gw_ua_set_folder_props(ua, path, props)` registers properties
  for a folder path (`NULL` unregisters). `gw_ua` adds them when the folder exists or is created
  later, writes only changed values, deletes the nodes when the folder goes away (the
  registration stays, so they come back with the folder), and on unregister. Nothing in it knows
  about edges.
- **The registry** works out the folders: on each change of an edge (status, BIRTH, DEATH,
  registry entry, deployment state) and every 2 s (bridges may have been added or rebuilt), it
  expands the `{uns}` prefix of every `sparkplug-to-opcua` bridge for every edge and calls the
  hook. Work is per edge and per bridge, not per tag, so it stays cheap at 100,000 tags.
- **One edge per UNS path.** Two edges at the same path would mix their variables and fight over
  the properties: the registry refuses it with `409 uns_path_in_use`.

### Moving an edge

Adding, deleting or moving an edge changes `{uns}` for that one edge node. The registry queues
the edge ids (debounced 300 ms) and calls the generic `gw_bridges_relocate(type, "{uns}", id)`;
the `sparkplug-to-opcua` bridge removes only that node's tags, status tags and `Rebirth()` and
places them again from a births-only replay subscription to the connector (`+/<node>:#`, dropped
after 3 s). Other edges' tags are not touched, so OPC UA subscriptions on them never see their
nodes disappear. (Rebuilding the whole bridge took about 1 s per change at 10,000 tags and
grows with the fleet.)

## Deploy on click

### Configuration

```json
"fleet": {
  "kubernetes": {
    "image": "ghcr.io/jakobgabriel/opcua-server:1.2.0",
    "namespace": "plant1",
    "broker_url": "mqtts://uns.plant1:8883",
    "broker_secret": "edge-broker",
    "storage": {"size": "64Mi", "storage_class": "local-path"},
    "resources": {"requests": {"cpu": "10m", "memory": "32Mi"}, "limits": {"memory": "128Mi"}},
    "node_selector": {"zone": "cells"},
    "resync_s": 30
  }
}
```

- `api_url`, `token_file`, `ca_file`, `namespace` default to the in-cluster service account
  (`KUBERNETES_SERVICE_HOST`, `/var/run/secrets/kubernetes.io/serviceaccount/...`).
- `broker_url` defaults to `hub.fleet.broker.broker_url`. `broker_secret` names a Secret with keys
  `username` and `password` for the edges' broker login; it is never read by the central server.
- `host_id` defaults to the `host_id` of `hub.fleet.sparkplug_connector`.

An edge entry opts in with `deploy`:

```json
"deploy": {"enabled": true, "secret": "cell1-ads", "node_selector": {"kubernetes.io/hostname": "ipc-cell1"}}
```

`secret` names the Secret holding the values of the edge's `${secret:<name>}` references, one key
per name. Changing `deploy` does not change the edge's config version: the config the edge
receives does not include it.

### Objects

Per edge, named `opcua-edge-<id>` (lowercased, `_` and `.` become `-`; a hash suffix when that
is not unique or too long), all with labels `app.kubernetes.io/name: opcua-edge`,
`app.kubernetes.io/managed-by: opcua-server-fleet`, `opcua-server.io/fleet: <fleet id>` (from the
registry's public key, so two central servers in one namespace never touch each other's
objects) and the annotation `opcua-server.io/edge-id: <id>`:

- **ConfigMap** with `config.json`, the edge's bootstrap file: `hub.edge` (id, broker, the
  registry's public key, host id, `secrets` as `${EDGE_SECRET_<n>}` references), the OPC UA
  endpoint, the API on `127.0.0.1` only, `hub.state_file` on the data volume.
- **PersistentVolumeClaim** with `storage`; without it the data volume is an `emptyDir` (the
  edge then gets its config again from the retained message after a pod restart).
- **Deployment**, one replica, `Recreate`, the image, `--config /etc/opcua-edge/config.json`,
  environment from `secretKeyRef`s (`EDGE_SECRET_<n>`, `EDGE_BROKER_USERNAME`/`PASSWORD`), the
  security context of the Helm chart (non-root, read-only root file system, no capabilities),
  an exec probe on the OPC UA port, and an annotation with the hash of the ConfigMap so a changed
  bootstrap restarts the pod.

### Talking to the API

- **Server-side apply** (`PATCH ...?fieldManager=opcua-server&force=true`, content type
  `application/apply-patch+yaml` with a JSON body) creates or updates each object without reading
  it first; `DELETE` with `propagationPolicy=Background` removes it.
- **A worker thread** owns libcurl and runs requests one after another; results are posted to the
  gateway thread. The gateway thread never blocks on the cluster.
- **Status** comes from four list requests per `resync_s`, not per edge: Deployments, Pods,
  ConfigMaps and PersistentVolumeClaims with the fleet label (the last two so orphans of every
  kind are pruned). Per edge: `pending`, `progressing`, `running`, `failed` (with the pod's waiting
  reason such as `ImagePullBackOff` or `CrashLoopBackOff`, or `ProgressDeadlineExceeded`),
  `removing`, `error` (the API refused: RBAC, validation, with its message).
- **Reconcile**: at start and every `resync_s`, edges whose objects are missing or whose rendered
  objects changed are applied again, and objects with the fleet label whose edge is gone or not
  deployed are deleted (`prune`, default on).
- **Responses are untrusted**: bodies are capped (16 MiB), parsed defensively, and the parser is
  fuzzed.

### REST

| | |
|---|---|
| `POST /api/v1/edges/{id}/deploy` (admin) | `deploy.enabled = true` (body may set `secret`, `node_selector`), apply now; `202` |
| `DELETE /api/v1/edges/{id}/deploy` (admin) | `deploy.enabled = false`, delete the objects; `202` |
| `GET /api/v1/edges/{id}/manifests` (admin) | the objects as a Kubernetes `List`, also without API access |

`DELETE /api/v1/edges/{id}` also deletes the objects. `GET /api/v1/edges/{id}` shows
`status.deployment`.

### Helm

`fleet.kubernetes.enabled` in the chart mounts the service account token and creates a Role and
RoleBinding in the release namespace (or `fleet.kubernetes.namespace`): ConfigMaps,
PersistentVolumeClaims and Deployments (get, list, create, patch, delete), Pods (get, list).

### Testing without a cluster

`server/tests/fixtures/kube_fake.py` is an API server for the requests above (apply, get, list
with label selectors, delete, bearer token and content type checks) and a fake kubelet: for each
Deployment it starts the edge as a process from the ConfigMap and the Secrets' values (ports and
data directory replaced), reports pod phase and waiting reasons (an image named `*bad*` gives
`ImagePullBackOff`, an exiting process `CrashLoopBackOff`), and stops it when the Deployment is
deleted. The e2e deploys an ADS edge with a secret through it and sees its values arrive centrally.

## Load test

`fleet_load` (C, built with the tests) uses the gateway's own MQTT client and Sparkplug encoder:

1. registers `N` edges with `M` points each in the central registry (REST), so `{uns}` places
   them, and measures how long that takes;
2. connects `N` simulated edge nodes (one MQTT session each, with NDEATH will; past 300 edges
   several edges share a session, as libmosquitto's `select()` loop cannot use descriptors above
   1024 in one process), publishes NBIRTH
   and DBIRTH with `M` metrics, and waits until the central server has all `N × M` tags;
3. publishes DDATA at `R` changes per second in total for `T` seconds, spread over the edges;
4. measures the central process: RSS before and after (bytes per tag, per edge), CPU, changes
   delivered per second (the bridge's counters), latency from publish to an OPC UA data change
   notification on a sample of tags (the value carries the send time), the time of a browse page
   of the UNS root and of a machine folder;
5. optionally starts one real edge process with a Modbus PLC of `M` registers (served by the tool)
   and measures its RSS and CPU.

`ci/load-fleet.sh` starts Mosquitto and a central server (release build) and runs scenarios from
100 × 100 to 1,000 × 100 and 100 × 1,000 tags at 10,000 and 50,000 changes per second. It writes
a JSON and Markdown report. The measured numbers and the machine they were measured on go into
`edge-fleet.md` as sizing guidance.

## Not in this change

- Deploying edges to Docker hosts or as systemd units (the manifests endpoint covers GitOps).
- Horizontal scaling of the central server (`add-opcua-aggregation-bridge`).
