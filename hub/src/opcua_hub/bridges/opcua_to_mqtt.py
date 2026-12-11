"""``opcua-to-mqtt``: an OPC UA address space as an MQTT topic tree (spec ``bridges/opcua-to-mqtt``).

Every selected Variable is published to ``name_template`` (default
``{prefix}/{path}``) on data change. With ``options.metadata`` the bridge keeps a
retained ``<topic>/$meta`` per item. ``<prefix>/$status`` is ``online`` while
the bridge runs and ``offline`` otherwise (an MQTT last-will on a session of its
own, so a killed hub is noticed too). Allow-listed items accept writes on
``<topic>/set`` and answer on ``<topic>/set/result``.
"""

from __future__ import annotations

import asyncio
import contextlib
import json
from typing import Any, ClassVar

import aiomqtt

from ..connectors.mqtt import MqttMessage, close_client, encode, open_client
from ..values import Quality, ValueRecord
from .base import Item, check_template
from .naming import expand
from .opcua_source import OpcUaSourceBridge

STATUS_RETRY_S = 2.0


def decode_set(payload: bytes) -> Any:
    """The value of a ``/set`` message: a JSON value, a ``{"value": ...}`` envelope or plain text."""
    text = payload.decode("utf-8", errors="replace")
    try:
        doc = json.loads(text)
    except ValueError:
        return text
    if isinstance(doc, dict) and "value" in doc:
        return doc["value"]
    return doc


class OpcUaToMqtt(OpcUaSourceBridge):
    type: ClassVar[str] = "opcua-to-mqtt"
    target_kinds: ClassVar[tuple[str, ...]] = ("mqtt",)
    sanitize: ClassVar[str] = "mqtt"
    PLACEHOLDERS: ClassVar[set[str]] = {"prefix", "path", "root", "rel", "name"}

    def __init__(self, *a: Any, **kw: Any):
        super().__init__(*a, **kw)
        self._status_client: aiomqtt.Client | None = None
        self._set_subs: dict[str, int] = {}
        self._metas: dict[str, bytes] = {}

    @classmethod
    def validate(cls, spec: dict[str, Any], hub: Any) -> None:
        super().validate(spec, hub)
        check_template((spec.get("target") or {}).get("name_template", "{prefix}/{path}"),
                       cls.PLACEHOLDERS, "/target/name_template")

    # -- config ---------------------------------------------------------------------------------------

    @property
    def prefix(self) -> str:
        return self.target.get("prefix", "opcua").rstrip("/")

    @property
    def status_topic(self) -> str:
        return f"{self.prefix}/$status"

    @property
    def out(self):
        return self.connector(self.target["connector"])

    def topic_for(self, node: Any) -> list[str]:
        path = node.path
        return expand(self.target.get("name_template", "{prefix}/{path}"), {
            "prefix": self.prefix, "path": "/".join(path), "root": node.root_name,
            "rel": node.rel, "name": path[-1],
        })

    async def publish(self, topic: str, payload: bytes, *, retain: bool, qos: int | None = None) -> None:
        await self.out.write(topic, ValueRecord(payload), {
            "format": "bytes", "retain": retain, "qos": self.target.get("qos", 1) if qos is None else qos})

    # -- $status session ------------------------------------------------------------------------------------

    async def _status_loop(self) -> None:
        cfg = self.out.config
        ident = f"{cfg.get('client_id') or 'opcua-hub-' + self.out.id}-{self.id}-status"[:128]
        will = aiomqtt.Will(self.status_topic, b"offline", 1, True)
        while True:
            try:
                client = await open_client(cfg, ident, v5=cfg.get("protocol_version", "5") == "5", will=will)
            except Exception:  # noqa: BLE001 - the broker is down: the data connector reports it
                await asyncio.sleep(STATUS_RETRY_S)
                continue
            self._status_client = client
            try:
                await client.publish(self.status_topic, b"online", qos=1, retain=True)
                async for _ in client.messages:  # only returns when the connection drops
                    pass
            except asyncio.CancelledError:
                raise
            except Exception:  # noqa: BLE001
                pass
            finally:
                self._status_client = None
                await close_client(client)
            await asyncio.sleep(STATUS_RETRY_S)

    async def setup(self) -> None:
        self.spawn(self._status_loop())
        await super().setup()

    async def teardown(self) -> None:
        for key in list(self._set_subs):
            await self._unwatch_set(key)
        client = self._status_client
        if client is not None:
            # a clean stop: say so ourselves (a clean disconnect does not fire the will)
            with contextlib.suppress(Exception):
                await asyncio.wait_for(client.publish(self.status_topic, b"offline", qos=1, retain=True), 2)
        await super().teardown()

    # -- items ------------------------------------------------------------------------------------------------

    async def add_item(self, key: str, node: Any) -> Item | None:
        mapped = self.mapper.assign(key, self.topic_for(node))
        item = Item(key, mapped.name, node.meta(), data=node)
        await self.watch(item)
        await self._publish_meta(item)
        if self.write_allowed(key):
            await self._watch_set(item)
        return item

    async def update_item(self, item: Item, node: Any) -> None:
        moved = node.address != item.data.address
        item.data, item.meta = node, node.meta()
        if moved:
            await self._unsubscribe(item.key)
            await self.watch(item)
        await self._publish_meta(item)

    async def restored_item(self, item: Item, node: Any) -> None:
        if item.last is not None:
            self.feed(item, item.last)

    async def mark_missing(self, item: Item) -> None:
        cur = item.last.value if item.last else None
        rec = ValueRecord(cur, Quality.BAD, status_detail="BadNodeIdUnknown").stamped()
        with contextlib.suppress(Exception):
            await self.publish(item.target, self._payload(rec), retain=self.target.get("retain", True))

    async def remove_item(self, item: Item) -> None:
        await super().remove_item(item)
        await self._unwatch_set(item.key)
        self._metas.pop(item.key, None)
        if self.target.get("retain", True):
            with contextlib.suppress(Exception):
                await self.publish(item.target, b"", retain=True)  # clears the retained value
        if self.options.get("metadata", True):
            with contextlib.suppress(Exception):
                await self.publish(f"{item.target}/$meta", b"", retain=True)

    async def connectors_changed(self, ok: bool) -> None:
        if ok:  # the broker may have lost retained metadata (no persistence): publish it again
            self._metas.clear()
            for item in self.items.values():
                await self._publish_meta(item)

    async def _publish_meta(self, item: Item) -> None:
        if not self.options.get("metadata", True):
            return
        payload = json.dumps(item.meta, sort_keys=True).encode()
        if self._metas.get(item.key) == payload:
            return
        await self.publish(f"{item.target}/$meta", payload, retain=True)
        self._metas[item.key] = payload

    # -- data -------------------------------------------------------------------------------------------------

    def _payload(self, rec: ValueRecord) -> bytes:
        return encode(rec, self.target.get("format", "json"))

    async def forward(self, item: Item, rec: ValueRecord) -> None:
        await self.publish(item.target, self._payload(rec), retain=self.target.get("retain", True))

    # -- write-back (/set) --------------------------------------------------------------------------------------

    async def _watch_set(self, item: Item) -> None:
        self._set_subs[item.key] = await self.out.subscribe(
            f"{item.target}/set", {"format": "message", "qos": self.target.get("qos", 1)},
            lambda _t, rec, i=item: self._on_set(i, rec))

    async def _unwatch_set(self, key: str) -> None:
        handle = self._set_subs.pop(key, None)
        if handle is not None:
            with contextlib.suppress(Exception):
                await self.out.unsubscribe(handle)

    def _on_set(self, item: Item, rec: Any) -> None:
        msg = getattr(rec, "value", None)
        if not isinstance(msg, MqttMessage) or msg.retain:
            return  # a retained /set is a stale command: never replay it
        self.spawn(self._do_set(item, decode_set(msg.payload)))

    async def _do_set(self, item: Item, value: Any) -> None:
        if self.items.get(item.key) is not item or not self.write_allowed(item.key):
            return
        status = await self.write_source(item, value)
        if status == "Good":
            self.writes_forwarded += 1
        else:
            self.writes_rejected += 1
            self.warn("write_failed", f"set on '{item.target}' failed: {status}", item.key)
        with contextlib.suppress(Exception):
            await self.publish(f"{item.target}/set/result",
                               json.dumps({"ok": status == "Good", "status": status}).encode(), retain=False)
