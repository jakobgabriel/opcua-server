# Tasks

## 1. Server and image

- [x] 1.1 Add `auth.username_password[].password_env` (schema `oneOf` password/password_env, loader, exit 1 when unset); verify `test_e2e` scenario `test_password_env` (unset → exit 1, right/wrong/empty password, anonymous refused)
- [x] 1.2 Exit with status 1 when the config cannot be loaded instead of using defaults; verify the unset-variable case of 1.1
- [x] 1.3 Image: numeric user 10001, `/var/lib/opcua-server/hub`; entrypoint: export `OPCUA_CONFIG`, create the PKI layout; verify `ci/pod-smoke.sh` with an image built from the native binaries
- [ ] 1.4 Build the Alpine image and run `ci/e2e.sh` and `ci/pod-smoke.sh` against it; verify in CI (the sandbox cannot reach the Alpine mirror)

## 2. Kubernetes

- [x] 2.1 Kustomize base, overlays `demo`/`gateway`/`secure`, components `loadbalancer`/`ingress`; verify `ci/k8s-check.sh` (build, kubeconform strict, config validation)
- [x] 2.2 Helm chart with values for config, secrets, nodesets, service, ingress, persistence, network policy, `helm test`, guards; verify `helm lint`, `ci/k8s-check.sh` for every values file and the guards
- [x] 2.3 `ci/pod-smoke.sh`: the pod's security context, mounts and env for each overlay (browse, call, API token, restart keeps state, generated cert, secure login, refusals); verify locally, native examples and test-image examples
- [x] 2.4 Deploy configs validated by `test_gw_core`; verify ctest
- [ ] 2.5 `ci/kind-e2e.sh` in the e2e workflow (chart + `helm test`, overlay, examples through port-forward); verify in CI (pods cannot start in the sandbox)

## 3. Publishing

- [x] 3.1 `release.yml`: image to GHCR (`main`, `sha-`, semver, multi-arch on tags), chart to `oci://ghcr.io/<owner>/charts` on tags; verify actionlint
- [ ] 3.2 First release tag publishes image and chart; verify by pulling both

## 4. Documentation site

- [x] 4.1 `website/` (Docusaurus) reading `docs/`, sidebar groups, Mermaid, local search; verify `npm run build` with broken links as errors
- [x] 4.2 Deployment pages (Docker, Compose, Kubernetes, Helm, production checklist) and a development page; verify `test_docs_examples_validate` (docs/*/*.md) and the Helm/Kustomize examples rendered, kubeconform-checked and validated by `ci/k8s-check.sh`
- [x] 4.3 `docs.yml` builds on PRs and deploys to GitHub Pages from `main`; verify actionlint and a local build
- [x] 4.4 README points to the site and the deployment options; verify every relative link resolves
