# Proposal

## Why

`add-edge-fleet-uns` gives one container per PLC and one central namespace, but three things are
still missing before it can run hundreds of PLCs:

- **OPC UA clients cannot see which edge is behind a machine.** A machine folder in the central
  namespace shows only variables. Whether its edge is online, which config version it runs and
  what kind of PLC it talks to is only in the REST API.
- **Every edge is deployed by hand.** Registering a PLC in the registry does not start its
  container; someone writes a Helm release or Deployment for each PLC and keeps it in step with the
  registry. With hundreds of PLCs the registry and the cluster drift apart.
- **Nobody knows how far one central server goes.** The design names planning numbers but none
  were measured: how many edges and tags one central server holds, the memory per tag and per
  edge, the change rate it keeps up with, and the latency to an OPC UA client.

## What Changes

- **Machine folder properties.** The folder at an edge's UNS path in the central namespace gets
  read-only OPC UA properties: `EdgeId`, `Kind`, `ConfigVersion`, `AppliedVersion`, `State`,
  `Online`, `PlcState`, `LastSeen`, and `Deployment` when the edge is deployed by the central
  server. They follow the edge's status. A UNS path can belong to one edge only.
- **Deploy on click.** With `hub.fleet.kubernetes`, the central server creates, updates and
  deletes each edge's Kubernetes objects (ConfigMap with the bootstrap file, Deployment, optional
  PersistentVolumeClaim) from the registry, through the Kubernetes API with its service account.
  `POST /api/v1/edges/{id}/deploy` deploys an edge, `DELETE` removes it, and the edge's status
  shows the pod's state (running, image pull failed, crash loop). Secrets stay in Kubernetes
  Secrets that the central server only references by name. Objects it manages but no longer
  needs are deleted. `GET /api/v1/edges/{id}/manifests` returns the objects for GitOps users who
  do not let the central server write to the cluster. The Helm chart gets the RBAC for it.
- **Load test.** A load generator (`fleet_load`) simulates many edges on the broker, Sparkplug
  births and data at a given rate, and measures the central server: memory per tag and per edge,
  CPU, delivered change rate, latency to an OPC UA subscription, time to browse. It also measures
  one real edge process. `ci/load-fleet.sh` runs a set of scenarios; the results go into the docs
  as sizing guidance.

## Impact

- Runtime: a folder property hook in `gw_ua` (generic), `gw_kube.[ch]` (a small Kubernetes API
  client on its own thread, libcurl), `gw_fleet.c` (folder properties, deployments, REST).
- Config: `hub.fleet.kubernetes`; edge entries get `deploy`. Schemas and OpenAPI.
- Deployment: Helm values `fleet.kubernetes` (Role, RoleBinding, service account token).
- Tests: unit tests for manifests and status parsing; an e2e with a fake Kubernetes API that also
  starts the deployed edges as processes; fuzzing of Kubernetes API responses; a chaos Kubernetes
  API; the load test.
- Docs: `edge-fleet.md` (properties, deploy on click, sizing), `rest-api.md`,
  `config-reference.md`, `deployment/helm.md`, `development.md`, CHANGELOG.
