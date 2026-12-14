---
sidebar_position: 2
---

# Docker Compose

[`compose/docker-compose.yml`](../../compose/docker-compose.yml) defines the server (built from
the repository, or `$OPCUA_SERVER_IMAGE`). To try every protocol against simulated PLCs and a
Node-RED process on your own machine, use the [laptop lab](laptop-lab.md) instead. Overlay files
switch the configuration:

| Files | What runs | Config |
|---|---|---|
| `docker-compose.yml` | open demo on 4840 | [`config/default.json`](../../config/default.json) |
| `+ compose.secure.yml` | encrypted endpoints, username/password, generated certificate | [`config/secure.json`](../../config/secure.json) |
| `+ compose.pubsub-mqtt.yml` | Mosquitto on 1883, the server publishes `Sine` over PubSub MQTT | [`config/pubsub-mqtt.json`](../../config/pubsub-mqtt.json) |
| `+ compose.overrides.yml` | layers [`compose/conf.d`](../../compose/conf.d) and `OPCUA__` variables over any of the above | — |
| `+ compose.hub.yml` | the gateway on 8080 with an admin token from `HUB_ADMIN_TOKEN`, state on a volume | [`config/hub.json`](../../config/hub.json) |

```bash
cd compose

# demo
docker compose -f docker-compose.yml up -d

# secure profile
docker compose -f docker-compose.yml -f compose.secure.yml up -d

# PubSub to Mosquitto
docker compose -f docker-compose.yml -f compose.pubsub-mqtt.yml up -d
mosquitto_sub -h localhost -t 'opcua/server/#' -v

# server + gateway
HUB_ADMIN_TOKEN=$(openssl rand -hex 32) docker compose -f docker-compose.yml -f compose.hub.yml up -d
curl -s localhost:8080/readyz
```

Variables: `OPCUA_PORT` (published OPC UA port, default 4840), `HUB_PORT` (published API port,
default 8080), `OPCUA_SERVER_IMAGE` (use a published image instead of building).

Volumes: `opcua-pki` keeps the certificate between restarts; `hub-state` keeps objects created
through the API. NodeSet files are mounted read-only from [`nodesets/`](../../nodesets).

## Overrides without copying a config

`compose.overrides.yml` mounts `compose/conf.d` as the config directory and sets single values
with `OPCUA__` variables; it works on top of every other file:

```bash
cd compose
SITE_NAME=line3 docker compose -f docker-compose.yml -f compose.hub.yml -f compose.overrides.yml up -d
docker compose -f docker-compose.yml -f compose.overrides.yml run --rm opcua-server --print-config
```

Put your differences into `conf.d/*.json` (merged in name order) or into `environment:`; see
[Configuration](../configuration.md) for the merge rules.

## Your own configuration

Copy a file from `config/` into `compose/`, check it, and mount it in an overlay of your own
(Compose resolves relative paths against the directory of the first file, `compose/`):

```bash
cp config/hub.json compose/my-config.json
docker run --rm -v "$PWD/compose/my-config.json:/c.json:ro" --entrypoint opcua-server \
  ghcr.io/jakobgabriel/opcua-server:main --validate /c.json
```

```yaml
# compose/compose.mine.yml
services:
  opcua-server:
    environment:
      HUB_ADMIN_TOKEN: ${HUB_ADMIN_TOKEN:?}
      OPCUA_OPERATOR_PASSWORD: ${OPCUA_OPERATOR_PASSWORD:?}
    ports:
      - "8080:8080"
    volumes:
      - ./my-config.json:/etc/opcua-server/config.json:ro
      - opcua-pki:/var/lib/opcua-server/pki
      - hub-state:/var/lib/opcua-server/hub

volumes:
  hub-state:
```

```bash
cd compose && docker compose -f docker-compose.yml -f compose.mine.yml up -d
```

## Serial devices (Modbus RTU)

Uncomment `devices` and `group_add` in `compose/compose.overrides.yml` and set the connector to
`"mode": "rtu", "device": "/dev/ttyUSB0"`. The server runs as user 10001, so it needs the device's
group (`stat -c %g /dev/ttyUSB0`).

## With a broker and a dashboard

A typical gateway set-up next to an MQTT broker:

```yaml
services:
  mosquitto:
    image: eclipse-mosquitto:2
    command: ["mosquitto", "-c", "/mosquitto-no-auth.conf"]
    ports: ["1883:1883"]

  opcua-server:
    image: ghcr.io/jakobgabriel/opcua-server:main
    depends_on: [mosquitto]
    environment:
      HUB_ADMIN_TOKEN: ${HUB_ADMIN_TOKEN:?}
    ports: ["4840:4840", "8080:8080"]
    volumes:
      - ./config.json:/etc/opcua-server/config.json:ro
      - opcua-pki:/var/lib/opcua-server/pki
      - hub-state:/var/lib/opcua-server/hub

volumes:
  opcua-pki:
  hub-state:
```

In `config.json`, the MQTT connector reaches the broker by its service name
(`"broker_url": "mqtt://mosquitto:1883"`). Complete configurations for each protocol and
direction are in [Protocols and directions](../protocols.md).
