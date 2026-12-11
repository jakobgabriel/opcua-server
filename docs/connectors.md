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

The hub refuses operations and routes a kind cannot serve
(`capability_not_supported`).

## Writing a connector kind

A kind is a subclass of `opcua_ramp_hub.connectors.base.Connector`. The
runtime owns the lifecycle, reconnection, statistics and secret masking, so a
kind only connects, disconnects, validates addresses and moves data.

The example below is a complete kind: an in-memory store. The hub's tests load
this exact code block from this file.

<!-- example: memory-connector -->
```python
from typing import Any

from opcua_ramp_hub.connectors.base import (
    CallbackSubscription,
    Connector,
    PermanentError,
    TransientError,
    invalid_address,
)
from opcua_ramp_hub.values import Capability, Quality, ValueRecord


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

Register the class under the entry-point group `opcua_ramp_hub.connectors`
in your package and install it next to the hub:

```toml
[project.entry-points."opcua_ramp_hub.connectors"]
memory = "my_package.memory:MemoryConnector"
```

On start the hub lists it at `GET /api/v1/connector-kinds`. Third-party kinds
run inside the hub process: treat them as trusted code, and never block the
event loop (use `asyncio.to_thread` for blocking libraries).
