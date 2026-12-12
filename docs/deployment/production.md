---
sidebar_position: 5
---

# Production checklist

The default configuration is an open demo. Before a server goes onto a plant network, go
through this list.

## OPC UA security

- [ ] Remove `None` from `security.policies`, or keep it only if clients on a trusted network
      need it. Prefer `Basic256Sha256`, `Aes128_Sha256_RsaOaep` or `Aes256_Sha256_RsaPss`;
      `Basic128Rsa15` and `Basic256` are deprecated by the OPC Foundation.
- [ ] Set `auth.anonymous: false` and give every user a password from a secret
      (`password_env`), not from the file.
- [ ] Decide on the server certificate: the generated self-signed one (kept on the volume, back
      it up: clients trust it), or your own via `security.cert_file`/`key_file`.
- [ ] Keep `auth.allow_node_management_all: false` (node management only in the gateway
      namespace). See [Security](../security.md).
- [ ] Set `endpoint.app_uri` and `app_name` to values that identify this server.

## Gateway API

- [ ] Enable the API only where needed (`hub` section); bind it to the network that needs it.
- [ ] Tokens from secrets (`token_env`) or as hashes (`token_sha256`), at least 32 random bytes
      (`openssl rand -hex 32`). Give dashboards `viewer`, systems that write `operator`, and keep
      `admin` for configuration.
- [ ] Put TLS in front of the API (Ingress, reverse proxy); the API itself speaks plain HTTP.
- [ ] Set `hub.docs_ui: false` if the interactive API docs should not be served.
- [ ] Use TLS and credentials on connectors (`mqtts://`, `wss://`, broker users). Connector
      secrets are masked in API responses.
- [ ] Restrict write-back in bridges with `allow` lists.

## Data and state

- [ ] Persistent volume for `/var/lib/opcua-server/pki` and `/var/lib/opcua-server/hub`, and a
      backup of both.
- [ ] `hub.persist: true` if objects are created through the API; or declare everything in the
      config file (GitOps) and leave the API read-only for people.
- [ ] Size `historizing.max_values_per_node` for the memory limit: history is kept in memory.

## Operations

- [ ] Pin the image to a release tag, not `main`.
- [ ] Check every configuration change with `opcua-server --validate` before it is rolled out
      (the Kubernetes and Helm checks in CI do this for the shipped files).
- [ ] Monitor `/readyz` (503 lists failing connectors and bridges) and the connector statistics
      (`GET /api/v1/connectors`: state, `queued`, `dropped`, last error).
- [ ] Collect logs (stdout/stderr); `log.level: info` in production.
- [ ] Resource limits: start at 512 Mi memory and measure with your tag count, history depth and
      queue sizes.
- [ ] One instance per address space. For several plants or lines, run several releases, each
      with its own client ids and Sparkplug edge node ids.
- [ ] Stop with SIGTERM and a grace period (Kubernetes and `docker stop` do), so the gateway can
      write its state.

## Network

| Port | Who needs it |
|---|---|
| 4840/tcp | OPC UA clients |
| 8080/tcp | API clients, WebSocket peers in server mode, webhooks |
| outbound | brokers, OPC UA servers and HTTP APIs the connectors reach |
| 4840/udp, 5353/udp | only with PubSub UDP or mDNS |

On Kubernetes, the Helm chart's `networkPolicy` restricts inbound traffic to the service ports.
