# Tasks

## 1. Configuration layering
- [ ] 1.1 `srv_cfgsrc.c`: sources, merge (keyed arrays, `$delete`, `$replace`), override paths, typed values, interpolation, masking; unit tests in `test_gw_core`
- [ ] 1.2 `main.c`: repeatable `--config`, `--config-dir`, `--set`, `--print-config`; `--validate` on the effective config; server and gateway read the one effective document
- [ ] 1.3 e2e: an override directory, an environment override and `--set` change the listening port; an unset `${VAR}` exits 1

## 2. Server settings
- [ ] 2.1 Listen URLs, host binding, transport sizes
- [ ] 2.2 Security modes, `client_certificates: trust_list`, `auth.x509`
- [ ] 2.3 Certificate generation in the server (`security.auto_cert`); entrypoint reduced to the PKI layout
- [ ] 2.4 All `limits`, `build_info`, `shutdown_delay_ms`
- [ ] 2.5 LDS registration
- [ ] 2.6 `demo.enabled`, simulator folder/node_id/datatype/square/triangle, no simulator cap
- [ ] 2.7 `log.format: json` for server and gateway; historizing capacity
- [ ] 2.8 Schema and `--validate` cover every new key; e2e checks for modes, trust list, x509, limits, build info, simulators, json logs, auto cert

## 3. Gateway limits
- [ ] 3.1 `hub.limits` wired into HTTP, WebSocket API and connector, routes, bridges, state; 413 test

## 4. Deployment
- [ ] 4.1 Helm: `configOverrides`, `configEnv`, `args`, pass-through pod settings; k8s-check renders and validates them
- [ ] 4.2 Kustomize `config-overrides` component; Compose `OPCUA__` and `conf.d` example
- [ ] 4.3 pod-smoke: secure profile works with in-server certificate generation

## 5. Docs
- [ ] 5.1 Configuration page (layering, merge rules, overrides, interpolation, print-config) and config reference for every new key
- [ ] 5.2 Deployment pages updated; README configuration section
