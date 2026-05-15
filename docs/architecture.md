# Architecture

```
                    +------------------+
   --port/--users   |  opcua-ramp CLI  |  (Python / Typer)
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
   |     -> exec opcua-ramp-server                   |
   |                                                 |
   |   opcua-ramp-server (C, links open62541 v1.4.6) |
   |     - ramp_config.c   parses JSON via cJSON     |
   |     - ramp_security.c Security + AccessControl  |
   |     - ramp_demo_*.c   Demo nodes/methods/events |
   |     - ramp_simulators.c repeated callbacks      |
   |     - ramp_nodeset_loader.c  user XML at runtime|
   |     - ramp_pubsub.c   UDP/MQTT/Ethernet         |
   |     - ramp_historizing.c in-memory history      |
   |                                                 |
   |   opcua-healthprobe (small UA_Client → 4840)    |
   +-----------------------+-------------------------+
                           |
                opc.tcp://localhost:4840
                           |
                           v
                    asyncua / UaExpert /
                    other OPC UA clients
```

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
