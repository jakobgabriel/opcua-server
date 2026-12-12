# Design

## D1. One replica, StatefulSet

The address space, the gateway's state file and its MQTT client ids and Sparkplug sessions
(bdSeq) belong to one process. Two replicas would publish under the same identities and diverge.
The workload is a StatefulSet with `replicas: 1`: a stable pod name, a volume claim template for
the PKI and state, and no rolling overlap (the old pod stops before the new one starts, so the
broker never sees two sessions with one client id). High availability comes from Kubernetes
restarting the pod; the state survives on the volume.

## D2. TCP probes, not `/readyz`

`/readyz` turns 503 when a connector is down. As a readiness probe it would remove the OPC UA
endpoint from the Service whenever a broker is unreachable, cutting off OPC UA clients that do
not need the broker. Probes use TCP on 4840 (they also work for configs without anonymous or
`None` endpoints, which the healthprobe cannot log into); `/readyz` is for monitoring.

## D3. OPC UA outside the cluster

opc.tcp is a binary TCP protocol: an HTTP Ingress cannot carry it. It is exposed with a
LoadBalancer or NodePort Service. open62541 answers GetEndpoints with the URL the client used,
so clients that connect through the Service's external name get that name back; no advertised
hostname setting is needed. The HTTP API (REST, SSE, WebSocket) may go through an Ingress with
long proxy timeouts.

## D4. Secrets

API tokens already come from environment variables (`token_env`). OPC UA passwords get the same
mechanism (`password_env`). Manifests put both into one Secret consumed with `envFrom`. A
variable that is named but not set stops the server: falling back to an empty password or to
the anonymous defaults would open the server silently.

## D5. Security context

Non-root (uid/gid 10001, numeric in the image so `runAsNonRoot` can be enforced), read-only root
filesystem, all capabilities dropped, `RuntimeDefault` seccomp, `/tmp` as a memory `emptyDir`
(the entrypoint writes the effective config there), the volume group-owned through `fsGroup`.

## D6. Kustomize and Helm

Both are offered: Kustomize for GitOps repositories that patch plain YAML, Helm for teams that
install charts. They render the same workload; `ci/k8s-check.sh` checks both, and every config
they ship passes `opcua-server --validate`.

## D7. Docusaurus reads `docs/`

The site's content directory is the repository's `docs/` (Docusaurus `path: '../docs'`), so the
Markdown files stay readable on GitHub and there is one copy. Front matter adds titles and
sidebar positions; links between pages stay relative `.md` links, which both GitHub and
Docusaurus resolve. Mermaid diagrams render in the site.

## Verification limits

This change was developed in a sandbox where containers cannot be nested and pod sandboxes
cannot be created, and where the Alpine package mirror is not reachable. There the image was
assembled from the native build for `ci/pod-smoke.sh`, the manifests were checked statically,
and the kind deployment (`ci/kind-e2e.sh`) and the Alpine image build run only in CI.
