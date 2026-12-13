---
sidebar_position: 4
---

# Helm

The chart [`deploy/helm/opcua-server`](../../deploy/helm/opcua-server) deploys the workload
described in [Kubernetes](kubernetes.md): a single-replica StatefulSet with a volume, Services,
the configuration as a ConfigMap and secrets as environment variables.

## Install

From the repository:

```bash
helm install opcua deploy/helm/opcua-server -n opcua --create-namespace
helm test opcua -n opcua
kubectl -n opcua port-forward svc/opcua-opcua-server 4840:4840
```

Released charts are pushed to GHCR as OCI artifacts (from tag `v0.1.0` on):

```bash
helm install opcua oci://ghcr.io/jakobgabriel/charts/opcua-server --version 0.1.0 -n opcua --create-namespace
```

## The configuration

`config` is the server's configuration file as a YAML object; the chart renders it to JSON. The
default is the open demo. Everything in the [Configuration reference](../config-reference.md)
can go there, including the gateway (`config.hub`), connectors, routes and bridges.

```yaml
# values-gateway.yaml
config:
  endpoint:
    port: 4840
    app_uri: urn:opcua-server:server
  security:
    policies: ["None", "Basic256Sha256"]
  auth:
    anonymous: false
    username_password:
      - user: operator
        password_env: OPCUA_OPERATOR_PASSWORD
  historizing:
    enabled: true
  hub:
    listen: 0.0.0.0:8080
    auth:
      tokens:
        - name: admin
          role: admin
          token_env: HUB_ADMIN_TOKEN
    persist: true
    state_file: /var/lib/opcua-server/hub/state.json
    connectors:
      - id: broker1
        kind: mqtt
        config:
          broker_url: mqtt://mosquitto.mqtt.svc:1883

existingSecret: opcua-server-secrets   # keys HUB_ADMIN_TOKEN, OPCUA_OPERATOR_PASSWORD
```

```bash
kubectl -n opcua create secret generic opcua-server-secrets \
  --from-literal=HUB_ADMIN_TOKEN="$(openssl rand -hex 32)" \
  --from-literal=OPCUA_OPERATOR_PASSWORD="$(openssl rand -base64 18)"
helm upgrade --install opcua deploy/helm/opcua-server -n opcua -f values-gateway.yaml
```

Instead of `existingSecret`, `secretEnv` lets the chart create the Secret from values (keep such
values files out of version control). To keep the configuration outside the chart, create a
ConfigMap with the key `config.json` and set `existingConfigMap`.

Changing `config`, `configOverrides` or `secretEnv` restarts the pod (checksum annotations).

### Layers and overrides

Keep one `config` for every site and put the differences into layers. `configOverrides` (file
name → object or JSON string) becomes a ConfigMap mounted as the config directory, merged in
file-name order; `configEnv` sets single values as `OPCUA__` variables; `args` passes options
to the server. See [Configuration](../configuration.md) for the merge rules.

```yaml
configOverrides:
  10-site.json:
    endpoint: {app_name: "Line 3 server"}
    simulators: [{name: Random, "$delete": true}]
configEnv:
  log.format: json
  limits.max_sessions: 500
args: ["--set", "shutdown_delay_ms=5000"]
```

Values files for the common variants are in
[`deploy/helm/opcua-server/ci`](../../deploy/helm/opcua-server/ci): `gateway-values.yaml`,
`secure-values.yaml`, `full-values.yaml` (every option on) and `flex-values.yaml` (layers,
`configEnv`, `args`, sidecars and the other pod settings).

## Values

| Key | Default | Meaning |
|---|---|---|
| `image.repository` | `ghcr.io/jakobgabriel/opcua-server` | |
| `image.tag` | chart `appVersion` (`main`) | pin a release in production |
| `config` | open demo | the configuration file as an object |
| `existingConfigMap` | `""` | use this ConfigMap (key `config.json`) instead of `config` |
| `configOverrides` | `{}` | config layers, file name (`*.json`) → object or JSON string, mounted at `/etc/opcua-server/conf.d` |
| `existingConfigOverridesConfigMap` | `""` | a ConfigMap of `*.json` layers instead of `configOverrides` |
| `configEnv` | `{}` | path → value, rendered as `OPCUA__<path>` variables (`log.level: debug`) |
| `args` | `[]` | server arguments, e.g. `["--set", "log.format=json"]` |
| `secretEnv` | `{}` | environment variables the chart puts into a Secret (`token_env`, `password_env`) |
| `existingSecret` | `""` | a Secret whose keys become environment variables |
| `nodesets` | `{}` | NodeSet2 files, name → XML, mounted at `/var/lib/opcua-server/nodesets` |
| `service.type` | `ClusterIP` | `LoadBalancer` or `NodePort` to reach OPC UA from outside |
| `service.opcuaPort`, `service.httpPort` | `4840`, `8080` | published ports |
| `service.opcuaNodePort`, `service.httpNodePort` | | for `NodePort` |
| `service.loadBalancerIP`, `loadBalancerSourceRanges`, `externalTrafficPolicy`, `annotations` | | |
| `ingress.enabled` | `false` | Ingress for the HTTP API; needs `config.hub` |
| `ingress.className`, `hosts`, `tls`, `annotations` | | timeouts for SSE/WebSocket are preset for ingress-nginx |
| `persistence.enabled` | `true` | volume for `pki/` and `hub/`; `false` uses an `emptyDir` |
| `persistence.size`, `storageClass`, `accessModes`, `existingClaim` | `1Gi` | |
| `networkPolicy.enabled`, `networkPolicy.from` | `false` | allow ingress only on the service ports, optionally only from these peers |
| `resources` | 50m / 64Mi requests, 512Mi limit | |
| `podSecurityContext`, `securityContext` | uid 10001, read-only root, no capabilities | |
| `startupProbe`, `livenessProbe`, `readinessProbe` | TCP on 4840 | |
| `extraEnv`, `extraEnvFrom`, `extraVolumes`, `extraVolumeMounts` | | e.g. a certificate Secret for `security.cert_file` |
| `extraPorts`, `service.extraPorts` | `[]` | more container and Service ports (PubSub UDP, a second endpoint URL) |
| `initContainers`, `extraContainers` | `[]` | e.g. a log shipper or a certificate fetcher; templated with `tpl` |
| `lifecycle` | `{}` | e.g. a `preStop` hook |
| `priorityClassName`, `runtimeClassName`, `schedulerName`, `topologySpreadConstraints`, `hostAliases` | | |
| `podManagementPolicy`, `updateStrategy` | `Parallel`, — | StatefulSet behaviour |
| `hostNetwork`, `dnsPolicy` | `false`, — | `hostNetwork: true` for PubSub UDP multicast or LDS on the node network (`dnsPolicy` defaults to `ClusterFirstWithHostNet` then) |
| `service.labels` | `{}` | |
| `podAnnotations`, `podLabels`, `nodeSelector`, `tolerations`, `affinity` | | |
| `serviceAccount.create`, `name`, `annotations` | `true` | the token is not mounted, unless `fleet.kubernetes.enabled` |
| `fleet.kubernetes.enabled` | `false` | [deploy on click](#deploy-on-click): mount the service account token and grant it a Role for the edges' objects |
| `fleet.kubernetes.namespace` | release namespace | where the Role goes (set `hub.fleet.kubernetes.namespace` to the same) |

The chart refuses to render when `config.endpoint.port` is not 4840 or `config.hub.listen` does
not use port 8080 (the container ports; publish other ports with `service.*Port`), and when
`ingress.enabled` is set without `config.hub`.

## Examples

OPC UA on a load balancer, API through an Ingress with TLS:

```yaml
service:
  type: LoadBalancer
  externalTrafficPolicy: Local
ingress:
  enabled: true
  className: nginx
  hosts:
    - host: opcua.example.com
      paths: [{path: /, pathType: Prefix}]
  tls:
    - secretName: opcua-tls
      hosts: [opcua.example.com]
```

Your own server certificate:

```yaml
extraVolumes:
  - name: server-cert
    secret:
      secretName: opcua-server-cert   # server.der, server.key.der
extraVolumeMounts:
  - name: server-cert
    mountPath: /etc/opcua-server/cert
    readOnly: true
config:
  security:
    policies: ["Basic256Sha256"]
    cert_file: /etc/opcua-server/cert/server.der
    key_file: /etc/opcua-server/cert/server.key.der
```

An information model:

```yaml
nodesets:
  MyModel.NodeSet2.xml: |
    <?xml version="1.0" encoding="utf-8"?>
    <UANodeSet xmlns="http://opcfoundation.org/UA/2011/03/UANodeSet.xsd"> ... </UANodeSet>
config:
  nodeset_files:
    - /var/lib/opcua-server/nodesets/MyModel.NodeSet2.xml
```

### An edge per PLC

For an [edge fleet](../edge-fleet.md), install the chart once for the central server and once per
PLC. The central server's values:

```yaml
config:
  simulators: null
  hub:
    fleet:
      broker: {broker_url: "mqtt://mosquitto:1883"}
      # The signing key is generated on the chart's volume. To bring your own, put it in
      # secretEnv (FLEET_KEY: "ed25519:...") and add: private_key: "${FLEET_KEY}"
      sparkplug_connector: spb
    connectors:
      - {id: spb, kind: sparkplug, config: {broker_url: "mqtt://mosquitto:1883", role: host, host_id: central}}
    bridges:
      - id: uns
        type: sparkplug-to-opcua
        source: {connector: spb}
        target: {root: UNS, name_template: "{root}/{uns}/{metric}"}
        options: {write_back: {enabled: true, allow: ["*"], confirm: true}}
```

Each edge (`helm install cell1-ads ... -f edge-common.yaml --set config.hub.edge.id=cell1-ads`):

```yaml
secretEnv:
  PLC_PASSWORD: "..."
resources:
  requests: {cpu: 20m, memory: 32Mi}
config:
  simulators: null
  hub:
    edge:
      id: cell1-ads
      broker: {broker_url: "mqtt://mosquitto:1883"}
      central: {public_key: "ed25519:...", host_id: central}   # GET /api/v1/fleet on the central server
      secrets: {plc_password: "${PLC_PASSWORD}"}
```

The edge keeps its config in `edge-config.json` next to `hub.state_file`, on the chart's volume,
so it starts with its last config even while the broker is down. Its points, PLC address and UNS
path are registered centrally (`POST /api/v1/edges`), not in the edge's values.

### Deploy on click

Instead of one release per PLC, the central server can create the edges itself
([deploy on click](../edge-fleet.md#deploy-on-click)). Its values:

```yaml
fleet:
  kubernetes:
    enabled: true          # token mounted; Role + RoleBinding for configmaps, PVCs, deployments, pods
config:
  hub:
    fleet:
      broker: {broker_url: "mqtt://mosquitto:1883"}
      sparkplug_connector: spb
      kubernetes:
        image: ghcr.io/jakobgabriel/opcua-server:1.2.0
        broker_secret: edge-broker
        storage: {size: 64Mi}
    # connectors and bridges as above
```

Then `POST /api/v1/edges/<id>/deploy` per registered edge. The Role covers
`configmaps`, `persistentvolumeclaims` and `apps/deployments` (`get, list, create, patch, delete`)
and `pods` (`get, list`) in the release namespace, or in `fleet.kubernetes.namespace`.

Helm merges your `config` into the default: keys you do not set keep the demo values (the demo
simulators, for example), lists replace the default list, and a key set to `null` is removed:

```yaml
config:
  simulators: null
  demo: null
```

### Modbus RTU: a serial adapter on one node

Prefer an RTU-to-TCP gateway and `mode: tcp`: the pod then runs on any node, unprivileged.
To use a USB/RS-485 adapter on a node directly, pin the pod to that node, mount the device and
give the pod the device's group. Without a device plugin a container can only open a host
device when it is privileged:

```yaml
nodeSelector:
  kubernetes.io/hostname: line3-edge
podSecurityContext:
  runAsNonRoot: true
  runAsUser: 10001
  runAsGroup: 10001
  fsGroup: 10001
  supplementalGroups: [20]  # the device's group: stat -c %g /dev/ttyUSB0 (dialout is 20 on Debian/Ubuntu)
securityContext:
  privileged: true
  allowPrivilegeEscalation: true
  readOnlyRootFilesystem: true
extraVolumes:
  - name: rs485
    hostPath: {path: /dev/ttyUSB0, type: CharDevice}
extraVolumeMounts:
  - {name: rs485, mountPath: /dev/ttyUSB0}
```

A device plugin (for example smarter-device-manager or Akri) avoids `privileged`: it hands the
device to the pod as a resource. The connector then uses `"mode": "rtu", "device": "/dev/ttyUSB0"`.
