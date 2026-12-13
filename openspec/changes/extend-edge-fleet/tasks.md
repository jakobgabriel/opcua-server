## 1. Machine folder properties
- [x] 1.1 `gw_ua` folder property hook: register, add on folder creation, update changed values, remove with the folder
- [x] 1.2 Registry: folders from `{uns}` bridges, properties from status, BIRTH/DEATH, entry and deployment; refresh every 2 s
- [x] 1.3 `409 uns_path_in_use`
- [x] 1.4 Tests: properties over OPC UA, updates on stop and new version, removal on delete

## 2. Deploy on click
- [x] 2.1 `gw_kube`: Kubernetes API client on a worker thread (libcurl, bearer token, CA, capped bodies)
- [x] 2.2 Manifests: names, labels, ConfigMap bootstrap, Deployment, PVC; secrets only as references
- [x] 2.3 Apply, delete, status from list requests, reconcile and prune every `resync_s`
- [x] 2.4 REST: `POST`/`DELETE /edges/{id}/deploy`, `GET /edges/{id}/manifests`, `status.deployment`; schema, OpenAPI
- [x] 2.5 Fake Kubernetes API with a kubelet that runs edges as processes; e2e
- [x] 2.6 Fuzz the response parser; chaos Kubernetes API
- [x] 2.7 Helm: `fleet.kubernetes` (token, Role, RoleBinding)

## 3. Load test
- [x] 3.1 `fleet_load`: register, simulated edges, births, data at a rate, measurements, real edge footprint
- [x] 3.2 `ci/load-fleet.sh` with scenarios, JSON and Markdown report
- [x] 3.3 Run it and put the numbers into the docs
- [x] 3.4 Fix what it found: relocate one edge instead of rebuilding `{uns}` bridges; per-scope index in the
  Sparkplug bridge (BIRTH/DEATH no longer look at every item); folder and pending-value sets in `gw_ua`;
  no per-item copy of BIRTH metrics; `MALLOC_ARENA_MAX=2` in the image

## 4. Docs
- [x] 4.1 `edge-fleet.md` (properties, deploy on click, sizing), `rest-api.md`, `config-reference.md`, `deployment/helm.md`, `development.md`, CHANGELOG
