"""The OPC UA selector shared by ``opcua-to-mqtt`` and ``opcua-to-sparkplug`` (design D2).

Items are the Variables below the configured roots. The key of an item (its
"source name", used by ``write_back.allow``) is its browse path including the
root's BrowseName, e.g. ``Demo/Sine``.

Change detection: the bridge subscribes to ``GeneralModelChangeEventType`` on the
Server object; servers that emit it trigger a rescan right away. The hub also
rescans when tags are created or deleted on its own server (the ``local``
connector), and every ``rescan_interval_s`` in any case.
"""

from __future__ import annotations

import asyncio
import contextlib
from collections import deque
from collections.abc import Awaitable, Callable
from typing import Any, ClassVar

from ..connectors.opcua import OpcUaConnector
from ..connectors.opcua_select import SelectedNode, select
from ..connectors.runtime import ACTIVE_STATES
from ..errors import HubError
from ..values import ValueRecord
from .base import Bridge, Item, invalid_bridge
from .naming import glob_match

MODEL_CHANGE_TYPES = {"i=2132", "i=2133"}  # BaseModelChangeEventType, GeneralModelChangeEventType
EVENT_RETRY_S = 1.0


def status_of(exc: BaseException) -> str:
    """The OPC UA StatusCode name for a failed bridged call."""
    if isinstance(exc, TimeoutError):
        return "BadTimeout"
    if isinstance(exc, HubError):
        if exc.extra.get("status"):
            return exc.extra["status"]
        return {"invalid_arguments": "BadArgumentsMissing", "type_mismatch": "BadTypeMismatch",
                "method_timeout": "BadTimeout", "forbidden": "BadUserAccessDenied",
                "not_found": "BadMethodInvalid", "connector_unavailable": "BadServerNotConnected"}.get(
                    exc.code, _status_in(exc.message) or "BadInternalError")
    return "BadInternalError"


def _status_in(message: str) -> str | None:
    for word in message.replace(":", " ").split():
        if word.startswith(("Bad", "Uncertain")):
            return word
    return None


class EventQueue:
    """Events on their way to the target: at most ``max_queue`` wait while it is unreachable.

    The oldest events are dropped first and counted in the bridge's ``events_dropped``.
    """

    def __init__(self, bridge: Bridge, send: Callable[[Any], Awaitable[None]], max_queue: int):
        self.bridge, self.send = bridge, send
        self.queue: deque[Any] = deque()
        self.max_queue = max_queue
        self.wake = asyncio.Event()

    def put(self, event: Any) -> None:
        if self.max_queue == 0:
            self.bridge.events_dropped += 1
            return
        if len(self.queue) >= self.max_queue:
            self.queue.popleft()
            self.bridge.events_dropped += 1
        self.queue.append(event)
        self.wake.set()

    async def run(self) -> None:
        while True:
            await self.wake.wait()
            self.wake.clear()
            while self.queue:
                try:
                    await self.send(self.queue[0])
                except asyncio.CancelledError:
                    raise
                except Exception:  # noqa: BLE001 - the target is down: keep the event and retry
                    await asyncio.sleep(EVENT_RETRY_S)
                    continue
                self.queue.popleft()


class OpcUaSourceBridge(Bridge):
    source_kinds: ClassVar[tuple[str, ...]] = ("opcua",)
    scans: ClassVar[bool] = True
    #: Also select Method nodes (for method bridging).
    select_methods: ClassVar[bool] = False

    def __init__(self, *a: Any, **kw: Any):
        super().__init__(*a, **kw)
        self._subs: dict[str, int] = {}
        self._model_sub: int | None = None
        self._debounce: asyncio.TimerHandle | None = None
        self.methods: dict[str, SelectedNode] = {}
        self._in_flight: dict[str, int] = {}
        self._signatures: dict[str, dict[str, Any]] = {}
        self.events: EventQueue | None = None
        self._event_subs: list[int] = []

    @classmethod
    def validate(cls, spec: dict[str, Any], hub: Any) -> None:
        super().validate(spec, hub)
        inst = hub.connectors.get(spec["source"]["connector"])
        for i, root in enumerate(spec["source"]["roots"]):
            try:
                inst.validate_address(root, "source")
            except HubError as exc:
                raise invalid_bridge(exc.message, f"/source/roots/{i}") from None

    @property
    def source_inst(self):
        return self.connector(self.source["connector"])

    def _live(self) -> OpcUaConnector:
        inst = self.source_inst
        if inst.connector is None or inst.state not in ACTIVE_STATES:
            raise HubError("connector_unavailable", f"connector '{inst.id}' is {inst.state.value}", 503)
        return inst.connector  # type: ignore[return-value]

    # -- discovery ---------------------------------------------------------------------------------

    async def scan(self) -> dict[str, Any] | None:
        src = self.source
        try:
            nodes = await select(self._live(), src["roots"], max_depth=src.get("max_depth", 10),
                                 include=src.get("include"), exclude=src.get("exclude"),
                                 per_node=src.get("max_nodes_per_browse", 1000),
                                 methods=self.select_methods or bool(self.method_options.get("allow")))
        except HubError as exc:
            if exc.code == "connector_unavailable":
                return {k: i.data for k, i in self.items.items()}  # keep what we have
            raise
        found: dict[str, Any] = {}
        methods: dict[str, SelectedNode] = {}
        for n in nodes:
            key = "/".join(n.path)
            if n.node_class == "Method":
                methods.setdefault(key, n)
            else:
                found.setdefault(key, n)
        self.methods = methods
        await self.methods_changed()
        return found

    async def methods_changed(self) -> None:
        pass

    # -- methods (bridges/methods) -------------------------------------------------------------------------

    @property
    def method_options(self) -> dict[str, Any]:
        return self.options.get("methods") or {}

    def method_allowed(self, key: str) -> bool:
        return glob_match(self.method_options.get("allow"), key)

    def exposed_methods(self) -> dict[str, SelectedNode]:
        return {k: n for k, n in sorted(self.methods.items()) if self.method_allowed(k)}

    async def signature(self, key: str) -> dict[str, Any]:
        """``{"inputs": [...], "outputs": [...], "description"}`` of a method (cached)."""
        if key not in self._signatures:
            d = await self.source_inst.describe(self.methods[key].address)
            self._signatures[key] = {"method": key, "inputs": d.get("input_arguments") or [],
                                     "outputs": d.get("output_arguments") or [],
                                     "description": d.get("description")}
        return self._signatures[key]

    async def call_method(self, key: str, args: Any) -> dict[str, Any]:
        """Call an exposed method; never raises: the result carries the StatusCode name."""
        node = self.methods.get(key)
        if node is None or not self.method_allowed(key):
            return {"status": "BadNotSupported", "outputs": {}, "output_list": []}
        limit = self.method_options.get("max_concurrent", 4)
        if self._in_flight.get(key, 0) >= limit:
            return {"status": "BadTooManyOperations", "outputs": {}, "output_list": []}
        if args is None:
            args = []
        if not isinstance(args, (list, dict)):
            return {"status": "BadArgumentsMissing", "outputs": {}, "output_list": []}
        timeout = self.method_options.get("timeout_ms", 10000)
        self._in_flight[key] = self._in_flight.get(key, 0) + 1
        try:
            res = await asyncio.wait_for(
                self.source_inst.call(node.address, node.parent, args, {"timeout_ms": timeout}), timeout / 1000 + 1)
        except Exception as exc:  # noqa: BLE001
            return {"status": status_of(exc), "outputs": {}, "output_list": [],
                    "error": exc.message if isinstance(exc, HubError) else str(exc) or type(exc).__name__}
        finally:
            self._in_flight[key] -= 1
        return res.to_json()

    # -- events (bridges/events) ------------------------------------------------------------------------------

    @property
    def event_options(self) -> dict[str, Any]:
        return self.options.get("events") or {}

    async def notifier_name(self, notifier: str) -> str:
        try:
            return (await self.source_inst.describe(notifier)).get("browse_name") or notifier
        except Exception:  # noqa: BLE001
            return notifier.replace("/", "_").replace(";", "_").replace("=", "_")

    async def _setup_events(self) -> None:
        ev = self.event_options
        if not ev.get("notifiers"):
            return
        self.events = EventQueue(self, self.send_event, ev.get("max_queue", 1000))
        self.spawn(self.events.run())
        opts: dict[str, Any] = {"min_severity": ev.get("min_severity", 0)}
        if ev.get("fields"):
            opts["fields"] = ev["fields"]
        for notifier in ev["notifiers"]:
            name = await self.notifier_name(notifier)
            await self.events_added(name)
            self._event_subs.append(await self.source_inst.subscribe(
                f"events:{notifier}", opts, lambda _a, rec, n=name: self._on_event(n, rec)))

    def _on_event(self, name: str, rec: Any) -> None:
        if isinstance(rec, ValueRecord) and self.events is not None:
            self.events.put((name, rec))

    async def events_added(self, name: str) -> None:
        """A notifier is about to be subscribed (hook: e.g. define its Sparkplug metric)."""

    async def send_event(self, event: tuple[str, ValueRecord]) -> None:
        raise NotImplementedError

    def resync_soon(self, delay: float = 0.5) -> None:
        if self._debounce is not None:
            self._debounce.cancel()
        self._debounce = asyncio.get_running_loop().call_later(delay, self.request_resync)

    async def setup(self) -> None:
        await super().setup()
        try:
            self._model_sub = await self.source_inst.subscribe(
                "events:i=2253", {"fields": ["EventType"]}, self._on_server_event)
        except Exception:  # noqa: BLE001 - servers without events: periodic rescans only
            self._model_sub = None
        if self.source["connector"] == "local":
            self.hub.bridges.watch_local(self)
        await self._setup_events()

    async def teardown(self) -> None:
        if self._debounce is not None:
            self._debounce.cancel()
        if self._model_sub is not None:
            with contextlib.suppress(Exception):
                await self.source_inst.unsubscribe(self._model_sub)
        self.hub.bridges.unwatch_local(self)
        for h in self._event_subs:
            with contextlib.suppress(Exception):
                await self.source_inst.unsubscribe(h)
        self._event_subs.clear()
        for key in list(self._subs):
            await self._unsubscribe(key)
        await super().teardown()

    def _on_server_event(self, _addr: str, rec: Any) -> None:
        doc = getattr(rec, "value", None)
        if isinstance(doc, dict) and str(doc.get("EventType")) in MODEL_CHANGE_TYPES:
            self.resync_soon()

    # -- monitored items -----------------------------------------------------------------------------

    def node_of(self, item: Item) -> SelectedNode:
        return item.data

    async def watch(self, item: Item) -> None:
        node = self.node_of(item)
        opts: dict[str, Any] = {"sampling_interval_ms": self.options.get("sampling_interval_ms", 0)}
        if self.options.get("deadband"):
            opts["deadband"] = self.options["deadband"]
        self._subs[item.key] = await self.source_inst.subscribe(
            node.address, opts, lambda _a, rec, i=item: self._on_value(i, rec))

    def _on_value(self, item: Item, rec: ValueRecord | Exception) -> None:
        if isinstance(rec, ValueRecord):
            self.feed(item, rec)

    async def _unsubscribe(self, key: str) -> None:
        handle = self._subs.pop(key, None)
        if handle is not None:
            with contextlib.suppress(Exception):
                await self.source_inst.unsubscribe(handle)

    async def remove_item(self, item: Item) -> None:
        await self._unsubscribe(item.key)

    async def write_source(self, item: Item, value: Any) -> str:
        """Write ``value`` to the item's node; returns the StatusCode name (``Good`` on success)."""
        node = self.node_of(item)
        try:
            await self.source_inst.write(node.address, ValueRecord(value).stamped())
        except HubError as exc:
            return exc.extra.get("status") or ("BadTypeMismatch" if exc.code == "type_mismatch"
                                               else "BadCommunicationError")
        return "Good"
