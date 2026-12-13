# Proposal

## Why

The gateway is meant to connect many PLCs: hundreds per site, thousands across a company. One
process holding every connection does not fit that:

- **Fault isolation.** A crashed driver, a stuck PLC or a bad library (snap7) takes down every
  connection and the OPC UA server with it.
- **Placement.** PLCs sit in cells and network zones the central servers cannot reach. A small
  container next to the PLC connects outbound only, to a broker.
- **Lifecycle.** Adding, updating or restarting one PLC must not touch the others.

The plant's data then flows over a Unified Namespace (MQTT broker, Sparkplug B), and the central
part keeps the one thing OPC UA clients need: one server, one namespace, browsable and writable,
for every machine.

The configuration has to stay manageable at that scale. Tag tables must be in one place, the
central part, as the single source of truth. Each edge container receives its own part, keeps it
in a small local file so it starts and keeps reading its PLC without the central part, and reports
what it runs.

## What Changes

- **Edge mode** of the same image: one PLC connector, its source bridge, a Sparkplug edge
  connector; its OPC UA server serves only the edge's own variables. It boots from a small bootstrap file (identity, broker, the central
  part's public key) plus the config it last received, kept in a local file.
- **Edge registry** in the central part: every edge with its UNS path, connector config, tag table
  (points), poll groups, and the version it should run. REST API, import/export, persisted.
- **Config distribution over the broker**: the central part publishes each edge's config, signed
  and versioned, as a retained message for that edge. The edge checks the signature and schema,
  writes the file, applies the config without a restart, and reports the version it runs. A config
  it refuses leaves the last good one running.
- **One OPC UA namespace by UNS path** in the central part: machines appear under their ISA-95
  path (`Enterprise/Site/Area/Line/Cell/<machine>/...`) from the registry, with stable string
  NodeIds that do not change when an edge is redeployed or moves to another Sparkplug group.
  Reads come from memory; writes go to the PLC as Sparkplug commands and are confirmed by the
  value coming back.
- **Drift detection**: the central part compares an edge's BIRTH with the registry and shows edges
  that run something else than they should.
- **Deploy per PLC**: the Helm chart gets an edge mode (one release per PLC). A later phase lets
  the central part create edge Deployments itself from the registry ("deploy on click").

## Impact

- New: `gw_edge.[ch]` (edge mode: bootstrap, local config file, apply, status), `gw_fleet.[ch]`
  (central registry, publishing, drift), `gw_sign.[ch]` (Ed25519), `gw_link.[ch]` (MQTT session
  for runtime features), the `{uns}` placeholder in `sparkplug-to-opcua`, REST resources
  `/api/v1/edges`, Helm values for an edge per PLC.
- Builds on: Sparkplug host/edge (births, deaths, rebirth, primary host STATE), the PLC bridges,
  `add-telemetry-store-and-forward` (edge buffer), `add-poll-rate-groups`,
  `add-point-import-export`, `add-opcua-aggregation-bridge` (sharding the central part),
  `add-plc-connection-budget`.
- Connectors and bridges stay self-contained; edge mode and the registry are runtime features.
- Docs: a new `edge-fleet.md` page (architecture, bootstrap file, config topic, namespace, scale),
  `sparkplug.md`, `deployment`, `rest-api.md`, `config-reference.md`, schemas, OpenAPI.
