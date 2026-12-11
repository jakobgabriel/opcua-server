# Architecture

![Architecture](architecture.png)

Source: [architecture.mmd](architecture.mmd) (Mermaid).

```
                    +------------------+
   --port/--users   |  opcua-server CLI  |  (Python / Typer)
   --simulator ...  | python/...       |
                    +---------+--------+
                              | renders + validates JSON
                              v
                    +------------------+
                    | docker run/compose|
                    +---------+--------+
                              |
                              v
   +-------------------------------------------------+
   |  Container: alpine:3.20  (non-root user opcua)  |
   |                                                 |
   |   /usr/local/bin/entrypoint.sh                  |
   |     -> optional cert auto-gen (openssl)         |
   |     -> exec opcua-server                   |
   |                                                 |
   |   opcua-server (C, links open62541 v1.4.6) |
   |     - srv_config.c   parses JSON via cJSON     |
   |     - srv_security.c Security + AccessControl  |
   |     - srv_demo_*.c   Demo nodes/methods/events |
   |     - srv_simulators.c repeated callbacks      |
   |     - srv_nodeset_loader.c  user XML at runtime|
   |     - srv_pubsub.c   UDP/MQTT/Ethernet         |
   |     - srv_historizing.c in-memory history      |
   |                                                 |
   |   opcua-healthprobe (small UA_Client → 4840)    |
   +-----------------------+-------------------------+
                           |
                opc.tcp://localhost:4840
                           |
            +--------------+---------------+
            |                              |
            v                              | OPC UA client session, user role "hub"
     asyncua / UaExpert /                  | (only it may add/delete nodes, and
     other OPC UA clients                  |  only in urn:opcua-server:hub)
                                           |
   +---------------------------------------+---------+
   |  Container: python:3.12-slim  (opcua-hub)  |
   |                                                 |
   |   REST API (FastAPI)  :8080 /api/v1             |
   |     tags · connectors · routes · stream (SSE)   |
   |                                                 |
   |   tag registry  --projection-->  Objects/Hub/…  |
   |   routing: source -> extract/scale/deadband/    |
   |            min_interval -> target               |
   |   connector runtime (state, backoff, queue)     |
   |     opcua · mqtt · rest · plugins (entry points)|
   +-----------+----------------+--------------------+
               |                |
        MQTT brokers     HTTP APIs, other OPC UA servers
```

## The hub

The hub is a separate process that drives the server as an ordinary OPC UA
client, so the C server keeps no protocol code other than OPC UA. It logs in as
a user with `role: "hub"`. The server's access control lets only that session
add or delete nodes, and only in the namespace `urn:opcua-server:hub`.

- **Tags** are the hub's variables. On every (re)connect the hub rebuilds
  `Objects/Hub` from its registry. Values are written in batches, and a
  subscription on writable tags reports OPC UA client writes back to the hub.
- **Connectors** are instances of a kind (`opcua`, `mqtt`, `rest`, or one
  registered under the entry point group `opcua_hub.connectors`). The
  runtime gives every kind the same lifecycle, reconnect backoff,
  re-subscription, counters and secret masking. See
  [connectors.md](connectors.md).
- **Routes** connect a connector address and a tag, in either direction. Each
  route has its own bounded queue, so a slow target does not hold up the others.
- **State:** objects created through the API are saved to `hub.state_file` when
  `hub.persist` is true.

## Why C, not Python bindings?

`open62541` is a C library. There is no maintained open-source Python
binding in 2025/2026:

- `opcua-python` (the official binding) is **deprecated**.
- Community forks are dead or near-dead.
- `asyncua` / `python-opcua` are pure-Python OPC UA implementations — they
  are *not* open62541. We use `asyncua` only as a client in `examples/`.
- `o6\Python` is a commercial AGPL product (2025) from the open62541
  maintainers' company; appropriate for some users, not for this project.

Therefore the server is a C binary; Python's contribution is the launcher
CLI plus the runtime JSON config schema and validator.

## Build vs runtime configuration

| Layer        | What lives there                                                    |
|--------------|---------------------------------------------------------------------|
| CMake build  | `UA_ENABLE_*` flags (subscriptions, methods, encryption, PubSub …) |
| Runtime JSON | which policies/auth/limits/simulators/PubSub topics are *active*    |

The shipped image is built with everything enabled at compile time, so the
runtime config can flip features on without rebuilding.
