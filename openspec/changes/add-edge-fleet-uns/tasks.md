## 1. Edge mode
- [x] 1.1 Edge mode (`hub.edge`): bootstrap in the config file; OPC UA serves the edge's own variables; `GET /api/v1/edge` status; registry-made objects are `409 managed`
- [x] 1.2 Load `edge-config.json` at start; start without it in `waiting_for_config`
- [x] 1.3 Resolve `${secret:name}` from the bootstrap file; refuse configs that carry secrets
- [x] 1.4 Build the pipeline from the config: PLC connector, its source bridge, `opcua-to-sparkplug`

## 2. Config distribution
- [x] 2.1 Subscribe `uns/$edge/{edge_id}/config`; check id, version, Ed25519 signature, schema, dry run
- [x] 2.2 Write the file atomically, apply with reconcile (keep the PLC connection when its config is unchanged)
- [x] 2.3 Publish `uns/$edge/{edge_id}/status` retained, also as last will; `rejected` with reasons
- [x] 2.4 Fuzz the config message parser; chaos: corrupt, replayed and unsigned configs

## 3. Central registry
- [x] 3.1 Registry store: one file per edge below the state directory; versions only go up
- [x] 3.2 REST `/api/v1/edges[/{id}[/points|/config]]`, `/api/v1/fleet`, OpenAPI (CSV import/export stays with `add-point-import-export`)
- [x] 3.3 Signing key (generated or from a Secret); publish each edge's config retained on change and on connect
- [x] 3.4 Wanted/applied version, state, last seen per edge; drift between BIRTH and registry

## 4. One namespace
- [x] 4.1 Place registered edges at their UNS path (`{uns}` in `sparkplug-to-opcua` templates) in the hub namespace with string NodeIds
- [ ] 4.2 Machine folder properties (edge id, kind, config version, online)
- [x] 4.3 Writes as DCMD, confirmed when the value returns (`write_back.confirm`), else failed and restored after `timeout_ms`
- [x] 4.4 Unregistered Sparkplug nodes below a separate folder

## 5. Deployment
- [x] 5.1 Helm: one release per PLC with `hub.edge` values, central values with `hub.fleet` (docs; the chart needs no change)
- [ ] 5.2 Phase 2: central creates edge Deployments from the registry (Kubernetes API)

## 6. Tests and docs
- [x] 6.1 e2e: central + broker + two edges (ads, modbus emulators); config change, rejection, replay, restart offline, central restart, UNS move, delete, writes
- [ ] 6.2 Load test: edges and tags per central instance, memory per edge, change rate
- [x] 6.3 Docs `edge-fleet.md` (sidebar), `sparkplug.md`, `deployment`, `rest-api.md`, `config-reference.md`, CHANGELOG
