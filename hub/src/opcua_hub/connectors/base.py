"""The connector contract.

A connector kind is a subclass of :class:`Connector`. It declares its identity,
capabilities and a JSON Schema for its configuration, and implements the
operations its capabilities promise. Everything else (lifecycle state machine,
reconnection with backoff, re-subscribing after reconnect, statistics, secret
masking) is done by the runtime in :mod:`opcua_hub.connectors.runtime`, so
every kind behaves the same way.

Third-party kinds register under the entry-point group
``opcua_hub.connectors``::

    [project.entry-points."opcua_hub.connectors"]
    modbus = "my_package.modbus:ModbusConnector"
"""

from __future__ import annotations

import logging
from abc import ABC, abstractmethod
from collections.abc import Awaitable, Callable
from dataclasses import dataclass, field
from datetime import datetime
from typing import Any, ClassVar, Literal

from ..errors import HubError
from ..values import Capability, ValueRecord

AddressRole = Literal["source", "target"]

class DeliveryError(Exception):
    """Passed to a sink instead of a value when a message arrived but could not be decoded."""


#: Called by a connector for every value it receives on a subscription.
#: The first argument is the concrete address the value came from (for a
#: wildcard subscription this is the matching address, not the pattern).
#: A connector passes a :class:`DeliveryError` instead of a value when it got a
#: message it could not decode, so the route can count and report it.
Sink = Callable[[str, "ValueRecord | DeliveryError"], None]


class ConnectorError(Exception):
    """Base for errors raised by connector operations."""


class TransientError(ConnectorError):
    """The remote end is unreachable or misbehaving; retrying may succeed."""


class PermanentError(ConnectorError):
    """The configuration cannot work (bad scheme, untrusted certificate...); do not retry."""


def invalid_address(address: str, reason: str) -> HubError:
    return HubError("invalid_address", f"invalid address '{address}': {reason}", 422)


@dataclass
class CallResult:
    """Outputs of a method call, in declaration order."""

    outputs: list[Any]
    names: list[str] = field(default_factory=list)
    status: str = "Good"

    def to_json(self) -> dict[str, Any]:
        names = self.names or [f"out{i}" for i in range(len(self.outputs))]
        return {"outputs": dict(zip(names, self.outputs, strict=False)), "output_list": self.outputs,
                "status": self.status}


@dataclass
class BrowseItem:
    """One child returned by :meth:`Connector.browse`."""

    address: str
    name: str
    display_name: str | None = None
    node_class: str | None = None
    datatype: str | None = None
    has_children: bool = False
    extra: dict[str, Any] = field(default_factory=dict)

    def to_json(self) -> dict[str, Any]:
        out = {
            "address": self.address,
            "name": self.name,
            "display_name": self.display_name or self.name,
            "node_class": self.node_class,
            "datatype": self.datatype,
            "has_children": self.has_children,
        }
        out.update(self.extra)
        return out


class Subscription(ABC):
    """Handle returned by :meth:`Connector.subscribe`."""

    @abstractmethod
    async def close(self) -> None: ...


class CallbackSubscription(Subscription):
    """A subscription whose ``close`` runs a callback (handy for simple kinds)."""

    def __init__(self, on_close: Callable[[], Awaitable[None] | None]):
        self._on_close = on_close
        self._closed = False

    async def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        res = self._on_close()
        if res is not None:
            await res


@dataclass
class ConnectorContext:
    """What the runtime hands a connector instance."""

    connector_id: str
    logger: logging.Logger
    #: Call when an established connection is lost; the runtime moves the
    #: connector to ``reconnecting``, calls ``stop`` and starts it again with backoff.
    connection_lost: Callable[[BaseException | str], None]
    #: Call to flag a partial failure (``degraded``) or clear it (``None``).
    set_degraded: Callable[[str | None], None]
    #: Small JSON-compatible state that survives hub restarts (kept in the hub state file).
    store: dict[str, Any] = field(default_factory=dict)
    #: Call after changing ``store`` so the hub saves it.
    store_changed: Callable[[], None] = lambda: None


class Connector(ABC):
    """Base class for connector kinds. Instances are created by the runtime."""

    #: Lowercase identifier used in ``"kind"`` (e.g. ``"mqtt"``).
    kind: ClassVar[str]
    title: ClassVar[str]
    version: ClassVar[str] = "1.0.0"
    #: Capabilities every instance of the kind has.
    capabilities: ClassVar[frozenset[Capability]] = frozenset()
    #: JSON Schema for the instance ``config`` object. Mark secret string
    #: fields with ``"x-secret": true`` so the runtime masks them.
    config_schema: ClassVar[dict[str, Any]] = {"type": "object"}
    #: Human-readable address syntax, shown by ``GET /connector-kinds``.
    address_syntax: ClassVar[str] = ""
    #: Config key holding the size of the queue for writes made while the
    #: connector is ``reconnecting`` (``None``: such writes fail with 503).
    #: Beyond the limit the oldest queued value is dropped and counted.
    offline_queue_key: ClassVar[str | None] = None
    offline_queue_default: ClassVar[int] = 10000

    def __init__(self, connector_id: str, config: dict[str, Any], ctx: ConnectorContext):
        self.id = connector_id
        self.config = config
        self.ctx = ctx
        self.log = ctx.logger

    # -- instance-level hooks ------------------------------------------------

    @classmethod
    def instance_capabilities(cls, config: dict[str, Any]) -> frozenset[Capability]:
        """Capabilities of an instance with this config (defaults to the kind's)."""
        return cls.capabilities

    @classmethod
    def check_config(cls, config: dict[str, Any]) -> list[dict[str, str]]:
        """Extra validation JSON Schema cannot express. Return ``{pointer, message}`` items."""
        return []

    # -- lifecycle -------------------------------------------------------------

    @abstractmethod
    async def start(self) -> None:
        """Connect. Raise :class:`PermanentError` or :class:`TransientError` on failure."""

    @abstractmethod
    async def stop(self) -> None:
        """Release every network resource. Must not raise."""

    # -- addressing ------------------------------------------------------------

    @abstractmethod
    def validate_address(self, address: str, role: AddressRole) -> None:
        """Raise :func:`invalid_address` if ``address`` is malformed for ``role``."""

    def matches(self, pattern: str, address: str) -> bool:
        """Whether a delivered ``address`` belongs to a subscription on ``pattern``."""
        return pattern == address

    def wildcard_parts(self, pattern: str, address: str) -> list[str] | None:
        """For a wildcard ``pattern``, the address parts the wildcards matched; else ``None``."""
        return None

    def has_wildcards(self, address: str) -> bool:
        return False

    # -- data operations (implement those your capabilities declare) ----------

    async def read(self, addresses: list[str]) -> list[ValueRecord]:
        raise NotImplementedError

    async def write(self, address: str, value: ValueRecord, options: dict[str, Any]) -> None:
        raise NotImplementedError

    async def subscribe(self, address: str, options: dict[str, Any], sink: Sink) -> Subscription:
        raise NotImplementedError

    async def browse(self, node: str | None) -> list[BrowseItem]:
        raise NotImplementedError

    async def handle_inbound(self, path: str, body: Any, headers: dict[str, str]) -> None:
        raise NotImplementedError

    async def call(self, method: str, obj: str | None, args: list[Any] | dict[str, Any],
                   options: dict[str, Any]) -> CallResult:
        """Invoke a method (capability ``call``)."""
        raise NotImplementedError

    async def history(self, address: str, start: datetime | None, end: datetime | None,
                      limit: int) -> list[ValueRecord]:
        """Raw historical values in timestamp order (capability ``history``)."""
        raise NotImplementedError

    async def describe(self, address: str) -> dict[str, Any]:
        """Attributes of one node (needs capability ``browse``)."""
        raise NotImplementedError
