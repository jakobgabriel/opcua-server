---
sidebar_position: 3
---

# Kubernetes

Plain manifests with Kustomize are in [`deploy/kubernetes`](../../deploy/kubernetes). The same
workload as a Helm chart is described in [Helm](helm.md).

## What gets deployed

```mermaid
flowchart LR
  subgraph ns["namespace"]
    svc["Service opcua-server<br/>4840 opc.tcp · 8080 http"]
    hl["Service opcua-server-headless"]
    sts["StatefulSet opcua-server<br/>replicas: 1"]
    pod["Pod opcua-server-0"]
    cm["ConfigMap<br/>config.json"]
    sec["Secret<br/>tokens · passwords"]
    pvc["PVC data-opcua-server-0<br/>pki/ · hub/"]
  end
  svc --> pod
  hl --> pod
  sts --> pod
  cm --> pod
  sec -. envFrom .-> pod
  pvc --> pod
```

| Decision | Why |
|---|---|
| **StatefulSet, one replica** | The address space, the gateway's state, its MQTT client ids and Sparkplug sessions belong to one process. Two replicas would publish under the same identities. Kubernetes restarts the pod; state survives on the volume. The old pod stops before the new one starts, so a broker never sees two sessions with one client id. |
| **TCP probes on 4840** | They work with every security and auth setting. `/readyz` is not a probe: it turns 503 when a broker is down, and that must not take the OPC UA endpoint out of the Service. Use it for monitoring. |
| **Hardened pod** | uid/gid 10001, `runAsNonRoot`, read-only root filesystem, all capabilities dropped, `RuntimeDefault` seccomp, no service-account token, `/tmp` as a memory volume. |
| **Volume** | One claim (1 Gi), mounted as `pki/` (generated certificate) and `hub/` (gateway state). |
| **Secrets as environment** | API tokens (`token_env`) and OPC UA passwords (`password_env`) come from the Secret `opcua-server-secrets`. A variable the config names but the Secret lacks stops the server: it never starts with an empty password. |

## Variants

| Overlay | Config | Secret |
|---|---|---|
| [`overlays/demo`](../../deploy/kubernetes/overlays/demo) | open demo (anonymous, `None`) | none |
| [`overlays/gateway`](../../deploy/kubernetes/overlays/gateway) | demo + gateway on 8080, admin and viewer tokens, user `operator` | `HUB_ADMIN_TOKEN`, `HUB_VIEWER_TOKEN`, `OPCUA_OPERATOR_PASSWORD` |
| [`overlays/secure`](../../deploy/kubernetes/overlays/secure) | `Basic256Sha256` and `Aes128_Sha256_RsaOaep` only, users `admin` and `operator` | `OPCUA_ADMIN_PASSWORD`, `OPCUA_OPERATOR_PASSWORD` |

| Component | Adds |
|---|---|
| [`components/loadbalancer`](../../deploy/kubernetes/components/loadbalancer) | Service `opcua-server-external` of type LoadBalancer for OPC UA |
| [`components/ingress`](../../deploy/kubernetes/components/ingress) | Ingress for the HTTP API (REST, SSE, WebSocket), long proxy timeouts |
| [`components/config-overrides`](../../deploy/kubernetes/components/config-overrides) | config layers from the ConfigMap `opcua-server-config-overrides`, mounted at `/etc/opcua-server/conf.d` and merged over the overlay's `config.json` |

## Install

```bash
kubectl create namespace opcua

# demo
kubectl apply -n opcua -k deploy/kubernetes/overlays/demo

# gateway: put real values into secrets.env first (it is git-ignored)
cp deploy/kubernetes/overlays/gateway/secrets.env.example deploy/kubernetes/overlays/gateway/secrets.env
$EDITOR deploy/kubernetes/overlays/gateway/secrets.env
kubectl apply -n opcua -k deploy/kubernetes/overlays/gateway

kubectl -n opcua rollout status statefulset/opcua-server
kubectl -n opcua port-forward svc/opcua-server 4840:4840 8080:8080
```

The image defaults to `ghcr.io/jakobgabriel/opcua-server:main`. Pin a release in your overlay:

```yaml
images:
  - name: ghcr.io/jakobgabriel/opcua-server
    newTag: "1.0.0"
```

## Your own overlay

Keep a small overlay in your GitOps repository that points at this one and brings its own
configuration:

```yaml
# kustomization.yaml
apiVersion: kustomize.config.k8s.io/v1beta1
kind: Kustomization
namespace: opcua
resources:
  - https://github.com/jakobgabriel/opcua-server//deploy/kubernetes/base?ref=main
components:
  - https://github.com/jakobgabriel/opcua-server//deploy/kubernetes/components/loadbalancer?ref=main
configMapGenerator:
  - name: opcua-server-config
    behavior: replace
    files:
      - config.json
secretGenerator:
  - name: opcua-server-secrets
    envs:
      - secrets.env
images:
  - name: ghcr.io/jakobgabriel/opcua-server
    newTag: main
patches:
  - target: {kind: StatefulSet, name: opcua-server}
    patch: |
      - op: replace
        path: /spec/volumeClaimTemplates/0/spec/resources/requests/storage
        value: 5Gi
```

Check the configuration before you apply it:

```bash
docker run --rm -v "$PWD/config.json:/c.json:ro" --entrypoint opcua-server \
  ghcr.io/jakobgabriel/opcua-server:main --validate /c.json
```

With a secret manager (External Secrets, Sealed Secrets, Vault), create a Secret named
`opcua-server-secrets` with the same keys instead of the `secretGenerator`.

### Site differences as layers

Instead of copying an overlay's `config.json` per site, add the `config-overrides` component and
replace its example layer with your own (see [Configuration](../configuration.md) for the merge
rules):

```yaml
# kustomization.yaml of a site
resources:
  - ../../overlays/secure
components:
  - ../../components/config-overrides
configMapGenerator:
  - name: opcua-server-config-overrides
    behavior: replace
    files: [10-site.json]
```

Single values can also be set as `OPCUA__` variables (`OPCUA__log__level=debug`) with a patch on
the container's `env`.

## Reaching the server

**Inside the cluster:** `opc.tcp://opcua-server.<namespace>.svc:4840` and
`http://opcua-server.<namespace>.svc:8080`.

**OPC UA from outside:** opc.tcp is raw TCP, so an HTTP Ingress cannot carry it. Use the
`loadbalancer` component (or a NodePort). The server answers GetEndpoints with the URL the
client used, so clients that connect through the load balancer's name get that name back; no
hostname setting is needed. Certificates: the generated certificate names the `app_uri`; clients
that check the host name need a certificate with the external name, which you provide through
`security.cert_file`/`key_file` and a mounted Secret.

**HTTP API from outside:** the `ingress` component, or any Ingress or Gateway API route to port
`http`. SSE and WebSocket connections stay open for a long time; raise the proxy timeouts.

## Operating

| Task | How |
|---|---|
| Change the configuration | Edit `config.json` and apply: the ConfigMap name changes (hash suffix), so the pod restarts with it |
| Rotate a token or password | Update the Secret, then `kubectl -n opcua rollout restart statefulset/opcua-server` |
| Logs | `kubectl -n opcua logs statefulset/opcua-server` |
| Gateway status | `curl -H "Authorization: Bearer …" http://…:8080/readyz` and `/api/v1/connectors` |
| Back up | the PVC (`pki/` holds the server certificate that clients trust, `hub/state.json` the API changes) |
| Upgrade | change the image tag and apply; the StatefulSet replaces the pod |

## Troubleshooting

| Symptom | Cause |
|---|---|
| Pod exits at start, log `environment variable … (password_env) is not set` or `token_env` | the Secret lacks a variable the config names |
| Pod exits at start with a schema error | the configuration is invalid: run `--validate` |
| `CreateContainerConfigError: … non-numeric user` | an image older than uid 10001; use a current image or set `runAsUser: 10001` |
| Pod not ready, port 4840 closed | `config.endpoint.port` is not 4840 |
| `/readyz` 503 | a connector or bridge is failing; see `failing` in the response, the pod still serves OPC UA |
| Gateway state not written | the volume is not writable for gid 10001 (`fsGroup`) |

## Tests

| Script | Checks |
|---|---|
| [`ci/k8s-check.sh`](../../ci/k8s-check.sh) | every overlay and component builds and passes kubeconform (strict); the Helm chart lints and renders for each values file; every rendered config, with its layers and `OPCUA__` variables, passes `--validate`; the chart's guards |
| [`ci/pod-smoke.sh`](../../ci/pod-smoke.sh) | the image run with the pod's user, read-only filesystem, capabilities, mounts and Secret for each overlay: clients connect, tokens and passwords from the Secret work, wrong ones are refused, state survives a SIGTERM restart, the certificate is generated on the volume |
| [`ci/kind-e2e.sh`](../../ci/kind-e2e.sh) | in a kind cluster: the chart with `helm test`, the demo overlay, clients through port-forwards |

All three run in the `e2e` workflow.
