# Configuration

Every setting of the server and the gateway lives in one JSON document (the
[configuration reference](config-reference.md) lists every key). You do not have
to keep that document in one file: the server builds it from **layers** and
validates the result as a whole before it starts. That way one base file can
serve every site, line and environment, with only the differences written down.

## Sources and precedence

Lowest precedence first; a later source wins:

| # | Source | Example |
|---|--------|---------|
| 1 | Config files: every `--config` / `-c` in order, else `$OPCUA_CONFIG`, else `/etc/opcua-server/config.json` if present | `-c base.json -c line3.json` |
| 2 | The config directory: every `*.json` in `--config-dir` / `-d` or `$OPCUA_CONFIG_DIR`, in file-name order (other files are ignored) | `conf.d/10-site.json`, `conf.d/20-secrets.json` |
| 3 | `OPCUA__<path>` environment variables, path segments separated by `__`, sorted by name | `OPCUA__endpoint__port=4841` |
| 4 | `--set <path>=<value>` / `-s`, in order | `--set log.level=debug` |

After merging, `${VAR}` and `${VAR:-default}` in strings are replaced from the
environment (`$${` writes a literal `${`). An unset variable without a default
stops the server with the JSON pointer of the string that used it.

A file named with `--config` must exist; so must `$OPCUA_CONFIG` and the
directory. `/etc/opcua-server/config.json` is only used when it is there, so
the server also starts from environment variables and `--set` alone.

## How layers merge

- **Objects** merge key by key, recursively. `null` deletes a key.
- **Arrays of objects that all have an `id`** (else all a `name`, else all a
  `user`) merge **by that key**: an element with a known key merges into the
  existing one, a new key is appended, and `"$delete": true` removes it.
- **Other arrays** are replaced. An empty array replaces too, and
  `{"$replace": [...]}` replaces an array even when it could merge.

```json
{
  "simulators": [
    {"name": "Random", "$delete": true},
    {"name": "Sine", "period_ms": 2000},
    {"name": "Strokes", "type": "counter", "folder": "Line3/Press", "datatype": "int32"}
  ],
  "auth": {"username_password": [{"user": "operator", "password_env": "OPERATOR_PASSWORD"}]},
  "security": {"policies": {"$replace": ["Basic256Sha256"]}}
}
```

## Paths in `OPCUA__` variables and `--set`

A path names one value: `endpoint.port`, `hub.limits.route_queue`.

- Object keys match case-insensitively (environment variables are often upper
  case), so `OPCUA__ENDPOINT__PORT` works too. A key that does not exist is
  created in lower case.
- A number addresses an array element: `simulators.0.period_ms`.
- Any other segment in an array addresses the element by its `id`, `name` or
  `user`, and creates it when missing: `simulators.Sine.max=5`,
  `auth.username_password.operator.password_env=OP_PW`,
  `hub.connectors.plant-mqtt.config.broker_url=mqtt://broker:1883`.
- A path that runs into a number or a string is an error.

Values are JSON when they parse (`4841`, `true`, `["None"]`,
`{"enabled":true}`) and strings otherwise (`debug`, `mqtt://broker:1883`). To
force a string that looks like JSON, quote it: `--set 'build_info.build_number="42"'`.

## Inspect and validate

```bash
# The effective config, secrets masked (passwords, tokens, keys)
opcua-server -c base.json -d conf.d --print-config

# Validate a layered config without starting the server (exit 1 when invalid)
OPCUA__limits__max_sessions=500 opcua-server -d conf.d --validate base.json
```

`--validate PATH` layers PATH like a `--config` file under the directory, the
environment and `--set`. An invalid value fails with its JSON pointer:

```
config error at /limits/max_sessions: "lots" is not of type 'integer'
```

## In each deployment

| Where | Files | Directory | Variables | Arguments |
|-------|-------|-----------|-----------|-----------|
| Docker | `-v ./config.json:/etc/opcua-server/config.json:ro` | `-v ./conf.d:/etc/opcua-server/conf.d:ro -e OPCUA_CONFIG_DIR=/etc/opcua-server/conf.d` | `-e OPCUA__log__level=debug` | `docker run IMAGE --set endpoint.port=4841` (options go to the server) |
| Compose | `config/*.json` | [`compose/conf.d`](../compose/conf.d) with [`compose.overrides.yml`](../compose/compose.overrides.yml) | `environment:` | `command: ["--set", "..."]` |
| Kustomize | the overlay's `config.json` | component [`config-overrides`](../deploy/kubernetes/components/config-overrides) | a patch on the container `env` | a patch on `args` |
| Helm | `config:` | `configOverrides:` (file name → object) | `configEnv:` (`endpoint.port: 4841`) | `args:` |

Docker:

```bash
docker run --rm -p 4840:4840 \
  -v "$PWD/conf.d:/etc/opcua-server/conf.d:ro" -e OPCUA_CONFIG_DIR=/etc/opcua-server/conf.d \
  -e OPCUA__endpoint__app_name="Line 3" -e OPCUA__log__format=json \
  ghcr.io/jakobgabriel/opcua-server:main --set limits.max_sessions=500
```

Helm:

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

Kustomize:

```yaml
# kustomization.yaml of your overlay
resources: [../../overlays/demo]
components: [../../components/config-overrides]
configMapGenerator:
  - name: opcua-server-config-overrides
    behavior: replace
    files: [10-site.json]
```

## Secrets

Keep secrets out of the files you commit:

- `auth.username_password[].password_env` and `hub.auth.tokens[].token_env`
  name environment variables; the server refuses to start when one is unset.
- `${VAR}` works in any string, e.g. a broker password in a connector config:
  `"password": "${MQTT_PASSWORD}"`.
- A layer file mounted from a Kubernetes Secret or a Docker secret into the
  config directory merges like any other.

`--print-config` masks `password`, `token`, `token_sha256`, `secret`,
`client_private_key` and every key ending in `_password`, `_token` or
`_secret`.
