# REST API gateway

The REST gateway makes the OPC UA server controllable over HTTP **without giving up
OPC UA**. It runs as a FastAPI service that holds a single [`asyncua`](https://github.com/FreeOpcUa/opcua-asyncio)
client session to the running server and proxies REST calls into OPC UA
read/write/call/subscribe operations. Because the OPC UA address space is the single
source of truth, a value written over REST is immediately visible to OPC UA clients and
vice-versa.

```
HTTP client ─┐
             ├─▶  FastAPI gateway  ──asyncua──▶  opc.tcp://server:4840
OPC UA client┘                                    (open62541 C server)
```

## Running

### In-repo (recommended for development)

```bash
pip install -e 'python[api]'

# the OPC UA server must already be running on 4840, e.g.
#   docker compose -f compose/docker-compose.yml up -d

OPCUA_API_OPCUA_URL=opc.tcp://localhost:4840 \
OPCUA_API_KEYS=devkey \
  uvicorn opcua_server.api.app:app --host 127.0.0.1 --port 8000

# interactive docs at http://127.0.0.1:8000/docs
```

Or use the console script: `OPCUA_API_PORT=8000 opcua-server-api`.

### With docker compose

```bash
docker compose -f compose/docker-compose.yml -f compose/compose.api.yml up -d --build
# REST on http://localhost:8000, OPC UA on opc.tcp://localhost:4840
```

This overlay starts the server with `config/api.json` (which loads the writable
nodeset) and runs the gateway with lifecycle endpoints disabled.

## Configuration (`OPCUA_API_*` env vars)

| Variable | Default | Purpose |
|----------|---------|---------|
| `OPCUA_API_OPCUA_URL` | `opc.tcp://localhost:4840` | Upstream OPC UA endpoint |
| `OPCUA_API_OPCUA_USERNAME` / `_PASSWORD` | — | Credentials for the `secure` profile |
| `OPCUA_API_OPCUA_SECURITY_POLICY` | `None` | e.g. `Basic256Sha256` |
| `OPCUA_API_OPCUA_SERVER_CERT` | — | Path to the server cert (encrypted policy) |
| `OPCUA_API_KEYS` | _(empty = auth off)_ | Comma-separated API keys (`X-API-Key`) |
| `OPCUA_API_REQUEST_TIMEOUT_S` | `10` | Per-request OPC UA timeout |
| `OPCUA_API_ENABLE_LIFECYCLE` | `true` | Enable `/admin/server/*` Docker control |

API-key auth applies to mutating routes (write, call) and admin routes. With no keys
configured, auth is disabled — convenient locally, not for production.

## Endpoints

All address-space and admin routes live under `/api/v1`. NodeIds use the canonical OPC UA
string form (`ns=2;s=Sine`); the alias `ns=demo;...` is expanded to the resolved demo
namespace index.

### Address space

| Method & path | Description |
|---------------|-------------|
| `GET /api/v1/nodes?root=<nodeid>` | Browse children of a node (defaults to Objects) |
| `GET /api/v1/nodes/{node_id}/value` | Read a node's value |
| `PUT /api/v1/nodes/{node_id}/value` | Write a value (`{"value": ..., "data_type": "Double"}`) |
| `POST /api/v1/nodes/{node_id}/call` | Call a method (`{"method": "ns=2;s=Add", "args": [...]}`) |
| `GET /api/v1/nodes/{node_id}/history` | Read historized samples |
| `GET /api/v1/subscriptions/stream?node_id=...` | SSE stream of value changes |

### Admin

| Method & path | Description |
|---------------|-------------|
| `GET /api/v1/admin/profiles` | List config profiles |
| `POST /api/v1/admin/config/render` | Render a config from a profile + overrides |
| `POST /api/v1/admin/config/validate` | Validate a config against the schema |
| `POST /api/v1/admin/server/up` / `down` / | Start/stop the server container (lifecycle) |
| `GET /api/v1/admin/server/health` | Docker health + OPC UA connection state |
| `GET /api/v1/admin/server/logs` | Tail container logs |

Meta: `GET /healthz`, `GET /readyz`, `GET /api/v1/version`.

## Writable nodes

The Demo simulator variables are read-only and overwritten on every tick, so they cannot
be the target of a write. The gateway ships a small **writable nodeset**
(`nodesets/writable/Writable.NodeSet2.xml`) defining a `WritableVars` folder with
read/write variables:

| NodeId | Name | Type |
|--------|------|------|
| `ns=1;i=2001` | Setpoint | Double |
| `ns=1;i=2002` | Target | Double |
| `ns=1;i=2003` | Enabled | Boolean |
| `ns=1;i=2004` | Label | String |

Add the nodeset to the server's `nodeset_files` (the `config/api.json` profile already
does) and writes to these nodes persist and are visible over both REST and OPC UA.

## Example

```bash
KEY=devkey
BASE=http://localhost:8000/api/v1

# browse the demo folder
curl "$BASE/nodes?root=ns=2;s=Demo"

# read a live simulator value
curl "$BASE/nodes/ns=2;s=Sine/value"

# write a writable node, then read it back
curl -X PUT "$BASE/nodes/ns=1;i=2001/value" \
     -H "X-API-Key: $KEY" -H 'Content-Type: application/json' \
     -d '{"value": 42.5, "data_type": "Double"}'
curl "$BASE/nodes/ns=1;i=2001/value"

# call a method
curl -X POST "$BASE/nodes/ns=2;s=Demo/call" \
     -H "X-API-Key: $KEY" -H 'Content-Type: application/json' \
     -d '{"method": "ns=2;s=Add", "args": [{"value": 2.0}, {"value": 3.0}]}'

# stream value changes (Ctrl-C to stop)
curl -N "$BASE/subscriptions/stream?node_id=ns=2;s=Sine&interval_ms=200"
```
