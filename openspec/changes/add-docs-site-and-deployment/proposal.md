# Proposal

## Why

The project is one C binary with a gateway to MQTT, Sparkplug B, WebSocket and REST, but its
documentation is a folder of Markdown files and its only deployment path is Docker Compose.
Teams that run it in a plant need a documentation site they can browse and search, and a
supported way to run it on Kubernetes: manifests and a Helm chart that follow cluster security
defaults, keep secrets out of config files, and are tested.

## What Changes

- **Documentation site** (`website/`, Docusaurus): every page of `docs/` (getting started,
  architecture, protocols, methods, bridges, connectors, REST/WebSocket API, configuration,
  security, PubSub, Sparkplug) plus new deployment pages (Docker, Docker Compose, Kubernetes
  with Kustomize, Helm, production checklist) and a development page (build, tests, CI). The
  site builds in CI and is published to GitHub Pages from `main`. `docs/` stays the single source
  of the content.
- **Kubernetes manifests** (`deploy/kubernetes`): a Kustomize base (single-replica StatefulSet,
  Service, headless Service, ServiceAccount, ConfigMap) and overlays `demo`, `gateway`, `secure`,
  plus components `loadbalancer` (OPC UA outside the cluster) and `ingress` (HTTP API).
- **Helm chart** (`deploy/helm/opcua-server`): the same workload, the config as a values object,
  secret environment variables, NodeSet files, Service type, Ingress, NetworkPolicy,
  persistence, `helm test`.
- **Secrets from the environment for OPC UA users**: `auth.username_password[].password_env`,
  like the gateway's `token_env`. A missing variable stops the server.
- **Fail closed on config errors**: when the config cannot be loaded the server exits instead of
  starting with the built-in (anonymous) defaults. **BREAKING** only for setups that relied on
  that fallback.
- **Container image**: fixed numeric user 10001 (Kubernetes `runAsNonRoot`), the entrypoint
  creates the PKI layout on an empty volume and no longer fails when `OPCUA_CONFIG` is unset.
- **Publishing**: the image is pushed to GHCR (`main`, `sha-…`, semver tags, multi-arch on
  tags) and the chart to `oci://ghcr.io/<owner>/charts` on tags.
- **Tests**: `ci/pod-smoke.sh` (the image run as the pod spec runs it), `ci/k8s-check.sh`
  (Kustomize, Helm, kubeconform, config validation), `ci/kind-e2e.sh` (chart and overlay in a
  kind cluster), a `password_env` scenario in `test_e2e`, and deploy configs in `test_gw_core`.

## Impact

- New: `website/`, `deploy/`, `ci/pod-smoke.sh`, `ci/k8s-check.sh`, `ci/kind-e2e.sh`,
  `.github/workflows/release.yml`, `.github/workflows/docs.yml`.
- Changed: `server/src/main.c`, `server/src/srv_config.c`, config schema, `docker/Dockerfile`,
  `docker/entrypoint.sh`, `.github/workflows/e2e.yml`, `docs/`, `README.md`.
