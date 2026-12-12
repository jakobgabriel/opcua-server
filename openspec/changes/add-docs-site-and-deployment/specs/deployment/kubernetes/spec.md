# Spec Delta

## Purpose

Runs opcua-server on Kubernetes with Kustomize or Helm.

## ADDED Requirements

### Requirement: Workload
The manifests SHALL run the server as a StatefulSet with one replica, a volume claim for the PKI
and the gateway state, the config from a ConfigMap at `/etc/opcua-server/conf/config.json`, secret
environment variables from a Secret, and the security context of design D5.

#### Scenario: Demo overlay
- **WHEN** `kubectl apply -k deploy/kubernetes/overlays/demo` runs in a namespace
- **THEN** the pod becomes ready and an OPC UA client reaches `Demo` through the Service on port 4840

### Requirement: Probes
Startup, liveness and readiness probes SHALL check TCP port 4840; `/readyz` SHALL NOT be a probe.

#### Scenario: Broker outage
- **WHEN** a configured MQTT broker is unreachable
- **THEN** the pod stays ready and OPC UA clients keep their connections

### Requirement: Variants
Kustomize SHALL offer overlays `demo` (anonymous), `gateway` (API on 8080, tokens and an OPC UA
password from a Secret) and `secure` (encrypted endpoints only, passwords from a Secret), and
components `loadbalancer` and `ingress`. The Helm chart SHALL offer the same through values
(`config`, `secretEnv`/`existingSecret`, `service.type`, `ingress`, `persistence`, `nodesets`,
`networkPolicy`).

#### Scenario: Gateway chart
- **WHEN** the chart is installed with `ci/gateway-values.yaml`
- **THEN** `helm test` passes, `/healthz` answers, and the API accepts the token from the Secret

### Requirement: Chart guards
The chart SHALL refuse to render when `config.endpoint.port` is not 4840, when `config.hub.listen`
does not use port 8080, or when `ingress.enabled` is set without `config.hub`.

#### Scenario: Wrong port
- **WHEN** `helm template` runs with `--set config.endpoint.port=5000`
- **THEN** it fails with a message that names `service.opcuaPort`

### Requirement: Checked manifests
Every overlay, component and values file SHALL render, pass kubeconform in strict mode, and
render a config that passes `opcua-server --validate` (`ci/k8s-check.sh`).

#### Scenario: CI
- **WHEN** the e2e workflow runs
- **THEN** `ci/k8s-check.sh` and `ci/kind-e2e.sh` pass
