# Tasks

## 1. Configuration layering
- [x] 1.1 `gw_cfgsrc.c` (planned as `srv_cfgsrc.c`; in the gateway library so `test_gw_core` reaches it): sources, merge (keyed arrays, `$delete`, `$replace`), override paths, typed values, interpolation, masking; unit tests in `test_gw_core`
- [x] 1.2 `main.c`: repeatable `--config`, `--config-dir`, `--set`, `--print-config`; `--validate` on the effective config; server and gateway read the one effective document
- [x] 1.3 e2e: an override directory, an environment override and `--set` change the listening port; an unset `${VAR}` exits 1

## 2. Server settings
- [x] 2.1 Listen URLs, host binding, transport sizes
- [x] 2.2 Security modes, `client_certificates: trust_list`, `auth.x509`
- [ ] 2.3 Certificate generation in the server (`security.auto_cert`); entrypoint reduced to the PKI layout
- [x] 2.4 All `limits`, `build_info`, `shutdown_delay_ms`
- [ ] 2.5 LDS registration
- [x] 2.6 `demo.enabled`, simulator folder/node_id/datatype/square/triangle, no simulator cap
- [ ] 2.7 `log.format: json` for server and gateway; historizing capacity
- [x] 2.8 Schema and `--validate` cover every new key; e2e checks for modes, trust list, x509, limits, build info, simulators, json logs, auto cert

## 3. Gateway limits
- [x] 3.1 `hub.limits` wired into HTTP, WebSocket API and connector, routes, bridges, state; 413 test

## 4. Deployment
- [x] 4.1 Helm: `configOverrides`, `configEnv`, `args`, pass-through pod settings; k8s-check renders and validates them
- [x] 4.2 Kustomize `config-overrides` component; Compose `OPCUA__` and `conf.d` example
- [ ] 4.3 pod-smoke: secure profile works with in-server certificate generation

## 5. Docs
- [x] 5.1 Configuration page (layering, merge rules, overrides, interpolation, print-config) and config reference for every new key
- [x] 5.2 Deployment pages updated; README configuration section

## Open
- 2.3: the certificate generation is verified by e2e (written once, reused, key mode 0600); the reduced entrypoint was only checked on the host, because the image could not be rebuilt in this environment (no access to the Alpine mirror). CI builds it.
- 2.5: LDS registration is implemented but has no automated test (it needs an LDS).
- 2.7: JSON logs are verified by e2e; the historizing capacities are only schema-validated.
- 4.3: pod-smoke was not run (it needs the rebuilt image).
