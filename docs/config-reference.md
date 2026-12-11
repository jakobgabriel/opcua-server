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
    {"user": "hub",   "password": "change-me", "role": "hub"}
  ],
  "x509": false,
  "allow_node_management_all": false
}
```

| Key                                 | Type   | Default | Meaning |
|-------------------------------------|--------|---------|---------|
| `username_password[].role`          | `"hub"` | unset  | Lets this user add/delete nodes in the hub namespace `urn:opcua-server:hub` (used by the hub service). |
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
- `hub.method_timeout_ms` (default 15000) — the only `hub` key the C server reads: how long a
  call of a method the hub implements waits for the hub's answer before it returns
  `BadTimeout`. See [hub methods](#hub-methods).

## Hub methods

The hub creates methods in `urn:opcua-server:hub` (for example MQTT `commands` and
Sparkplug `Rebirth()`, see [bridges](bridges.md#methods-and-events)). The server has no code
for them: it marks each one asynchronous and hands each call to the hub.

- The server creates `Objects/Hub` (`s=folder:`), `Hub/_Calls` (`s=_Calls`) and the event
  type `HubMethodCallEventType` (subtype of `BaseEventType`) at startup.
- Each call raises a `HubMethodCallEventType` event on `_Calls` with `CallId`, `ObjectId`,
  `MethodId`, `InputArguments` (Variant array) and `SessionUser` (currently always empty).
- The hub answers with `_Calls/Complete(CallId, StatusCode, OutputArguments)`; only `role: hub`
  sessions may call it, and an unknown or expired `CallId` returns `BadInvalidArgument`.
- While no hub session subscribes to `_Calls` events, calls fail at once with
  `BadServerNotConnected`; calls without an answer return `BadTimeout` after
  `hub.method_timeout_ms`.
- Requires open62541 built with `UA_MULTITHREADING=100` (the Docker image is). Without it the
  server logs that hub methods are unavailable.
