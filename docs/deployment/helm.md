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

Changing `config` or `secretEnv` restarts the pod (checksum annotations).

Values files for the common variants are in
[`deploy/helm/opcua-server/ci`](../../deploy/helm/opcua-server/ci): `gateway-values.yaml`,
`secure-values.yaml` and `full-values.yaml` (every option on).

## Values

| Key | Default | Meaning |
|---|---|---|
| `image.repository` | `ghcr.io/jakobgabriel/opcua-server` | |
| `image.tag` | chart `appVersion` (`main`) | pin a release in production |
| `config` | open demo | the configuration file as an object |
| `existingConfigMap` | `""` | use this ConfigMap (key `config.json`) instead of `config` |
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
| `extraEnv`, `extraVolumes`, `extraVolumeMounts` | | e.g. a certificate Secret for `security.cert_file` |
| `podAnnotations`, `podLabels`, `nodeSelector`, `tolerations`, `affinity` | | |
| `serviceAccount.create`, `name`, `annotations` | `true` | the token is not mounted |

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

Helm merges your `config` into the default: keys you do not set keep the demo values (the demo
simulators, for example), lists replace the default list, and a key set to `null` is removed:

```yaml
config:
  simulators: null
  demo: null
```
