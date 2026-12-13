## 1. Edge mode
- [ ] 1.1 `mode: edge`: bootstrap file, no OPC UA server, local REST API for health only
- [ ] 1.2 Load `edge-config.json` at start; start without it in `waiting_for_config`
- [ ] 1.3 Resolve `${secret:name}` from the bootstrap file; refuse configs that carry secrets
- [ ] 1.4 Build the pipeline from the config: PLC connector, its source bridge, `opcua-to-sparkplug`

## 2. Config distribution
- [ ] 2.1 Subscribe `uns/$edge/{edge_id}/config`; check id, version, Ed25519 signature, schema, dry run
- [ ] 2.2 Write the file atomically, apply with reconcile (keep the PLC connection when its config is unchanged)
- [ ] 2.3 Publish `uns/$edge/{edge_id}/status` retained, also as last will; `rejected` with reasons
- [ ] 2.4 Fuzz the config message parser; chaos: corrupt, replayed and unsigned configs

## 3. Central registry
- [ ] 3.1 Registry store: one file per edge below the state directory; versions only go up
- [ ] 3.2 REST `/api/v1/edges[/{id}[/points]]`, OpenAPI, import/export (JSON, CSV)
- [ ] 3.3 Signing key (generated or from a Secret); publish each edge's config retained on change and on connect
- [ ] 3.4 Wanted/applied version, state, last seen per edge; drift between BIRTH and registry

## 4. One namespace
- [ ] 4.1 Place registered edges at their UNS path in `urn:opcua-server:uns` with string NodeIds
- [ ] 4.2 Machine folder properties (edge id, kind, config version, online)
- [ ] 4.3 Writes as DCMD, answered when the value returns or with `BadTimeout`
- [ ] 4.4 Unregistered Sparkplug nodes below a separate folder

## 5. Deployment
- [ ] 5.1 Helm `mode: edge` (one release per PLC) and an example with many edges
- [ ] 5.2 Phase 2: central creates edge Deployments from the registry (Kubernetes API)

## 6. Tests and docs
- [ ] 6.1 e2e: central + broker + three edges (s7plus, ads, modbus emulators); config change, rejection, restart offline, central restart, writes
- [ ] 6.2 Load test: edges and tags per central instance, memory per edge, change rate
- [ ] 6.3 Docs `edge-fleet.md` (sidebar), `sparkplug.md`, `deployment`, `rest-api.md`, `config-reference.md`, CHANGELOG
