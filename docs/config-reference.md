# Configuration reference

One JSON document configures the server and the gateway. It can be built from
several files, a directory, `OPCUA__` variables and `--set` arguments: see
[Configuration](configuration.md). The schema is
[`config/schema/opcua-server.schema.json`](../config/schema/opcua-server.schema.json);
every object is closed (`additionalProperties: false`), so a misspelt key stops
the server with its JSON pointer instead of being ignored.

Command line:

```
opcua-server [-c FILE]... [-d DIR] [-s PATH=VALUE]... [--print-config] [--validate FILE] [-v] [-h]
```

## `endpoint`

| Key | Type | Default | Meaning |
|-----|------|---------|---------|
| `host` | string | `0.0.0.0` | Interface to listen on. `0.0.0.0`, `::` or empty: every interface. `127.0.0.1`: local clients only. |
| `port` | int | `4840` | TCP port. |
| `urls` | array of `opc.tcp://host:port` | — | Listen on several addresses, e.g. `["opc.tcp://10.0.0.5:4840", "opc.tcp://[::1]:4841"]`. Replaces `host`/`port` for listening. |
| `app_uri` | string | `urn:opcua-server:server` | ApplicationUri; also the URI in a generated certificate. |
| `app_name` | string | `OPC UA Server` | ApplicationName and the default ProductName. |
| `product_uri` | string | project URL | ProductUri. |
| `buffer_size` | int | `65535` | Largest TCP chunk sent or received (bytes). |
| `max_message_size` | int | `0` | Largest message (bytes); 0 = unlimited. |
| `max_chunks` | int | `0` | Chunks per message; 0 = unlimited. |

Clients may connect under any name (a Kubernetes Service, a load balancer):
the server returns its endpoints with the URL the client asked for.

## `security`

| Key | Type | Default | Meaning |
|-----|------|---------|---------|
| `policies` | array | `["None"]` | `None`, `Basic128Rsa15`, `Basic256`, `Basic256Sha256`, `Aes128_Sha256_RsaOaep`, `Aes256_Sha256_RsaPss`. Without `None` there is **no** unencrypted endpoint (GetEndpoints still answers over None, as OPC UA requires). |
| `modes` | array | all | Message security modes endpoints may use: `None`, `Sign`, `SignAndEncrypt`. `["SignAndEncrypt"]` drops the Sign-only endpoints. |
| `cert_file`, `key_file` | path | — | Server certificate and private key (DER or PEM). Without them a secure policy uses `auto_cert`. |
| `client_certificates` | `accept_all` \| `trust_list` | `accept_all` | `trust_list`: only client certificates in `trust_list_dir` (or issued by a CA in `issuer_list_dir`, minus `revocation_list_dir`) may open a secure channel or log in with X.509. The directories are re-read on every check, so adding a certificate needs no restart. |
| `trust_list_dir` | path | `/var/lib/opcua-server/pki/trusted` | Trusted client certificates. Must exist with `trust_list`. |
| `issuer_list_dir` | path | `/var/lib/opcua-server/pki/issuer` | Intermediate / CA certificates; optional. |
| `revocation_list_dir` | path | `/var/lib/opcua-server/pki/crl` | CRLs; optional. |
| `auto_cert.enabled` | bool | `true` | `false`: a secure policy without `cert_file` stops the server. |
| `auto_cert.dir` | path | `/var/lib/opcua-server/pki/own` | `server.der` and `server.key.der` (mode 0600) are written once and reused. |
| `auto_cert.key_size` | 2048 \| 3072 \| 4096 | `2048` | RSA key size. |
| `auto_cert.days` | int | `3650` | Validity. |
| `auto_cert.subject` | string | `CN=<app_name>,O=opcua-server` | Distinguished name. |
| `auto_cert.san` | array | `URI:<app_uri>`, `DNS:localhost`, `DNS:<hostname>`, `IP:127.0.0.1` | subjectAltName entries (`URI:`, `DNS:`, `IP:`). Keep `URI:<app_uri>`: clients check it. Add the names clients use, e.g. `DNS:opcua.plant.local`. |

## `auth`

| Key | Type | Default | Meaning |
|-----|------|---------|---------|
| `anonymous` | bool | `true` | Offer the anonymous token. |
| `username_password[]` | array | `[]` | `{user, password}` or `{user, password_env}`; optional `role` and `write_tags`. |
| `username_password[].password_env` | string | — | Name of an environment variable holding the password; the server refuses to start when it is unset. |
| `username_password[].role` | `operator`, `hub` | — | `operator` may write with `writes: "role"`. `hub` may too, and adds and deletes nodes in `urn:opcua-server:hub`. |
| `username_password[].write_tags` | array | — | The only tags and bridge points this user may write, as patterns (`Line1/*`). |
| `writes` | `anyone`, `authenticated`, `role` | `anyone` | Which sessions may write variables and call methods, except [methods of the gateway](methods.md#gateway-methods), see [OPC UA write rights](plc-writes.md#opc-ua-write-rights). |
| `writes_need_encryption` | bool | `false` | Only sessions over `SignAndEncrypt` may write and call methods. |
| `x509` | bool | `false` | Offer the X.509 certificate user token. Combine with `security.client_certificates: trust_list`, otherwise any certificate logs in. When `false` the token is not offered at all. |
| `allow_node_management_all` | bool | `false` | Every session may call AddNodes/DeleteNodes anywhere (the library default). |

See [security](security.md).

## `limits`

Server-wide limits; unset keys keep the open62541 default.

| Key | Meaning |
|-----|---------|
| `max_sessions`, `max_session_timeout_ms` | Sessions, and the longest session timeout a client may request. |
| `max_secure_channels`, `max_security_token_lifetime_ms` | Secure channels and their token lifetime. |
| `max_subscriptions`, `max_subscriptions_per_session` | Subscriptions. |
| `publishing_interval_ms`, `lifetime_count`, `keepalive_count` | `{min, max}` ranges a subscription is revised into. |
| `max_notifications_per_publish`, `enable_retransmission_queue`, `max_retransmission_queue_size`, `max_events_per_node` | Publishing. |
| `max_monitored_items`, `max_monitored_items_per_subscription`, `max_publish_requests_per_session` | Monitored items. |
| `sampling_interval_ms`, `queue_size` | `{min, max}` ranges for monitored items. |
| `max_nodes_per_read`, `max_nodes_per_write`, `max_nodes_per_method_call`, `max_nodes_per_browse`, `max_nodes_per_register_nodes`, `max_nodes_per_translate_browse_paths`, `max_nodes_per_node_management`, `max_monitored_items_per_call` | Operation limits: a larger request is refused with `BadTooManyOperations` (also published in `Server/ServerCapabilities/OperationLimits`). |
| `max_references_per_node` | References returned per node by Browse. |

## `build_info`, `shutdown_delay_ms`

| Key | Default | Meaning |
|-----|---------|---------|
| `build_info.manufacturer_name`, `product_name`, `software_version`, `build_number` | open62541 / `app_name` | `Server/ServerStatus/BuildInfo`. |
| `shutdown_delay_ms` | `0` | On SIGTERM/SIGINT keep serving this long before closing (logged as `shutting down in N ms`), so clients and load balancers can switch over. Keep it below the orchestrator's grace period. |

## `discovery`

| Key | Default | Meaning |
|-----|---------|---------|
| `lds_url` | — | Register with this Local Discovery Server (`opc.tcp://...`), deregister on shutdown. |
| `register_interval_ms` | `600000` | Re-registration interval. |
| `mdns_enabled`, `mdns_server_name` | `false`, `app_name` | Announce via mDNS (needs an LDS-ME build). |

## `demo`, `simulators`

| Key | Default | Meaning |
|-----|---------|---------|
| `demo.enabled` | `true` | `false`: no `Demo` folder, methods or events. Simulators still run in the folders they name. |
| `demo.methods`, `demo.events` | `true` | `Demo/Add`, `Demo/Echo`, the periodic event. |

`simulators` is an array of variables in `urn:opcua-server:demo`:

| Key | Default | Meaning |
|-----|---------|---------|
| `name` | — | Browse name (required). |
| `type` | — | `sine`, `ramp`, `triangle`, `square`, `counter`, `random`, `constant`. |
| `interval_ms` | `500` | Update interval. |
| `min`, `max` | `0`, `100` | Range (`constant` uses `min`). |
| `period_ms` | `10000` | Period of `sine`, `ramp`, `triangle`, `square`. |
| `folder` | `Demo` | `/`-separated folder path under Objects, created when missing: `Line1/Press`. |
| `node_id` | name, or `<folder>/<name>` | String NodeId. |
| `datatype` | `double` | `double`, `float`, `int16`, `int32`, `int64`, `uint16`, `uint32`, `boolean` (true from the midpoint of the range up). |
| `description` | — | Node description. |

## `scripts`

The method `ExecuteScript`, which runs JavaScript on the server; see [Scripts](scripting.md).

| Key | Default | Meaning |
|-----|---------|---------|
| `enabled` | `true` | `false`: the method does not exist. |
| `access` | `authenticated` | `authenticated`: signed-in users. `anyone`: anonymous sessions too. |
| `users` | `[]` | Only these users may run scripts; empty: everyone `access` allows. |
| `allow_gateway` | `false` | Scripts may also come through the gateway's own session (REST, WebSocket, bridges), with its rights. |
| `max_time_ms` | `100` | Time one script may take (1 to 5000); the server answers nobody else meanwhile. |
| `max_memory_kb` | `8192` | Memory one script may take (256 to 262144). |
| `max_load_percent` | `25` | Share of the server's time all scripts together may take. |
| `max_source_bytes` | `65536` | Length of a script, and of its arguments (up to 1 MiB). |

## `historizing`

| Key | Default | Meaning |
|-----|---------|---------|
| `enabled` | `false` | In-memory history for hub variables (HistoryRead). |
| `max_values_per_node` | `1000` | Values kept per node. |
| `initial_node_capacity` | `16` | Nodes reserved up front (grows). |
| `gathering_capacity` | `1024` | Nodes the history gathering can register. |

## `log`

| Key | Default | Meaning |
|-----|---------|---------|
| `level` | `info` | `trace`, `debug`, `info`, `warning`, `error`, `fatal`; server, OPC UA stack and gateway. |
| `format` | `text` | `json`: one object per line on stderr, `{"ts","level","source","category","msg"}`, for Loki, Elasticsearch or Cloud Logging. |

## Other keys

- `pubsub` — OPC UA PubSub publisher; see [pubsub](pubsub.md).
- `diagnostics.enabled` — server diagnostics.
- `nodeset_files` — NodeSet2 XML files loaded at startup (more can be uploaded at runtime, see [Nodesets](nodesets.md)).
- `hub` — the gateway: REST/WebSocket API, connectors, tags, routes, bridges; see
  [REST API](rest-api.md), [connectors](connectors.md), [bridges](bridges.md).
  `hub.method_timeout_ms` (default 15000) bounds a call of a gateway method before
  the server answers `BadTimeout` (see [methods](methods.md#gateway-methods)).

### `hub`

| Key | Default | Meaning |
|-----|---------|---------|
| `hub.enabled` | `true` | `false`: the OPC UA server only, without the gateway. |
| `hub.listen` | `0.0.0.0:8080` | Address and port of the HTTP and WebSocket API. |
| `hub.docs_ui` | `true` | The interactive API page at `/api/v1/docs`. |
| `hub.auth.tokens` | | API tokens with their roles and scopes, see [REST API](rest-api.md#authentication-and-roles). |
| `hub.auth.tokens_file` | | A JSON file with more tokens: an array, or `{"tokens": [...]}`, in the same form. |
| `hub.auth.allow_anonymous` | `false` | Serve the API without tokens. |
| `hub.persist` | `false` | Save objects created through the API to `hub.state_file` and load them at the next start, see [Persistence](rest-api.md#persistence). |
| `hub.state_file` | | The state file. |
| `hub.write_batch_ms` | `20` | How often changed tag values are written into the address space, 1 to 1000. |
| `hub.method_timeout_ms` | `15000` | How long a call of a gateway method may take before the server answers `BadTimeout`. |
| `hub.connectors`, `hub.tags`, `hub.routes`, `hub.bridges` | `[]` | Objects declared in the config: [connectors](connectors.md), [tags and routes](rest-api.md), [bridges](bridges.md). |
| `hub.server` | | Ignored, with a warning: from the time when the gateway was a separate process. Only `hub.server.write_batch_ms` is still read when `hub.write_batch_ms` is not set. |

### `hub.fleet` and `hub.edge`

`hub.fleet` makes this server the central edge registry; `hub.edge` makes it an edge that runs
one PLC with the config it receives. Both are described in [Edge fleet](edge-fleet.md).

| Key | Default | Meaning |
|-----|---------|---------|
| `hub.fleet.broker` | | MQTT broker the configs are published on (as for the `mqtt` connector kind). |
| `hub.fleet.dir` | `<dir of hub.state_file>/edges`, else `/data/edges` | One file per registered edge. |
| `hub.fleet.key_file` | `<dir of hub.state_file>/fleet-signing.key` | Ed25519 signing key, generated when missing. |
| `hub.fleet.private_key` | | The signing key itself, `ed25519:<base64>`; overrides `key_file`. |
| `hub.fleet.client_id` | `opcua-server` | MQTT client id. |
| `hub.fleet.sparkplug_connector` | | Sparkplug host connector used for online state and drift. |
| `hub.fleet.kubernetes` | | [Deploy on click](edge-fleet.md#deploy-on-click): the server creates each deployed edge's Deployment, ConfigMap and PersistentVolumeClaim. Keys `enabled`, `apply`, `api_url`, `token_file`, `ca_file`, `namespace`, `timeout_ms` (10000), `resync_s` (30, at least 5), `prune` (true), `image` (required), `image_pull_policy`, `image_pull_secrets`, `broker_url`, `broker_secret`, `host_id`, `storage` (`size`, `storage_class`), `resources`, `node_selector`, `tolerations`, `labels`, `log`. |
| `hub.edge.id` | | Edge id, as registered. |
| `hub.edge.broker` | | MQTT broker (as for the `mqtt` connector kind). |
| `hub.edge.central.public_key` | | The registry's public key, `ed25519:<base64>`. |
| `hub.edge.central.host_id` | | Sparkplug primary host id of the central server. |
| `hub.edge.config_file` | `<dir of hub.state_file>/edge-config.json`, else `/data/edge-config.json` | The last applied config. |
| `hub.edge.secrets` | | Values for `${secret:<name>}` in the config. |
| `hub.edge.write_policy` | | What may be written to this edge's PLC whatever the central server configures; see [Edge fleet](edge-fleet.md#limits-set-at-the-edge). |
| `hub.edge.writes` | `on` | `off`: nothing is written to this edge's PLC, whatever config and commands arrive. |
| `hub.edge.command_max_age_ms` | `30000` | How far the time of a [signed write command](edge-fleet.md#signed-write-commands) may be from the edge's clock. |
| `hub.edge.accept_unsigned_commands` | `false` | Accept write commands without the central server's signature. |

### `hub.audit`

The [audit](plc-writes.md#audit) of writes to PLCs and other devices.

| Key | Default | Meaning |
|-----|---------|---------|
| `opcua_events` | `false` | Also send every record as an [OPC UA event](plc-writes.md#audit-events), which any client may subscribe to. |
| `max_records` | `10000` | Records kept in memory for `GET /api/v1/audit/writes`. |
| `log` | `refused` | Records also logged: `all`, `refused` (and failed), `off`. At most 20 per second. |
| `file` | | Append every record to this file as a JSON line. |
| `max_bytes` | 10 MiB | Size at which the file is rotated. |
| `keep` | `5` | Rotated files kept. |

### `hub.limits`

| Key | Default | Meaning |
|-----|---------|---------|
| `http_max_body_bytes` | 8 MiB | Larger request bodies get `413`. |
| `ws_max_message_bytes` | 8 MiB | Largest WebSocket message (API and `websocket` connector). |
| `ws_client_queue` | `1000` | Messages queued per WebSocket API client before it is dropped as too slow. |
| `route_queue` | `1000` | Values queued per route; the oldest are dropped first. |
| `bridge_max_inflight` | `10000` | Writes in flight per bridge; further ones are counted as dropped. |
| `state_save_delay_ms` | `1000` | Delay before the state file is written after a change. |

## A complete example

<!-- config: flexible -->
```json
{
  "endpoint": {"host": "0.0.0.0", "port": 4840, "app_uri": "urn:acme:line3", "app_name": "Line 3",
               "max_message_size": 16777216},
  "security": {"policies": ["Basic256Sha256", "Aes256_Sha256_RsaPss"], "modes": ["SignAndEncrypt"],
               "client_certificates": "trust_list",
               "auto_cert": {"key_size": 3072, "san": ["URI:urn:acme:line3", "DNS:line3.plant.local"]}},
  "auth": {"anonymous": false, "username_password": [{"user": "operator", "password_env": "OPERATOR_PASSWORD"}]},
  "limits": {"max_sessions": 200, "max_nodes_per_read": 1000, "publishing_interval_ms": {"min": 50, "max": 60000}},
  "build_info": {"manufacturer_name": "ACME", "software_version": "3.1.0"},
  "shutdown_delay_ms": 5000,
  "demo": {"enabled": false},
  "simulators": [{"name": "Strokes", "type": "counter", "folder": "Line3/Press", "datatype": "int32", "interval_ms": 1000}],
  "log": {"level": "info", "format": "json"},
  "hub": {"listen": "0.0.0.0:8080", "limits": {"http_max_body_bytes": 1048576},
          "auth": {"tokens": [{"name": "admin", "role": "admin", "token_env": "HUB_ADMIN_TOKEN"}]}}
}
```
