# Architecture

![Architecture](architecture.png)

Source: [architecture.mmd](architecture.mmd) (Mermaid).

```
   +-----------------------------------------------------------------+
   |  Container: alpine:3.20 (non-root user opcua), tini as PID 1     |
   |   entrypoint.sh -> optional cert auto-gen (openssl)              |
   |                 -> exec opcua-server                             |
   |                                                                  |
   |  opcua-server  (C, links open62541 v1.4.6, one process)          |
   |   OPC UA server                                                  |
   |     srv_config.c         JSON config (cJSON) + schema check      |
   |     srv_security.c       security policies, users, PKI           |
   |     srv_hub_access.c     node management only in the hub ns      |
   |     srv_demo_*.c         demo nodes, methods, events             |
   |     srv_simulators.c     simulated variables                     |
   |     srv_nodeset_loader.c user nodeset2.xml                       |
   |     srv_pubsub.c         OPC UA PubSub (UDP/MQTT/Ethernet)       |
   |     srv_historizing.c    in-memory history                       |
   |   Gateway (server/src/gw)                                        |
   |     gw_http.c, gw_api*.c REST, SSE and WebSocket API on :8080    |
   |     gw_tags.c, gw_ua.c   tags as nodes in urn:opcua-server:hub   |
   |     gw_routes.c          routes                                  |
   |     gw_bridges.c, gw_bridge_*.c  the six bridge directions       |
   |     gw_conns.c           connector runtime                       |
   |     gw_kind_*.c          opcua, mqtt, sparkplug, websocket,      |
   |                          rest, modbus                            |
   |                                                                  |
   |  opcua-healthprobe (small UA_Client -> 4840)                     |
   +-------+---------------+----------------+---------------+---------+
           |               |                |               |
     opc.tcp :4840    HTTP/WS :8080    MQTT / Sparkplug   other OPC UA
     OPC UA clients   API clients,     brokers            servers, HTTP
                      WebSocket peers                     APIs, WS servers
```

## The gateway

The gateway runs inside the server process, on its own thread. It owns the tag
registry, routes, bridges and connectors and talks to the OPC UA server through
open62541's server API, so there is no client session and no second process.

- **Tags** are OPC UA variables in `urn:opcua-server:hub` below `Objects/Hub`.
  Gateway values are written into the address space in batches
  (`hub.write_batch_ms`); writes by OPC UA clients come back as callbacks.
- **Connectors** are instances of a kind (`opcua`, `mqtt`, `sparkplug`,
  `websocket`, `rest`, `modbus`). Each runs its I/O on its own thread; the runtime gives
  every kind the same lifecycle, reconnect backoff, re-subscription, offline
  queue, counters and secret masking. See [connectors.md](connectors.md).
- **Routes** connect a connector address and a tag, in either direction. Each
  route has its own bounded queue, so a slow target does not hold up the others.
- **Bridges** mirror whole trees between OPC UA and MQTT, Sparkplug B or
  WebSocket, in both directions, including write-back, methods and events. See
  [bridges.md](bridges.md), [protocols.md](protocols.md) and
  [methods.md](methods.md).
- **Gateway methods** (bridge `commands`, Sparkplug `Rebirth()`) are
  asynchronous OPC UA methods: the server thread hands the call to the gateway
  and never blocks on a device.
- **State:** objects created through the API are saved to `hub.state_file` when
  `hub.persist` is true.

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
