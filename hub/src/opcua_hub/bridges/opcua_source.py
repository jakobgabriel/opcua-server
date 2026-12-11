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
from typing import Any, ClassVar

from ..connectors.opcua import OpcUaConnector
from ..connectors.opcua_select import SelectedNode, select
from ..connectors.runtime import ACTIVE_STATES
from ..errors import HubError
from ..values import ValueRecord
from .base import Bridge, Item, invalid_bridge

MODEL_CHANGE_TYPES = {"i=2132", "i=2133"}  # BaseModelChangeEventType, GeneralModelChangeEventType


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
                                 per_node=src.get("max_nodes_per_browse", 1000), methods=self.select_methods)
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

    async def teardown(self) -> None:
        if self._debounce is not None:
            self._debounce.cancel()
        if self._model_sub is not None:
            with contextlib.suppress(Exception):
                await self.source_inst.unsubscribe(self._model_sub)
        self.hub.bridges.unwatch_local(self)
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
