---
slug: /
sidebar_position: 1
---

# Getting started

opcua-server is an OPC UA server built on [open62541](https://github.com/open62541/open62541)
with a built-in **gateway**: it connects the server's address space to MQTT, Sparkplug B,
WebSocket, HTTP APIs and other OPC UA servers, in both directions. It is one C binary,
configured with one JSON file, shipped as a small Alpine image.

```mermaid
flowchart LR
  ua["OPC UA clients<br/>SCADA · MES · apps"] -- opc.tcp :4840 --> srv
  web["REST · WebSocket clients"] -- HTTP :8080 --> srv
  srv["opcua-server<br/>OPC UA server + gateway"]
  srv <--> mqtt[("MQTT broker / UNS")]
  srv <--> sp[("Sparkplug B hosts")]
  srv <--> ws[("WebSocket peers")]
  srv <--> plc[("PLCs<br/>Modbus · S7 · TwinCAT ADS · Omron FINS · EtherNet/IP")]
  srv <--> other[("Other OPC UA servers,<br/>HTTP APIs")]
  srv -. "edge fleet:<br/>one container per PLC" .-> edges[("Edge containers<br/>in Kubernetes or Compose")]
```

The [architecture](architecture.md) page shows what is inside.

## 1. Start a server

With Docker:

```bash
docker run --rm -p 4840:4840 ghcr.io/jakobgabriel/opcua-server:main
# Listening on opc.tcp://0.0.0.0:4840
```

(Images are published by the release workflow. To build one yourself:
`docker build -t opcua-server -f docker/Dockerfile .`)

Or from the repository, with Docker Compose:

```bash
docker compose -f compose/docker-compose.yml up -d
```

The default configuration is an open demo: anonymous access, security policy `None`, and a
`Demo` folder with simulated variables (`Sine`, `Ramp`, `Counter`, `Random`), the methods
`Add(a, b)` and `Echo(message)`, and periodic events.

## 2. Connect a client

Any OPC UA client works: UaExpert, open62541, asyncua, Node-RED, a SCADA system. Connect to
`opc.tcp://localhost:4840` and browse `Objects/Demo`.

The repository has small C clients (see [Development](development.md) to build them):

```bash
./server/build/example_browse_read      # browse and read Demo
./server/build/example_subscribe        # 10 updates of Demo/Sine
./server/build/example_call_method      # Add(2, 3) and Echo("...")
```

## 3. Turn on the gateway

The gateway serves a REST and WebSocket API on port 8080. It is enabled by the `hub` section of
the configuration; [`config/hub.json`](../config/hub.json) is a ready example:

```bash
HUB_ADMIN_TOKEN=change-me \
  docker compose -f compose/docker-compose.yml -f compose/compose.hub.yml up -d
curl -s localhost:8080/readyz
```

The interactive API documentation is at `http://localhost:8080/api/v1/docs`.

## 4. Connect something

Create a tag (an OPC UA variable under `Objects/Hub`), an MQTT connector and a route from a topic
into the tag:

```bash
export HUB=http://localhost:8080 AUTH="Authorization: Bearer change-me"

curl -s -X POST $HUB/api/v1/tags -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"name": "Line1/Speed", "datatype": "double", "unit": "m/min"}'
curl -s -X POST $HUB/api/v1/connectors -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"id": "broker1", "kind": "mqtt", "config": {"broker_url": "mqtt://mosquitto:1883"}}'
curl -s -X POST $HUB/api/v1/routes -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"id": "speed-in", "source": "broker1:plant/line1/speed", "target": "tag:Line1/Speed"}'
```

A message on `plant/line1/speed` now updates `Objects/Hub/Line1/Speed`, and OPC UA clients see
it. To mirror whole trees instead of single values, use a [bridge](bridges.md).

## Where next

| You want to | Read |
|---|---|
| See everything the server and gateway can do | [Features](features.md) |
| Move data between OPC UA and MQTT, Sparkplug B or WebSocket | [Protocols and directions](protocols.md), [Bridges](bridges.md) |
| Call methods across protocols | [Methods](methods.md) |
| Configure the server | [Configuration reference](config-reference.md), [Security](security.md) |
| Run it in production | [Docker](deployment/docker.md), [Kubernetes](deployment/kubernetes.md), [Helm](deployment/helm.md), [Production checklist](deployment/production.md) |
