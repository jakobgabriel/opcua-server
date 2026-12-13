## 1. Machine folder properties
- [ ] 1.1 `gw_ua` folder property hook: register, add on folder creation, update changed values, remove with the folder
- [ ] 1.2 Registry: folders from `{uns}` bridges, properties from status, BIRTH/DEATH, entry and deployment; refresh every 2 s
- [ ] 1.3 `409 uns_path_in_use`
- [ ] 1.4 Tests: properties over OPC UA, updates on stop and new version, removal on delete

## 2. Deploy on click
- [ ] 2.1 `gw_kube`: Kubernetes API client on a worker thread (libcurl, bearer token, CA, capped bodies)
- [ ] 2.2 Manifests: names, labels, ConfigMap bootstrap, Deployment, PVC; secrets only as references
- [ ] 2.3 Apply, delete, status from list requests, reconcile and prune every `resync_s`
- [ ] 2.4 REST: `POST`/`DELETE /edges/{id}/deploy`, `GET /edges/{id}/manifests`, `status.deployment`; schema, OpenAPI
- [ ] 2.5 Fake Kubernetes API with a kubelet that runs edges as processes; e2e
- [ ] 2.6 Fuzz the response parser; chaos Kubernetes API
- [ ] 2.7 Helm: `fleet.kubernetes` (token, Role, RoleBinding)

## 3. Load test
- [ ] 3.1 `fleet_load`: register, simulated edges, births, data at a rate, measurements, real edge footprint
- [ ] 3.2 `ci/load-fleet.sh` with scenarios, JSON and Markdown report
- [ ] 3.3 Run it and put the numbers into the docs

## 4. Docs
- [ ] 4.1 `edge-fleet.md` (properties, deploy on click, sizing), `rest-api.md`, `config-reference.md`, `deployment/helm.md`, `development.md`, CHANGELOG
