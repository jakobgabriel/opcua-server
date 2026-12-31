# Architecture

![opcua-server in layers: PLCs in the field, one edge container per PLC, the MQTT broker or an OPC UA server, this server, and the consumers to the north](architecture.svg)

Read the picture from the bottom up:

| Layer | What is there |
|---|---|
| **Field** | PLCs and machines: TwinCAT (ADS), Omron (FINS), Mitsubishi (MC protocol), Keyence (Host Link), Panasonic (MEWTOCOL-COM), Saia PCD (Ether-S-Bus), Allen-Bradley Logix (EtherNet/IP), SLC 500 and MicroLogix (PCCC), BACnet/IP devices, Modbus TCP/RTU devices, Siemens S7 (300/400 with `s7`, 1200/1500 with `s7plus`), machines with their own OPC UA server |
| **Edge** | One small `opcua-server` container per PLC, run by Kubernetes or Compose. It reads its PLC with a connector of the PLC's kind and publishes the values as a Sparkplug B edge node. See [Edge fleet](edge-fleet.md) |
| **Transport** | The MQTT broker carries Sparkplug B data, UNS topics and the edges' signed configs. A machine with its own OPC UA server is read directly with the `opcua` connector |
| **This server** | The central `opcua-server`: from the south, the `sparkplug-to-opcua` bridge places every edge's values at its UNS path, `mqtt-to-opcua` and routes bring in any topic, the `opcua` connector reads other servers. In the middle, one address space with tags, machine folders, methods, events and history. The edge fleet registry sends configs and deploys edges |
| **North** | Who uses the data: OPC UA clients on 4840; MQTT and Sparkplug B consumers through the `opcua-to-mqtt` and `opcua-to-sparkplug` bridges; apps on the HTTP API (REST, SSE, WebSocket) on 8080; other WebSocket peers and HTTP APIs through `opcua-to-websocket` and the `rest` connector |

The layers are a choice, not a rule: the PLC connectors (`ads`, `bacnet`, `cip`, `fins`, `keyence`, `melsec`, `modbus`, `panasonic`,
`pccc`, `s7`, `s7plus`, `saia`) also run
directly in the central server, with their `<kind>-to-opcua` bridges, when no edge is wanted.

The OPC UA server (open62541) and the gateway are one C process. The gateway works on the server
through open62541's server API in memory, so there is no client session between them.

The images are drawn by scripts in [`docs/diagrams`](https://github.com/jakobgabriel/opcua-server/tree/main/docs/diagrams);
see [Development](development.md#diagrams).

## Threads

| Thread | What runs there |
|---|---|
| OPC UA server (main) | open62541's network loop: sessions, subscriptions, reads, client writes and method calls |
| Gateway loop | One thread owns all gateway state: tags, routes, bridges, the fleet registry and the state file. Other threads never touch it; they post work to it |
| HTTP | The REST, SSE and WebSocket API; a request runs its handler on the gateway loop |
| One per connector | The connector's network I/O, with reconnect backoff, re-subscription and an offline queue (the MQTT client adds a network thread per broker session) |
| Fleet link, Kubernetes client | The registry's MQTT session and the deploy controller's API requests, each on its own thread |

A slow PLC or broker therefore holds up only its own connector, and every route and bridge has its
own bounded queue.

## A value's way through the gateway

```mermaid
sequenceDiagram
  autonumber
  participant PLC as PLC / broker / server
  participant C as Connector thread
  participant L as Gateway loop
  participant S as OPC UA server
  participant UA as OPC UA client
  PLC->>C: value (poll, notification, message)
  C->>L: deliver (posted, never blocking)
  L->>L: bridge or route maps it to a tag<br/>(scale, deadband, rate)
  L->>S: batched write every hub.write_batch_ms (20 ms)
  S-->>UA: subscription notification
  UA->>S: write a variable / call a method
  S->>L: callback, handed over in memory
  L->>C: write or call on the connector's queue
  C->>PLC: write
  PLC-->>C: result, new value
  C-->>L: confirm (Sparkplug: the value comes back)
  L-->>S: status of the write or call
```

## Source layout

| Where | What |
|---|---|
| `server/src/main.c`, `srv_config.c`, `srv_settings.c` | Start-up, layered JSON config with schema check, server settings and limits |
| `srv_security.c`, `srv_cert.c`, `srv_hub_access.c`, `srv_write_rights.c` | Security policies, write rights of sessions, users, x509 and trust list, generated certificate; node management only in the hub namespace |
| `srv_script.c`, `srv_script_opc.c`, `js/` | The method `ExecuteScript`: access, limits, the object `opc`; the JavaScript interpreter |
| `srv_demo_*.c`, `srv_simulators.c`, `srv_nodeset_loader.c`, `srv_historizing.c`, `srv_pubsub.c` | Demo nodes, methods and events, simulators, NodeSet2 import, in-memory history, PubSub |
| `server/src/gw/gw.c`, `gw_loop.c`, `gw_state.c` | The gateway, its loop thread, the state file |
| `gw_http.c`, `gw_api*.c` | REST, SSE and WebSocket API |
| `gw_tags.c`, `gw_ua.c`, `gw_ua_writes.c`, `gw_routes.c` | Tags as nodes in `urn:opcua-server:hub`, batched writes, routes |
| `gw_bridges.c`, `gw_bridge_ops.c`, `gw_bridge_*.c` | The bridge runtime and each bridge type |
| `gw_write_guard.c`, `gw_write_policy.c`, `gw_write_holds.c`, `gw_audit.c`, `gw_audit_events.c`, `gw_device_tags.c`, `gw_scopes.c`, `gw_api_writes.c` | Every write to a device: freeze, policy, rates, PLC state, second person, audit ([Writing to PLCs safely](plc-writes.md)) |
| `gw_conns.c`, `gw_conn_kinds.c`, `gw_modules.c` | The connector runtime; the registry of kinds and bridges, and the schemas put together from the modules of the build |
| `gw_kinds.c`, `gw_kind_*.c`, `gw_mqtt*.c`, `gw_sp_*.c` | The core's own kinds `opcua`, `mqtt`, `sparkplug` and `websocket`, with the MQTT client and the Sparkplug codec |
| `server/connectors/<kind>/` | A [connector module](connector-modules.md) each for `s7`, `s7plus`, `ads`, `fins`, `melsec`, `keyence`, `panasonic`, `saia`, `cip`, `pccc`, `bacnet`, `modbus` and `rest`: protocol codec, kind and bridge, used by nothing else |
| `server/api/` | The connector API: the only headers a module sees |
| `gw_fleet.c`, `gw_edge.c`, `gw_edge_specs.c`, `gw_edge_msg.c`, `gw_link.c`, `gw_sign.c`, `gw_cmd_auth.c` | Edge fleet: the central registry, edge mode, its objects and messages, the MQTT link, Ed25519 signing, signed write commands |
| `gw_fleet_deploy.c`, `gw_kube.c` | Deploy on click: Kubernetes objects and the API client |
| `server/src/healthprobe.c` | `opcua-healthprobe`, the container's health check |

New source files have at most 500 lines (`ci/module_size.py`, run by `build.yml`). A module that
outgrows that is split into files by concern, with an internal header (`*_int.h`) for what they
share; [Siemens S7](siemens-s7.md#source-files) shows how the S7 code is laid out. Files that were
larger before the rule are listed in `ci/module_size.allow` and may only shrink.

The container is `alpine` with `tini` as PID 1; `entrypoint.sh` can generate a certificate and then
runs `opcua-server` as the non-root user `opcua`.

## The gateway

The gateway runs inside the server process, on its own thread. It owns the tag
registry, routes, bridges and connectors and talks to the OPC UA server through
open62541's server API, so there is no client session and no second process.

- **Tags** are OPC UA variables in `urn:opcua-server:hub` below `Objects/Hub`.
  Gateway values are written into the address space in batches
  (`hub.write_batch_ms`); writes by OPC UA clients come back as callbacks.
- **Connectors** are instances of a kind (`opcua`, `mqtt`, `sparkplug`,
  `websocket`, `rest`, `modbus`, `s7`, `s7plus`, `ads`, `fins`, `melsec`, `keyence`, `panasonic`, `saia`, `cip`, `pccc`, `bacnet`). Each runs its I/O on its own thread; the runtime gives
  every kind the same lifecycle, reconnect backoff, re-subscription, offline
  queue, counters and secret masking. See [connectors.md](connectors.md).
- **Routes** connect a connector address and a tag, in either direction. Each
  route has its own bounded queue, so a slow target does not hold up the others.
- **Bridges** mirror whole trees between OPC UA and MQTT, Sparkplug B or
  WebSocket, in both directions, including write-back, methods and events, and bring
  the declared points of Modbus, S7, ADS, FINS, MELSEC, Keyence, Panasonic, Saia, EtherNet/IP and PCCC PLCs and of BACnet devices into OPC UA. See
  [bridges.md](bridges.md), [protocols.md](protocols.md) and
  [methods.md](methods.md).
- **Gateway methods** (bridge `commands`, Sparkplug `Rebirth()`) are
  asynchronous OPC UA methods: the server thread hands the call to the gateway
  and never blocks on a device.
- **State:** objects created through the API are saved to `hub.state_file` when
  `hub.persist` is true.
- **Edge fleet:** with `hub.fleet` the server keeps a registry of edges (one small
  `opcua-server` per PLC), sends each its signed config over MQTT and, with
  `hub.fleet.kubernetes`, creates their containers. See [Edge fleet](edge-fleet.md).

The server's access control keeps node management (add/delete nodes) to users
with `role: "hub"` and to the namespace `urn:opcua-server:hub` (or allows it to
every session with `auth.allow_node_management_all`); the gateway itself works
in-process and needs no such user.

## Why one C binary?

`open62541` is a C library, and there is no maintained open-source binding for
other languages that wraps it (the official Python binding is deprecated;
pure-Python stacks such as `asyncua` are separate implementations, not
open62541). Writing the gateway in C, in the same process, gives:

- one artifact to build, ship and run, with one configuration file;
- no OPC UA client session between gateway and server: tags, bridge nodes and
  methods are created through the server API, and method calls are handed over
  in memory;
- one toolchain for code, tests (`server/tests`, ctest) and examples
  (`examples/client`).

## Build vs runtime configuration

| Layer        | What lives there                                                    |
|--------------|---------------------------------------------------------------------|
| CMake build  | `UA_ENABLE_*` flags (subscriptions, methods, encryption, PubSub …) |
| Runtime JSON | which policies/auth/limits/simulators/PubSub topics are *active*    |

The shipped image is built with everything enabled at compile time, so the
runtime config can flip features on without rebuilding.
