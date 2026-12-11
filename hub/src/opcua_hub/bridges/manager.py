"""Bridge resources: validation, lifecycle and the tag hooks they need."""

from __future__ import annotations

import copy
import logging
from typing import TYPE_CHECKING, Any

from ..config import load_main_schema
from ..errors import HubError, already_exists, not_found
from ..schema_util import validate
from ..tags import Tag, paginate
from ..values import ValueRecord
from .base import Bridge, invalid_bridge

if TYPE_CHECKING:
    from ..hub import Hub

log = logging.getLogger(__name__)


def bridge_types() -> dict[str, type[Bridge]]:
    from .mqtt_to_opcua import MqttToOpcUa
    from .opcua_to_mqtt import OpcUaToMqtt
    from .opcua_to_sparkplug import OpcUaToSparkplug
    from .sparkplug_to_opcua import SparkplugToOpcUa
    return {cls.type: cls for cls in (OpcUaToMqtt, MqttToOpcUa, SparkplugToOpcUa, OpcUaToSparkplug)}


_SCHEMA: dict[str, Any] | None = None


def bridge_schema() -> dict[str, Any]:
    """``$defs/bridge`` of the main config schema, as a standalone schema."""
    global _SCHEMA
    if _SCHEMA is None:
        main = load_main_schema()
        _SCHEMA = {"$schema": main.get("$schema"), "$defs": main["$defs"], "$ref": "#/$defs/bridge"}
    return _SCHEMA


class BridgeManager:
    def __init__(self, hub: Hub):
        self.hub = hub
        self.types = bridge_types()
        self._bridges: dict[str, Bridge] = {}
        self._local_watchers: set[Any] = set()
        #: Per-bridge persistent state (remembered names), saved in the hub state file.
        self.stores: dict[str, dict[str, Any]] = {}
        self.store_changed: Any = lambda: None
        hub.tags.on_value(self._on_tag_value)
        hub.tags.add_listener(self)

    # -- queries -------------------------------------------------------------------------------

    def __contains__(self, bid: str) -> bool:
        return bid in self._bridges

    def get(self, bid: str) -> Bridge:
        try:
            return self._bridges[bid]
        except KeyError:
            raise not_found(f"bridge '{bid}'") from None

    def all(self) -> list[Bridge]:
        return [self._bridges[k] for k in sorted(self._bridges)]

    def using_connector(self, cid: str) -> list[Bridge]:
        return [b for b in self.all() if cid in b.connector_ids()]

    def items(self, bid: str, limit: int, cursor: str | None, prefix: str | None) -> dict[str, Any]:
        b = self.get(bid)
        keys, nxt = paginate(sorted(b.items), limit, cursor, prefix)
        return {"items": [b.items[k].to_json() for k in keys], "next_cursor": nxt}

    # -- validation ------------------------------------------------------------------------------

    def validate(self, spec: dict[str, Any]) -> type[Bridge]:
        if not isinstance(spec, dict):
            raise invalid_bridge("a bridge is an object")
        errors = validate(spec, bridge_schema())
        if errors:
            raise HubError("invalid_bridge", "bridge does not match the schema", 422, errors)
        cls = self.types[spec["type"]]
        cls.validate(spec, self.hub)
        return cls

    # -- lifecycle ---------------------------------------------------------------------------------

    async def create(self, spec: dict[str, Any], origin: str = "api") -> Bridge:
        spec = copy.deepcopy(spec)
        if spec.get("id") in self._bridges:
            raise already_exists(f"bridge '{spec['id']}'")
        cls = self.validate(spec)
        bridge = cls(self.hub, spec, origin)
        self._bridges[bridge.id] = bridge
        if bridge.enabled:
            bridge.start()
        return bridge

    async def replace(self, bid: str, spec: dict[str, Any]) -> Bridge:
        old = self.get(bid)
        spec = {**copy.deepcopy(spec), "id": bid}
        if spec.get("type") != old.type:
            raise invalid_bridge("the type of a bridge cannot change", "/type")
        self.validate(spec)
        # the new definition may select and name items differently: start from scratch
        await old.destroy()
        del self._bridges[bid]
        self.stores.pop(bid, None)
        return await self.create(spec, origin=old.origin)

    async def delete(self, bid: str) -> None:
        b = self.get(bid)
        await b.destroy()
        del self._bridges[bid]
        if self.stores.pop(bid, None):
            self.store_changed()

    async def stop_all(self) -> None:
        for b in self._bridges.values():
            await b.stop()

    async def resync(self, bid: str) -> Bridge:
        b = self.get(bid)
        if not b.enabled:
            raise HubError("bridge_disabled", f"bridge '{bid}' is disabled", 409)
        b.request_resync()
        return b

    # -- tag hooks -----------------------------------------------------------------------------------

    def owner_of(self, tag: Tag) -> Bridge | None:
        if not tag.origin.startswith("bridge:"):
            return None
        return self._bridges.get(tag.origin[len("bridge:"):])

    def watch_local(self, bridge: Any) -> None:
        """Resync ``bridge`` (a bridge reading the hub's own server) when tags come and go."""
        self._local_watchers.add(bridge)

    def unwatch_local(self, bridge: Any) -> None:
        self._local_watchers.discard(bridge)

    def _local_changed(self, tag: Tag) -> None:
        for b in list(self._local_watchers):
            if tag.origin != b.origin_tag:
                b.resync_soon()

    async def tag_created(self, tag: Tag) -> None:
        self._local_changed(tag)

    async def tag_deleted(self, tag: Tag) -> None:
        self._local_changed(tag)

    def tag_value(self, tag: Tag, record: ValueRecord) -> None:
        pass

    def _on_tag_value(self, tag: Tag, rec: ValueRecord) -> None:
        b = self.owner_of(tag)
        if b is not None and b.enabled:
            b.tag_written(tag, rec)
