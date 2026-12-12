# Make the whole stack configurable

## Why

Operators want every part of the stack under their control, without rebuilding the image or
forking the chart. The current state falls short in three ways.

1. **One monolithic file.**
   - Changing one value (a port, a broker URL, a log level) means copying and editing the whole
     config.json.
   - There is no way to layer a site-specific override on top of a shared base.
   - There is no way to set a value from the environment, which is the native mechanism in
     Docker, Compose and Kubernetes.
2. **Settings that are declared but not applied.**
   - `endpoint.host`: the server always binds every interface.
   - `security.trust_list_dir`, `issuer_list_dir` and `revocation_list_dir`: every client
     certificate is accepted.
   - `auth.x509`: the X.509 user token is offered whatever its value.
   - `discovery.lds_url`: the server never registers with an LDS.
3. **Hard-coded values.**
   - Most open62541 server limits are fixed: session timeouts, subscription bounds, operation
     limits, message sizes.
   - Build info is fixed.
   - The demo folder is always created.
   - Simulators are always doubles under `Demo`.
   - Certificate parameters live in the container entrypoint, so they only exist in the image.
   - Gateway buffer and queue sizes, the state save delay and the log format are compiled in.

## What changes

- **Configuration layering.** The effective configuration is built from, in order:
  1. one or more files (`--config`, repeatable);
  2. a directory of overrides (`--config-dir`, `$OPCUA_CONFIG_DIR`);
  3. environment overrides (`OPCUA__<path>=<value>`);
  4. command-line overrides (`--set <path>=<value>`).

  `${VAR}` / `${VAR:-default}` interpolation is applied to string values. Arrays of identified
  objects (connectors, tags, routes, bridges, users, tokens, simulators) merge by identity.
  `--print-config` shows the effective result with secrets masked. `--validate` checks the
  effective result.
- **Server settings.** Every value declared in the schema is applied, and these are added:
  - all open62541 limits;
  - listen URLs and message sizes;
  - security modes;
  - client certificate verification (`accept_all` or `trust_list`);
  - X.509 user tokens on or off;
  - certificate auto-generation in the server, with subject, SAN, key size and validity;
  - LDS registration;
  - build info and shutdown delay;
  - a demo folder that can be switched off;
  - simulators with a folder, node id, data type and more waveforms;
  - log format (`text` or `json`);
  - historizing capacity.
- **Gateway limits.** `hub.limits` sets the HTTP body size, the WebSocket message size and
  queues, the route queue size, the number of bridge writes in flight and the state save delay.
- **Deployment.** The entrypoint no longer rewrites the config.
  - Compose and Kustomize get override examples.
  - The Helm chart gains `configOverrides` (mounted as the config directory), `configEnv`
    (`OPCUA__` variables), `args`, extra containers and init containers, lifecycle hooks,
    scheduling knobs and extra service ports.

## Impact

- New: `server/src/gw/gw_cfgsrc.c` (layering, in the gateway library so the unit tests reach it),
  `server/src/srv_cert.c` (certificate generation), `server/src/srv_settings.c` (listen, limits,
  build info, LDS).
- Changed:
  - `main.c`, `srv_config.c`, `srv_security.c`, `srv_simulators.c`, `srv_demo_nodes.c`,
    `srv_log.c` and `srv_historizing.c`;
  - gateway config, HTTP, WebSocket, routes, bridges and state;
  - the schema, the entrypoint, the Helm chart, the Kustomize examples and the docs.
- **Compatible by default.** Every new key defaults to today's behaviour, with these exceptions:
  - `endpoint.host` now binds, so a config that set it to a host name must use `0.0.0.0` or
    remove it to keep listening on every interface;
  - a config whose `security.policies` lacks `"None"` no longer exposes a None endpoint
    (before, one was always added); GetEndpoints still answers over None;
  - the X.509 user token is offered only with `auth.x509: true` (before, always);
  - simulator waveforms are timed by `interval_ms` (before, each update counted as one second).
