# Runtime configuration reference

The server reads a single JSON file. Path precedence:

1. `--config PATH` CLI flag
2. `$OPCUA_CONFIG` env var
3. `/etc/opcua-server/config.json`

JSON schema: [`config/schema/opcua-server.schema.json`](../config/schema/opcua-server.schema.json).

## `endpoint`

| Key           | Type   | Default                                             |
|---------------|--------|-----------------------------------------------------|
| `host`        | string | `"0.0.0.0"`                                         |
| `port`        | int    | `4840`                                              |
| `app_uri`     | string | `"urn:opcua-server:server"`                           |
| `app_name`    | string | `"OPC UA Server"`                              |
| `product_uri` | string | `"https://github.com/jakobgabriel/opcua-server"`    |

The server listens on all interfaces; `host` is informational. Clients may
connect under any name (a Kubernetes Service, a load balancer): the server
returns its endpoints with the URL the client asked for.

## `security`

```json
{
  "policies": ["None", "Basic256Sha256", "Aes128_Sha256_RsaOaep"],
  "cert_file": "/var/lib/opcua-server/pki/own/server.der",
  "key_file":  "/var/lib/opcua-server/pki/own/server.key.der",
  "trust_list_dir":      "/var/lib/opcua-server/pki/trusted",
  "issuer_list_dir":     "/var/lib/opcua-server/pki/issuer",
  "revocation_list_dir": "/var/lib/opcua-server/pki/crl"
}
```

Allowed policies: `None`, `Basic128Rsa15`, `Basic256`, `Basic256Sha256`,
`Aes128_Sha256_RsaOaep`, `Aes256_Sha256_RsaPss`.

If any policy other than `None` is requested but `cert_file` / `key_file`
are absent, the container entrypoint auto-generates a self-signed cert
(OpenSSL) with the configured `app_uri` as a SubjectAltName.

## `auth`

```json
{
  "anonymous": false,
  "username_password": [
    {"user": "admin", "password": "admin123"},
    {"user": "hub",   "password": "change-me", "role": "hub"},
    {"user": "operator", "password_env": "OPCUA_OPERATOR_PASSWORD"}
  ],
  "x509": false,
  "allow_node_management_all": false
}
```

| Key                                 | Type   | Default | Meaning |
|-------------------------------------|--------|---------|---------|
| `username_password[].password`      | string | —       | The password, in the file. |
| `username_password[].password_env`  | string | —       | Instead of `password`: the name of an environment variable that holds it (a Kubernetes Secret, a Docker secret). The server refuses to start when the variable is not set. Exactly one of `password` and `password_env`. |
| `username_password[].role`          | `"hub"` | unset  | Lets this user add/delete nodes in the hub namespace `urn:opcua-server:hub` (the gateway itself runs in-process and needs no such user). |
| `allow_node_management_all`         | bool   | `false` | `true` restores the library default: every session may call AddNodes/DeleteNodes/AddReferences/DeleteReferences anywhere. |

Without `allow_node_management_all`, node management is refused with
`BadUserAccessDenied` for every session except `role: hub` users, and those
only inside `urn:opcua-server:hub`. See [security](security.md#node-management).

## `limits`

```json
{"max_sessions": 100, "max_subscriptions": 200, "max_secure_channels": 40}
```

## `discovery`

```json
{
  "lds_url": null,
  "mdns_enabled": true,
  "mdns_server_name": "OPC UA Server"
}
```

## `pubsub`

```json
{
  "enabled": true,
  "transport": "mqtt",
  "broker_url": "opc.mqtt://mosquitto:1883",
  "publisher_id": 2234,
  "topics": [
    {"name": "Sine", "node_id": "ns=2;s=Sine", "interval_ms": 500}
  ]
}
```

`transport` ∈ `udp`, `mqtt`, `eth`. NodeId strings use open62541's
`UA_NodeId_parse` format.

## `simulators`

```json
[
  {"name": "Sine", "type": "sine", "interval_ms": 200,
   "min": -1.0, "max": 1.0, "period_ms": 5000}
]
```

`type` ∈ `sine`, `ramp`, `counter`, `random`, `constant`.

## Other knobs

- `historizing.enabled` — in-memory backend (max_values_per_node bounded).
- `diagnostics.enabled` — `cfg->serverDiagnosticsEnabled`.
- `demo.methods` / `demo.events` — toggles the `Add`, `Echo`, periodic event.
- `nodeset_files` — array of paths to `nodeset2.xml` files loaded at startup
  (requires `UA_ENABLE_NODESETLOADER` build flag — on by default).
- `log.level` — `trace` / `debug` / `info` / `warning` / `error` / `fatal`.
- `hub` — the gateway (REST/WebSocket API, connectors, tags, routes, bridges), running in the
  server process; see [rest-api.md](rest-api.md), [connectors.md](connectors.md),
  [bridges.md](bridges.md) and [protocols.md](protocols.md).
- `hub.method_timeout_ms` (default 15000) — upper bound for a call of a method the gateway
  implements (bridge `commands`, Sparkplug `Rebirth()`) before the server returns `BadTimeout`.
  See [methods.md](methods.md#gateway-methods).

## Gateway methods

Bridges create methods in `urn:opcua-server:hub` (MQTT and WebSocket `commands`, Sparkplug
`Rebirth()`). They are asynchronous OPC UA methods implemented by the gateway in the same process:
the server thread hands each call to the gateway and never waits for a device. See
[methods.md](methods.md) for every method path and its status codes.
