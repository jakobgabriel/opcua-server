# Spec Delta

## Purpose

The container image runs unprivileged and on empty volumes, as Kubernetes runs it.

## ADDED Requirements

### Requirement: Numeric non-root user
The image SHALL run as uid 10001 and gid 10001, declared numerically (`USER 10001:10001`).

#### Scenario: runAsNonRoot
- **WHEN** a pod sets `runAsNonRoot: true` without `runAsUser`
- **THEN** the kubelet can verify the user and starts the container

### Requirement: Read-only root filesystem
The server and its entrypoint SHALL run with a read-only root filesystem when `/tmp`, the PKI
directory and the state directory are writable.

#### Scenario: Pod-equivalent run
- **WHEN** the image runs with `--read-only --tmpfs /tmp --cap-drop ALL --user 10001:10001` and volumes for `pki/` and `hub/`
- **THEN** the demo, gateway and secure configurations start and serve clients (`ci/pod-smoke.sh`)

### Requirement: Empty volumes
The entrypoint SHALL create `pki/own`, `pki/trusted`, `pki/issuer` and `pki/crl` when missing, and
generate the certificate into `pki/own` when a secure policy needs one.

#### Scenario: First start of the secure configuration
- **WHEN** the secure configuration starts on an empty volume
- **THEN** `pki/own/server.der` exists and encrypted clients can connect

### Requirement: Graceful stop
On SIGTERM the server SHALL stop within the grace period and the gateway SHALL write pending
state first.

#### Scenario: Restart keeps API changes
- **WHEN** a tag is created through the API and the container is stopped with SIGTERM and started again on the same volume
- **THEN** the tag exists

### Requirement: Published images
Pushes to `main` SHALL publish `ghcr.io/<owner>/opcua-server:main`; tags `vX.Y.Z` SHALL publish
`X.Y.Z`, `X.Y` and `latest` for linux/amd64 and linux/arm64.

#### Scenario: Release tag
- **WHEN** tag `v1.2.3` is pushed
- **THEN** `ghcr.io/<owner>/opcua-server:1.2.3` exists for both platforms
