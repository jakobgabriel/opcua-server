---
sidebar_position: 1
---

# Docker

## The image

[`docker/Dockerfile`](../../docker/Dockerfile) has three stages:

| Stage | Contents |
|---|---|
| `builder` | Alpine, open62541 v1.4.6 built from source with encryption (mbedTLS), PubSub, history, discovery, NodeSet loader; then the server |
| `test` | `builder` plus Mosquitto, the tests and the C client examples; runs `ctest` (used by CI) |
| `runtime` | Alpine with the runtime libraries, `opcua-server`, `opcua-healthprobe`, the entrypoint and scripts |

Published images (by `.github/workflows/release.yml`):

| Tag | Built from | Platforms |
|---|---|---|
| `ghcr.io/jakobgabriel/opcua-server:main` | every push to `main` | linux/amd64 |
| `…:sha-<commit>` | every push to `main` | linux/amd64 |
| `…:X.Y.Z`, `…:X.Y`, `…:latest` | tag `vX.Y.Z` | linux/amd64, linux/arm64 |

Build it yourself:

```bash
docker build -t opcua-server -f docker/Dockerfile .
# open62541 version and base image are build arguments
docker build -t opcua-server --build-arg OPEN62541_TAG=v1.4.6 --build-arg ALPINE_VERSION=3.20 -f docker/Dockerfile .
```

The image has all connectors. For one with fewer, name them
([Connector modules](../connector-modules.md#choosing-the-modules-of-a-build)):

```bash
docker build -t opcua-server:s7 --build-arg CONNECTORS=s7,modbus -f docker/Dockerfile .
```

Behind a proxy that build containers cannot reach directly, pass `--network host` (and the
proxy's CA, if it intercepts TLS).

## Ports, user, paths

| | |
|---|---|
| `4840/tcp` | OPC UA (opc.tcp) |
| `8080/tcp` | gateway HTTP API: REST, SSE, WebSocket (when `hub` is configured) |
| `4840/udp`, `5353/udp` | PubSub UDP, mDNS |
| User | `10001:10001` (numeric, non-root) |
| `/etc/opcua-server/config.json` | default configuration (the open demo) |
| `/var/lib/opcua-server/pki` | certificates: `own/`, `trusted/`, `issuer/`, `crl/` |
| `/var/lib/opcua-server/hub` | gateway state file (`hub.state_file`) |
| `/var/lib/opcua-server/nodesets` | NodeSet2 XML files |

## Environment

| Variable | Default | Meaning |
|---|---|---|
| `OPCUA_CONFIG` | `/etc/opcua-server/config.json` | configuration file |
| `OPCUA_CONFIG_DIR` | | directory of `*.json` layers merged over it, in name order |
| `OPCUA__<path>` | | one setting, e.g. `OPCUA__log__level=debug`, `OPCUA__hub__limits__route_queue=5000` (see [Configuration](../configuration.md)) |
| `OPCUA_PORT` | `4840` | port the health check probes |
| `OPCUA_PROBE_ENDPOINT` | | endpoint for `opcua-healthprobe` instead of `opc.tcp://127.0.0.1:$OPCUA_PORT` |
| `MALLOC_ARENA_MAX` | `2` | glibc malloc arenas; more arenas keep more freed memory resident after bursts (about 30% more at 100,000 tags) |
| any name in `token_env` / `password_env` | | API tokens and OPC UA passwords; the server refuses to start when one is missing |

## Start-up

The entrypoint ([`docker/entrypoint.sh`](../../docker/entrypoint.sh)), under `tini`, creates
the PKI directories on an empty volume and starts the server; arguments that start with `-` go
to `opcua-server` (`docker run IMAGE --set log.level=debug`). The server itself:

1. builds the configuration from `$OPCUA_CONFIG`, `$OPCUA_CONFIG_DIR`, `OPCUA__` variables and
   `--set` ([Configuration](../configuration.md)), and validates it against its schema: any error
   exits with status 1;
2. when a security policy other than `None` is configured without `security.cert_file`, creates a
   self-signed certificate in `pki/own` (once; it is kept on the volume; see
   [security](../security.md#server-certificate)).

The image's `HEALTHCHECK` runs `opcua-healthprobe` (an OPC UA client that reads the server
state, anonymously over `None`) and falls back to a TCP check of the port for configurations
without anonymous access.

## Examples

```bash
# open demo
docker run --rm -p 4840:4840 opcua-server

# your configuration, certificates on a volume
docker run -d --name opcua -p 4840:4840 \
  -v "$PWD/config/secure.json:/etc/opcua-server/config.json:ro" \
  -v opcua-pki:/var/lib/opcua-server/pki \
  opcua-server

# gateway, token from the environment, state on a volume
docker run -d --name opcua -p 4840:4840 -p 8080:8080 \
  -e HUB_ADMIN_TOKEN="$(openssl rand -hex 32)" \
  -v "$PWD/config/hub.json:/etc/opcua-server/config.json:ro" \
  -v opcua-pki:/var/lib/opcua-server/pki \
  -v opcua-state:/var/lib/opcua-server/hub \
  opcua-server

# the same image for every site: layers and single overrides
docker run -d --name opcua -p 4840:4840 \
  -v "$PWD/conf.d:/etc/opcua-server/conf.d:ro" -e OPCUA_CONFIG_DIR=/etc/opcua-server/conf.d \
  -e OPCUA__endpoint__app_name="Line 3" -e OPCUA__log__format=json \
  opcua-server --set limits.max_sessions=500

# print the effective configuration (secrets masked)
docker run --rm -e OPCUA__log__level=debug opcua-server --print-config

# check a configuration without starting
docker run --rm -v "$PWD/my.json:/c.json:ro" opcua-server --validate /c.json

# Modbus RTU: pass the serial adapter in and grant its group to user 10001
docker run -d --device /dev/ttyUSB0 --group-add "$(stat -c %g /dev/ttyUSB0)" \
  -v "$PWD/rtu.json:/etc/opcua-server/config.json:ro" -p 4840:4840 opcua-server
```

## Hardened run

The image runs with a read-only root filesystem and no capabilities when `/tmp` and the two data
directories are writable. This is how the Kubernetes manifests run it, and what
[`ci/pod-smoke.sh`](../../ci/pod-smoke.sh) tests:

```bash
docker run -d --name opcua \
  --user 10001:10001 --read-only --cap-drop ALL --security-opt no-new-privileges \
  --tmpfs /tmp:size=16m \
  -v opcua-pki:/var/lib/opcua-server/pki -v opcua-state:/var/lib/opcua-server/hub \
  -p 4840:4840 opcua-server
```

Stop the container with `docker stop` (SIGTERM): the gateway writes pending state before it
exits. `docker kill` can lose the last second of API changes.
