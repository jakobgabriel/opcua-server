# Design

## Context

- The server is a C binary on open62541 v1.4.6 (`server/src/*.c`, ~1.3 k LoC). Its address space
  is built once at startup from one JSON file parsed with cJSON; unknown top-level keys are
  ignored by the parser, while `config/schema/opcua-ramp.schema.json` (used by the Python CLI)
  has `additionalProperties: false`.
- Access control is `UA_AccessControl_default` (`ramp_security.c`), which lets **every**
  authenticated session add and delete nodes. The new hub user makes that matter.
- Demo variables live in namespace `urn:opcua-ramp:demo` (`ns=2` today) and are read-only.
- Python is already in the repo (CLI, `asyncua` in examples/tests); the image is Alpine.
- Requirements: see `specs/` (management-api, tag-registry, connectors/*, routing).

## Goals / Non-Goals

**Goals:**
- One connector contract that a new protocol can implement in a single Python module, without
  touching the API, routing or tag code.
- Keep the C server the only OPC UA endpoint and keep it usable alone, exactly as today.
- Handle a few thousand tags and ~1 000 value changes/s end-to-end on one core.

**Non-Goals:**
- Hard real-time or sub-10 ms latency paths (use native OPC UA PubSub for that).
- Sparkplug B, Modbus, S7, SQL connectors (the interface must allow them; they are later changes).
- A web UI. The OpenAPI document is the UI for now (Swagger UI is served as a convenience).
- Multi-instance / HA hub.

## Decisions

### D1. A separate Python "hub" service drives the C server over OPC UA

```
 REST clients ──HTTP──► hub (Python, asyncio)
                        ├─ management API (FastAPI)
                        ├─ tag registry ─┐
                        ├─ router        │ OPC UA client session (hub user)
                        └─ connectors    │ AddNodes / Write / Subscribe
                           ├ opcua ──► remote OPC UA servers
                           ├ mqtt  ──► brokers
                           └ rest  ──► HTTP APIs / ◄── webhooks
                                         ▼
                        opcua-ramp-server (C) ──opc.tcp──► OPC UA clients
```

The hub exposes tags by calling OPC UA `AddNodes`/`DeleteNodes`/`Write` on the local server
and sees OPC UA client writes through a subscription on its own tag nodes.

*Alternatives considered:*
- **Embed HTTP + connectors in C** (civetweb + MQTT-C + libcurl). One process and lowest
  latency, but a REST API with JSON Schema validation, OpenAPI, SSE, three protocol clients and
  a plugin mechanism in C is several times the code and much harder to extend. Rejected.
- **Replace the server with a pure-Python OPC UA server (asyncua).** Simplest code, but
  drops open62541's performance, security policies and PubSub, which are the reason this repo
  exists. Rejected.
- **Custom IPC (Unix socket) between hub and C server.** Faster than OPC UA for writes, but a
  second protocol to maintain; standard OPC UA keeps the C side almost unchanged. Can be added
  later behind the same tag-registry code if throughput is short.

### D2. Python stack
FastAPI + uvicorn (OpenAPI 3.1 generated from the models, SSE via `StreamingResponse`),
pydantic v2 for API models, `jsonschema` for connector config (kind schemas are plain JSON
Schema so they can be shipped in the OpenAPI document), `asyncua` for both the local session
and the `opcua` connector, `aiomqtt` (paho-mqtt 2, MQTT 3.1.1 and 5) for `mqtt`, `httpx` for
`rest`. Python ≥ 3.11 for the hub (`asyncio.TaskGroup`, `ExceptionGroup`). The existing CLI
package keeps Python ≥ 3.9 and stays dependency-light; the hub is a separate package in
`hub/` (`opcua-ramp-hub`).

### D3. Connector contract as an abstract base class plus entry points

```python
class Connector(ABC):
    kind: ClassVar[str]; title: ClassVar[str]; version: ClassVar[str]
    capabilities: ClassVar[frozenset[Capability]]
    config_schema: ClassVar[dict]            # JSON Schema; secret fields flagged "x-secret": true

    def __init__(self, id: str, config: dict, ctx: ConnectorContext): ...
    async def start(self) -> None            # connect; raise PermanentError / TransientError
    async def stop(self) -> None
    def validate_address(self, addr: str, role: Literal["source","target"]) -> None
    async def read(self, addrs: list[str]) -> list[ValueRecord]           # if "read"
    async def write(self, addr: str, v: ValueRecord, opts: dict) -> None  # if "write"/"publish"
    async def subscribe(self, addr: str, opts: dict) -> Subscription     # if "subscribe"
    async def browse(self, node: str | None) -> list[BrowseItem]         # if "browse"
```

`ConnectorContext` gives a connector its logger, a `deliver(addr, ValueRecord)` callback for
pushed data, a state reporter and a backoff helper. The **runtime** (not each connector) owns
the lifecycle state machine, reconnection loop, counters and secret masking, so connectors stay
small and behave identically. Kinds are found through the Python entry-point group
`opcua_ramp_hub.connectors`; the three built-in kinds register the same way, so external
packages are first-class.

*Alternative:* per-kind subprocesses speaking a JSON-RPC protocol (language-neutral plugins).
More isolation, much more machinery; deferred. The ABC can be wrapped by such an adapter later.

### D4. Tags are hub-owned; OPC UA nodes are a projection
The tag registry is authoritative for tag metadata and last value; the OPC UA node mirrors it.
On hub start, the hub deletes and re-creates everything under its namespace
(`urn:opcua-ramp:hub`) from config + state file, so the two can never drift after a restart.
Nodes use string NodeIds equal to the tag name and folders per path segment.

### D5. Server-side change: role-restricted node management
`ramp_security.c` wraps the default access-control callbacks: `allowAddNode`,
`allowAddReference`, `allowDeleteNode`, `allowDeleteReference` succeed only for the session
whose user is `hub.server_user` (configured in the server config as a normal user entry flagged
`"role": "hub"`), and only for nodes in the hub namespace. All other sessions lose node
management — this also closes today's "anyone can add nodes" gap. Tag nodes always get
`AccessLevel = CurrentRead|CurrentWrite` (so the hub can update them); for `access: read` the
hub requests `UserAccessLevel = CurrentRead` in AddNodes. The server records those NodeIds
and its `getUserAccessLevel` hook drops CurrentWrite for every non-hub session, so clients get
`BadUserAccessDenied`. (`BadNotWritable` would need a read-only AccessLevel, which would also
block the hub.)

### D6. Detecting OPC UA client writes and echo suppression
The hub subscribes (sampling 0 / exception-based) to all `readwrite` tag nodes. Each value the
hub writes is remembered with its origin until the matching data change returns; a data change
with no pending hub write is treated as an OPC UA client write (origin `opcua-client`). The
router carries `origin` on every `ValueRecord` and skips targets equal to the origin
(routing spec, "Routes do not echo").

### D7. Configuration and persistence
New optional top-level `hub` object in the existing config file (schema updated; C parser
ignores it):

```json
"hub": {
  "enabled": true,
  "listen": "0.0.0.0:8080",
  "server": {"endpoint": "opc.tcp://opcua-server:4840", "user": "hub", "password_env": "HUB_OPCUA_PASSWORD"},
  "auth": {"tokens_file": "/run/secrets/hub-tokens.json", "allow_anonymous": false},
  "persist": true, "state_file": "/var/lib/opcua-ramp/hub/state.json",
  "connectors": [...], "tags": [...], "routes": [...]
}
```

Tokens are stored as SHA-256 hashes with role. The state file holds API-made objects only
(`origin: api`); config-declared objects (`origin: config`) are always reloaded from config,
and the state file overrides them only when `persist` is true and the API edited them.
Writes to the state file are atomic (temp file + rename) and debounced (1 s).

### D8. Packaging: second container, same repo
`docker/Dockerfile.hub` (python:3.12-alpine) and a `hub` service in
`compose/compose.hub.yml`, depending on the server's healthcheck; the plain
`docker-compose.yml` is unchanged. A second container keeps one process per container (no
supervisor), lets the hub be restarted/upgraded independently and keeps the C image small.
The CLI gets `opcua-ramp up --hub [--hub-port 8080]` that adds the overlay file.

*Alternative:* one image with both processes under `s6`/`tini` — easier `docker run`, but
couples restarts and doubles the image. Rejected for now.

### D9. Routing engine
Routes compile into: source binding (subscription or poll task) → transform pipeline
(extract → scale → deadband → rate limit) → target writer. Each route owns an `asyncio`
task and a bounded queue (latest-value-wins when full, counted as `dropped`), so a slow
target cannot block other routes. MQTT wildcard routes create tags lazily via `tag_template`.

## Risks / Trade-offs

- [Hub↔server hop adds latency and a failure point] → keep the session on the same host/network,
  batch `Write` calls per 20 ms tick, report it in `/readyz`; native PubSub remains for
  low-latency needs.
- [Throughput of OPC UA `Write` from Python] → batched multi-node writes; benchmark in CI
  (1 000 changes/s target); IPC path (D1 alternative) kept as fallback.
- [Restricting node management breaks someone relying on client-side AddNodes] → it was never
  documented; add a release note and a config escape hatch `auth.allow_node_management_all`.
- [Hub credentials on the server travel in clear with SecurityPolicy None] → docs and the
  `secure` profile make the hub use `Basic256Sha256`/`SignAndEncrypt`; compose keeps port 4840
  traffic on an internal network.
- [Third-party connector code runs in-process] → documented as trusted code; failures are
  contained per connector task, but a blocking call can stall the loop (the runtime warns on
  loop lag > 200 ms).
- [Re-creating hub nodes at startup drops existing OPC UA client monitored items on them] →
  clients see `BadNodeIdUnknown` briefly and must re-subscribe; acceptable for restarts, and
  documented.

## Migration Plan

1. Ship the C access-control change and schema change first; with no `hub` section nothing
   else changes.
2. Ship the hub image and `compose.hub.yml` as opt-in.
3. Rollback: remove the overlay / `--hub`; the server runs as before. The state file can stay.

## Open Questions

- Should tag NodeIds stay string-based on the tag name, or also support user-chosen NodeIds for
  customers that need stable numeric ids? (Additive; does not change this plan.)
- Swagger UI on by default, or only with `hub.docs_ui: true`? (Config flag either way.)
