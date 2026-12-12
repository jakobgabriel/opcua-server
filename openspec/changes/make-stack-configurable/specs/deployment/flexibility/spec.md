# Spec Delta

## Purpose

Exposes the configuration layering in every deployment method, and opens the pod spec for
customisation.

## ADDED Requirements

### Requirement: Entrypoint does not rewrite the config
The container entrypoint SHALL only create the PKI directory layout and execute the server.
Certificate generation SHALL happen in the server.

#### Scenario: Secure profile in the image
- **WHEN** the image runs the secure profile with an empty PKI volume
- **THEN** the server generates its certificate and accepts a secure login, and no temporary config file is written

### Requirement: Helm overrides
The chart SHALL accept:
- **`configOverrides`:** files mounted as the config directory;
- **`configEnv`:** a map rendered as `OPCUA__` environment variables;
- **`args`:** extra server arguments;
- **pass-through pod settings:** `extraContainers`, `initContainers`, `lifecycle`,
  `priorityClassName`, `topologySpreadConstraints`, `podManagementPolicy`, `updateStrategy`,
  `hostNetwork`, `dnsPolicy` and `service.extraPorts`, rendered into the pod or service spec
  unchanged.

#### Scenario: Port override without touching the base config
- **WHEN** the chart is rendered with `configOverrides: {"10-port.json": {"endpoint": {"port": 4841}}}`
- **THEN** the pod mounts the override at `/etc/opcua-server/conf.d`, sets `OPCUA_CONFIG_DIR`, and the rendered config validates

### Requirement: Compose and Kustomize overrides
The Compose files SHALL pass `OPCUA__` variables and an optional `conf.d` directory through.
The Kustomize base SHALL offer a `config-overrides` component that mounts a ConfigMap as the
config directory.

#### Scenario: Kustomize component
- **WHEN** the demo overlay is built with the `config-overrides` component
- **THEN** the StatefulSet mounts the overrides ConfigMap and sets `OPCUA_CONFIG_DIR`
