# Design

## Effective configuration

```
files (--config ..., else $OPCUA_CONFIG, else /etc/opcua-server/config.json if present)
  → merge each *.json of the config dir (lexical order)
  → merge OPCUA__ environment overrides (sorted by name)
  → merge --set overrides (command-line order)
  → interpolate ${VAR} / ${VAR:-default} in every string
  → validate against the schema → server config + gateway config
```

A file named explicitly (`--config`, `$OPCUA_CONFIG`) must exist. The built-in default path may
be absent; the server then starts from `{}` (today's behaviour).

### Merge rules

- **Objects** merge recursively. A `null` value deletes the key, as in RFC 7386.
- **Arrays** are replaced by default.
- **Keyed arrays** merge by identity instead. An array is keyed when every element of both
  arrays is an object carrying the same identity key, the first of `id`, `name` and `user` that
  every element has.
  - Matching elements merge recursively.
  - New elements are appended.
  - An element `{"id": "x", "$delete": true}` removes `x`.
- **`{"$replace": [...]}`** replaces an array even when it is keyed.

### Override paths

- `--set` uses dots, for example `hub.connectors.broker1.config.broker_url=mqtt://b:1883`.
- Environment variables use `__`, for example
  `OPCUA__hub__connectors__broker1__config__broker_url`.
- A segment addresses:
  - an object key, matched case-insensitively against the existing keys, else lowercased;
  - an array index, when the segment is numeric;
  - an element of an array of objects, by identity (`id`, `name` or `user`). A missing element
    is created with that identity.
- Missing intermediate objects are created.
- **Values** are parsed as JSON when they parse (`4841`, `true`, `null`, `["a"]`, `"quoted"`).
  Anything else is a string. Write `'"123"'` to force a numeric-looking string.

### Interpolation

Interpolation runs on the merged document, so it applies to values from every source.

- `${NAME}` expands to the variable's value. If the variable is unset, loading fails with the
  JSON pointer and the variable name, so the server fails closed.
- `${NAME:-default}` uses the default when the variable is unset or empty.
- `$${` is a literal `${`.
- Interpolation never changes a value's JSON type. Use an `OPCUA__` override to set numbers.

### Masking

`--print-config` prints the effective document. Values of keys named `password`, `token`,
`token_sha256`, `inbound_token` and `secret`, or ending in `_password` or `_token`, are replaced
by `"***"`.

## Server settings

- **Listen.** `endpoint.urls` lists the listen URLs. Without it, the URL is
  `opc.tcp://<host>:<port>`, and the default host `0.0.0.0` binds every interface.
- **Security modes.** `security.modes` filters the endpoints created by `addAllEndpoints` by
  their mode. The default is all modes.
- **Client certificates.** `security.client_certificates`:
  - `accept_all` (the default, today's behaviour);
  - `trust_list`, which applies `UA_CertificateVerification_CertFolders` with the three
    directories to the SecureChannel and Session PKI.
- **X.509 user tokens.** `auth.x509: false` (the default) removes the Certificate user-token
  policy from every endpoint, while `true` keeps it.
- **Certificate generation.** `security.auto_cert` writes DER files to `dir` once and reuses
  them afterwards; this replaces the openssl and jq code in the entrypoint. open62541 1.4 offers
  `UA_CreateCertificate` only with OpenSSL, so `srv_cert.c` uses mbedTLS `x509write` directly
  (both 2.28 and 3.x). Its subject defaults to `CN=<app_name>,O=opcua-server`, and its SAN to
  `URI:<app_uri>`, `DNS:localhost`, `DNS:<hostname>` and `IP:127.0.0.1`.
- **None endpoint.** Endpoints of the None policy are removed unless `"None"` is listed; the
  None policy itself stays, because GetEndpoints and discovery run over it.
- **The local connector on a secure server.** Without a None endpoint, main generates an
  in-memory client certificate and passes it to the gateway as `base64:` DER. The local
  connector uses the strongest configured policy and `SignAndEncrypt` (else `Sign`), and the
  trust list always accepts exactly that certificate. The OPC UA connector fetches endpoints
  with the None endpoint pinned, so servers without a None endpoint can be reached at all.
- **LDS registration.** `discovery.lds_url` registers with the LDS after start-up, again every
  `register_interval_ms`, and deregisters on shutdown.
- **Limits.** Each `limits.*` key maps 1:1 to a `UA_ServerConfig` field. A missing key keeps
  open62541's default, and ranges are `{min, max}` objects.
- **Demo content.** `demo.enabled: false` skips the `Demo` folder.
- **Simulators.** A simulator's `folder` is a `/`-separated path under Objects, created on
  demand. The default is `Demo`, and the demo namespace is used even when demo content is off.
  Waveform phase is `ticks × interval_ms`, so `period_ms` means milliseconds whatever the
  update interval.
- **Signals.** SIGINT/SIGTERM are blocked in every thread but the main loop's, and errno is
  cleared before each event-loop iteration: open62541 1.4 reads errno after a `recv()` that
  returned 0, and a stale `EINTR` from the stop signal kept a closed connection alive forever,
  which hung `UA_Server_run_shutdown`.
- **Logging.** `log.format: json` writes one JSON object per line, with `ts`, `level`,
  `source` (`server` or `gateway`), `category` and `msg`, for both open62541 and the gateway.

## Gateway limits

`hub.limits` replaces compile-time constants, and the defaults equal the old constants:

| Key | Default |
|---|---|
| `http_max_body_bytes` | 8 MiB |
| `ws_max_message_bytes` | 8 MiB |
| `ws_client_queue` | 1000 |
| `route_queue` | 1000 |
| `bridge_max_inflight` | 10000 |
| `state_save_delay_ms` | 1000 |

## Deployment

- **Entrypoint.** It only creates the PKI layout and execs; certificates come from the server.
- **Helm.**
  - `configOverrides` (a map from file name to an object) renders a second ConfigMap, mounted at
    `/etc/opcua-server/conf.d` with `OPCUA_CONFIG_DIR` set.
  - `configEnv` (a map) renders `OPCUA__` variables.
  - `args`, `extraContainers`, `initContainers`, `lifecycle`, `priorityClassName`,
    `topologySpreadConstraints`, `podManagementPolicy`, `updateStrategy`, `service.extraPorts`,
    `hostNetwork` and `dnsPolicy` pass through to the pod spec.
