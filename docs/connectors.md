# Connectors

A **connector** links the hub to one external system: another OPC UA server,
an MQTT broker, an HTTP API. Every connector kind implements the same
contract, so the REST API, routes and the tag registry work with any of them
the same way. Built-in kinds: `opcua`, `mqtt`, `rest`.

## Instances

```json
{
  "id": "broker1",
  "kind": "mqtt",
  "enabled": true,
  "description": "Plant UNS broker",
  "config": {"broker_url": "mqtt://broker:1883", "password": "…"}
}
```

- `id` matches `[a-z0-9][a-z0-9-_]{0,62}` and is unique.
- `config` is validated against the kind's JSON Schema
  (`GET /api/v1/connector-kinds/{kind}`); every violation is reported with its
  JSON pointer, e.g. `/config/broker_url`.
- Fields the schema marks `"x-secret": true` (passwords, tokens) are returned
  as `"***"`. Sending `"***"` back on update keeps the stored secret. Secrets
  are scrubbed from log messages.
- Every kind also accepts `config.reconnect`:
  `{"initial_ms": 1000, "factor": 2, "max_ms": 60000, "jitter": 0.2}`.

## Lifecycle

```
           create/start                    connection lost
 stopped ──────────────► starting ──► running ─────────────► reconnecting
    ▲                       │            │  ▲                    │   │
    │ stop / enabled=false  │ permanent  │  │ partial failure     │   │ backoff,
    └───────────────────────┤ error      ▼  │ cleared             │   │ retry start
                            ▼         degraded                   │   │
                          failed ◄──────────────────────────────-┘   │
                       (no retries)      ◄── back to running ────────┘
```

- **starting → running** when `start()` returns.
- **reconnecting**: `start()` raised a transient error, or the connector
  reported a lost connection. The runtime stops it, waits (exponential backoff
  with jitter) and starts it again. Subscriptions are re-created after every
  successful start, so routes keep working without operator action.
- **failed**: the configuration cannot work (unsupported scheme, untrusted
  certificate). No retries until the config changes.
- **degraded**: running, but with a partial failure the connector reported.
- Changing `config` restarts the connector; routes bound to it stay bound.

`GET /api/v1/connectors/{id}/status` returns `state`, `since`, `last_error`
and the counters `values_in`, `values_out`, `errors` (reset on hub restart).

## Values

Everything a connector delivers or receives is a value record:

```json
{"value": 21.5, "quality": "good", "source_ts": "2026-12-11T10:00:00.000Z", "server_ts": "2026-12-11T10:00:00.012Z"}
```

`quality` is `good`, `uncertain` or `bad`; connectors map their protocol's
status codes to these and may keep the original in `status_detail`. When the
source has no timestamp, `source_ts` equals `server_ts`.

## Addresses

A connector address is written `<connector-id>:<address>`; the part after the
first colon belongs to the kind:

| Kind    | Address                                  | Example                                   |
|---------|------------------------------------------|-------------------------------------------|
| `opcua` | NodeId, or `nsu=<uri>;…`                 | `plc1:ns=3;s=Line1.Speed`                 |
| `mqtt`  | topic (wildcards `+`/`#` only as source) | `broker1:plant/+/speed`                   |
| `rest`  | `[METHOD ]<path>[#<json-pointer>]`       | `mes:GET /api/orders/current#/quantity`   |

## Capabilities

| Capability  | Meaning                                              |
|-------------|------------------------------------------------------|
| `read`      | On-demand reads (`POST /connectors/{id}/read`, poll routes) |
| `write`     | Write a value to an address                          |
| `subscribe` | Push values when they change                         |
| `publish`   | Send values (MQTT publish)                           |
| `browse`    | List children (`GET /connectors/{id}/browse`)        |
| `inbound`   | Receive pushed data through the hub (webhooks)       |
| `call`      | Invoke methods (`POST /connectors/{id}/call`)        |
| `events`    | Event subscriptions (`events:` sources, `GET /events`) |
| `history`   | Historical reads (`GET /connectors/{id}/history`)    |

The hub refuses operations and routes a kind cannot serve
(`capability_not_supported`).

## Built-in kinds

`GET /api/v1/connector-kinds` returns the full config schema of each kind.

### `opcua`

```json
{"id": "plc1", "kind": "opcua", "config": {
  "endpoint_url": "opc.tcp://plc1:4840",
  "security_policy": "Basic256Sha256", "security_mode": "SignAndEncrypt",
  "auth": {"type": "username", "username": "hub", "password": "..."},
  "client_certificate": "/certs/hub.der", "client_private_key": "/certs/hub.key.pem",
  "trusted_server_certs": ["/certs/trusted/"]}}
```

- With a security policy other than `None`, the server certificate must be in
  `trusted_server_certs` (files or directories), or `trust_server_cert` must be
  `true`. Otherwise the connector goes to `failed` and `last_error` names the
  certificate's SHA-256 fingerprint.
- `auth.type` is `anonymous`, `username` or `certificate`. Certificate auth uses
  the client certificate as the user identity.
- Use `nsu=<namespace uri>;…` addresses. The index is looked up again after
  every connect, so the address keeps working when the server renumbers its
  namespaces. Browse returns addresses in this form.
- Subscribe routes become monitored items. `sampling_interval_ms` and
  `queue_size` on the route are passed to the server. An `absolute` deadband on
  a route without `extract`/`scale` is pushed down as a DataChangeFilter.
- Methods: `POST /connectors/{id}/call` reads the method's `InputArguments`
  and converts the JSON values to those types. Enumerations are sent as
  Int32; structured arguments are not supported yet. Acknowledging alarms is
  a method call, too: `Acknowledge` on the condition, with `object` set to the
  condition.
- Events: `events:<NodeId>` as a route source delivers one JSON object per
  event. The route can set `fields`, a list of event field names (default:
  EventId, EventType, SourceNode, SourceName, Time, ReceiveTime, Message,
  Severity), and `min_severity`.
- History: `GET /connectors/{id}/history` works for any node whose
  `Historizing` is set.
- The built-in connector `local` points at the hub's own server
  (`hub.server`), for example `local:nsu=urn:opcua-server:demo;s=Sine`. It
  cannot be changed or deleted. It uses a 100 ms publishing interval, so that bridge chains
  through the local server stay fast.

### `mqtt`

```json
{"id": "broker1", "kind": "mqtt", "config": {
  "broker_url": "mqtts://broker:8883", "protocol_version": "5",
  "username": "hub", "password": "...", "tls": {"ca_file": "/certs/ca.crt"},
  "default_qos": 1, "max_queue": 10000}}
```

- Per route: `format` (`json` or `raw`), `qos`, and `retain`.
- `json` accepts a bare value or an envelope
  `{"value": …, "quality": …, "timestamp": …}` and publishes the envelope. A
  payload that does not parse is dropped and recorded on the route.
- While the broker is unreachable, writes are queued. Up to `max_queue` are
  kept; beyond that the oldest are dropped and counted (`queued` and `dropped`
  in `/status`).
- The default `client_id` is `opcua-hub-<connector id>`, which stays the
  same across restarts.

### `rest`

```json
{"id": "mes", "kind": "rest", "config": {
  "base_url": "https://mes.example.com", "auth": {"type": "bearer", "token": "..."},
  "retries": 2, "inbound": true, "inbound_token": "..."}}
```

- **Sources:** `GET <path>#<pointer>` routes are polled every `poll_interval_ms`.
  A non-2xx response, or a pointer that matches nothing, gives a `bad` value.
- **Targets:** each write sends the value record as JSON, or only the value
  when the route sets `body: "value"`. 5xx, 408, 429 and network errors are
  retried `retries` times with backoff; other 4xx responses are not retried.
- **Webhooks:** with `inbound: true`, `POST /api/v1/connectors/mes/inbound/scrap`
  feeds routes whose source is `mes:/scrap`. The request needs
  `X-Hub-Token: <inbound_token>`; without an `inbound_token` any caller is
  accepted. On a connector that also has `base_url`, set `mode: "subscribe"`
  on webhook routes, otherwise they poll.

## Throughput

`ci/e2e_hub.py --throughput 30` publishes 1 000 values per second for 30 s
(100 topics at 10 values/s). A wildcard route `broker1:e2e/load/+` → `tag:Load`
carries them to 100 tags, and an OPC UA client subscribes to those tags'
nodes. The check fails if any value is missing at the OPC UA client.

| Run | Sent | Rate | Received over OPC UA | Route dropped |
|---|---|---|---|---|
| Native processes, 2026-12-11 (server, hub and Mosquitto on one Linux VM) | 30 000 | 1 000/s | 30 000 | 0 |
| Docker Compose (`ci/e2e-hub.sh`), 2026-12-11, same VM | 30 000 | 1 000/s | 30 000 | 0 |

The `hub-e2e` job in `.github/workflows/e2e.yml` runs the same check with
Docker Compose.

## Writing a connector kind

A kind is a subclass of `opcua_hub.connectors.base.Connector`. The
runtime owns the lifecycle, reconnection, statistics and secret masking, so a
kind only connects, disconnects, validates addresses and moves data.

The example below is a complete kind: an in-memory store. The hub's tests load
this exact code block from this file.

<!-- example: memory-connector -->
```python
from typing import Any

from opcua_hub.connectors.base import (
    CallbackSubscription,
    Connector,
    PermanentError,
    TransientError,
    invalid_address,
)
from opcua_hub.values import Capability, Quality, ValueRecord


class MemoryConnector(Connector):
    kind = "memory"
    title = "In-memory store (example)"
    version = "1.0.0"
    capabilities = frozenset({Capability.READ, Capability.WRITE, Capability.SUBSCRIBE})
    address_syntax = "any non-empty string without spaces"
    config_schema = {
        "type": "object",
        "additionalProperties": False,
        "properties": {
            "initial": {"type": "object"},
            "token": {"type": "string", "x-secret": True},
            # test knobs: fail the first `fail_times` starts
            "fail": {"enum": ["transient", "permanent"]},
            "fail_times": {"type": "integer", "minimum": 0},
        },
    }

    starts = 0  # class-wide counter used by tests

    async def start(self) -> None:
        type(self).starts += 1
        if self.config.get("fail") == "permanent":
            raise PermanentError("configured to fail permanently")
        if self.config.get("fail") == "transient" and type(self).starts <= self.config.get("fail_times", 1):
            raise TransientError("configured to fail")
        self.store: dict[str, ValueRecord] = {
            k: ValueRecord(v).stamped() for k, v in (self.config.get("initial") or {}).items()
        }
        self.sinks: dict[int, tuple[str, Any]] = {}

    async def stop(self) -> None:
        self.sinks = {}

    def validate_address(self, address: str, role: str) -> None:
        if not address or " " in address:
            raise invalid_address(address, "must be non-empty without spaces")

    async def read(self, addresses: list[str]) -> list[ValueRecord]:
        return [self.store.get(a, ValueRecord(None, quality=Quality.BAD)) for a in addresses]

    async def write(self, address: str, value: ValueRecord, options: dict[str, Any]) -> None:
        self.store[address] = value
        for pattern, sink in list(self.sinks.values()):
            if pattern == address:
                sink(address, value)

    async def subscribe(self, address: str, options: dict[str, Any], sink):
        key = id(sink)
        self.sinks[key] = (address, sink)
        return CallbackSubscription(lambda: self.sinks.pop(key, None))

    def lose_connection(self) -> None:
        """Test helper: simulate a dropped connection."""
        self.ctx.connection_lost("connection dropped")
```

Register the class under the entry-point group `opcua_hub.connectors`
in your package and install it next to the hub:

```toml
[project.entry-points."opcua_hub.connectors"]
memory = "my_package.memory:MemoryConnector"
```

On start the hub lists it at `GET /api/v1/connector-kinds`. Third-party kinds
run inside the hub process: treat them as trusted code, and never block the
event loop (use `asyncio.to_thread` for blocking libraries).
