# Spec Delta

## ADDED Requirements

### Requirement: Deploy an edge from the registry
With `hub.fleet.kubernetes`, the central part SHALL create and update an edge's Kubernetes objects (a ConfigMap with its bootstrap file, a Deployment, and a PersistentVolumeClaim when storage is configured) when the edge is deployed, using server-side apply with its service account, without blocking the gateway thread.

#### Scenario: Deploy on click
- **WHEN** an operator calls `POST /api/v1/edges/cell1-ads/deploy`
- **THEN** the answer is `202`, the objects `opcua-edge-cell1-ads` are applied in the configured namespace, the edge starts, receives its config and its values appear at its UNS path

#### Scenario: The bootstrap changes
- **WHEN** the image or the broker of `hub.fleet.kubernetes` changes and the central part restarts
- **THEN** every deployed edge's objects are applied again and its pod is replaced

### Requirement: Secrets stay in Kubernetes
The central part SHALL reference an edge's secrets and the broker login only by Secret name and key; it SHALL NOT read Secrets or put secret values into ConfigMaps, manifests or its own files.

#### Scenario: A PLC password
- **WHEN** edge `cell1-ads` references `${secret:plc_password}` and is deployed with `deploy.secret = "cell1-ads"`
- **THEN** its Deployment takes `EDGE_SECRET_0` from key `plc_password` of Secret `cell1-ads`, its bootstrap file maps `plc_password` to `${EDGE_SECRET_0}`, and the value appears in no object the central part writes

### Requirement: Deployment state
The central part SHALL show each deployed edge's deployment state (`pending`, `progressing`, `running`, `failed` with the reason, `removing`, `error` with the API's message) in `status.deployment`, refreshed from list requests every `resync_s`.

#### Scenario: A wrong image
- **WHEN** a deployed edge's pod cannot pull its image
- **THEN** `status.deployment.state` is `failed` with reason `ImagePullBackOff`

#### Scenario: Missing permissions
- **WHEN** the service account may not create Deployments
- **THEN** `status.deployment.state` is `error` with the API's message, and the gateway keeps running

### Requirement: Remove and prune
The central part SHALL delete an edge's objects when it is undeployed (`DELETE /api/v1/edges/{id}/deploy`) or deleted, and SHALL delete objects carrying its fleet label whose edge is not deployed any more, at start and every `resync_s`. It SHALL NOT touch objects of another fleet.

#### Scenario: An edge deleted while the central part was down
- **WHEN** the central part starts and finds a Deployment with its fleet label for an edge that is not in the registry
- **THEN** it deletes that Deployment and its ConfigMap and PersistentVolumeClaim

### Requirement: Manifests without cluster access
The central part SHALL return the objects it would apply for an edge at `GET /api/v1/edges/{id}/manifests`, also when it has no access to a Kubernetes API.

#### Scenario: GitOps
- **WHEN** an operator fetches the manifests of `cell1-ads`
- **THEN** the answer is a Kubernetes `List` with the ConfigMap and Deployment, ready to commit to a repository
