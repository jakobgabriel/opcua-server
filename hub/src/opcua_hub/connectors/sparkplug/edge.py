"""Sparkplug B edge node session (spec ``connectors/sparkplug``).

The edge node publishes NBIRTH (with ``bdSeq`` and ``Node Control/Rebirth``)
and a DBIRTH per device before any DATA. ``bdSeq`` and metric aliases are kept
in the connector's persistent store, so they survive hub restarts. Devices and
node metrics are declared by their owners (bridges, or writes through the
generic connector API); a change of a device's metric set republishes its
DBIRTH, a change of node metrics a full rebirth.
"""

from __future__ import annotations

import asyncio
import contextlib
import json
import logging
from collections.abc import Awaitable, Callable
from dataclasses import dataclass, field
from typing import Any

import aiomqtt

from ...values import Quality, ValueRecord
from ..base import TransientError
from ..mqtt import close_client, open_client
from . import codec
from .codec import OutMetric

log = logging.getLogger(__name__)


@dataclass
class EdgeMetric:
    name: str
    datatype: str  # Sparkplug datatype name
    record: ValueRecord | None = None
    properties: dict[str, Any] = field(default_factory=dict)
    writable: bool = False
    alias: int | None = None
    last_quality: Quality = Quality.GOOD

    def out(self, *, birth: bool) -> OutMetric:
        rec = self.record
        props = dict(self.properties) if birth else {}
        q = rec.quality if rec is not None else Quality.GOOD
        if q != Quality.GOOD:
            props["Quality"] = codec.QUALITY_CODES[q]
        elif self.last_quality != Quality.GOOD and not birth:
            props["Quality"] = codec.QUALITY_CODES[Quality.GOOD]
        self.last_quality = q
        if birth and not self.writable and "readOnly" not in props:
            props["readOnly"] = True
        return OutMetric(
            name=self.name if birth else None,
            datatype=self.datatype,
            value=rec.value if rec is not None else None,
            alias=self.alias,
            timestamp=(rec.source_ts or rec.server_ts) if rec is not None else None,
            properties=props or None,
            with_type=birth,
        )


#: ``handler(device, metric, value)``: a command (NCMD/DCMD) for one metric.
CommandHandler = Callable[[str | None, EdgeMetric, Any], Awaitable[None] | None]


class EdgeSession:
    def __init__(self, connector_id: str, config: dict[str, Any], *,
                 store: dict[str, Any], store_changed: Callable[[], None],
                 on_lost: Callable[[BaseException | str], None],
                 set_degraded: Callable[[str | None], None],
                 logger: logging.Logger | None = None):
        self.id = connector_id
        self.config = config
        self.group: str = config["group_id"]
        self.node: str = config["edge_node_id"]
        self.primary: str | None = config.get("primary_host_id")
        self.store = store
        self._store_changed = store_changed
        self._on_lost = on_lost
        self._set_degraded = set_degraded
        self.log = logger or log
        self.client: aiomqtt.Client | None = None
        self.bd_seq = 0
        self.seq = 0
        self.born = False
        self.node_metrics: dict[str, EdgeMetric] = {}
        self._node_owners: dict[str, list[str]] = {}
        self.devices: dict[str, dict[str, EdgeMetric]] = {}
        self.device_alive: dict[str, bool] = {}
        self.handlers: list[CommandHandler] = []
        #: Called after every NBIRTH (so owners can refresh values if they want).
        self.birth_listeners: list[Callable[[], None]] = []
        self._lock = asyncio.Lock()
        self._reader: asyncio.Task[None] | None = None
        self._loop_task: asyncio.Task[None] | None = None
        self._tasks: set[asyncio.Task[Any]] = set()
        self._lost: asyncio.Event = asyncio.Event()
        self._lost_reason: str = ""
        self._primary_online = asyncio.Event()
        self._primary_offline = asyncio.Event()
        self._primary_ts: int = 0
        self.births = 0

    # -- aliases ----------------------------------------------------------------------

    def _alias(self, device: str | None, name: str) -> int:
        aliases: dict[str, int] = self.store.setdefault("aliases", {})
        key = f"{device or ''}:{name}"
        if key not in aliases:
            nxt = int(self.store.get("next_alias", 1))
            aliases[key] = nxt
            self.store["next_alias"] = nxt + 1
            self._store_changed()
        return aliases[key]

    # -- lifecycle --------------------------------------------------------------------

    async def start(self) -> None:
        await self._connect()
        self._loop_task = asyncio.create_task(self._run(), name=f"sparkplug-edge:{self.id}")

    def _ndeath(self) -> bytes:
        return codec.encode_payload([OutMetric(codec.BDSEQ_METRIC, "Int64", self.bd_seq)])

    async def _connect(self) -> None:
        self.bd_seq = (int(self.store.get("bdSeq", -1)) + 1) % 256
        self.store["bdSeq"] = self.bd_seq
        self._store_changed()
        will = aiomqtt.Will(codec.topic("NDEATH", self.group, self.node), self._ndeath(), qos=1, retain=False)
        self._lost = asyncio.Event()
        self._primary_online.clear()
        self._primary_offline.clear()
        self.client = await open_client(
            self.config, self.config.get("client_id") or f"opcua-hub-{self.id}-edge",
            v5=self.config.get("protocol_version", "3.1.1") == "5", will=will, clean=True)
        try:
            await self.client.subscribe(codec.topic("NCMD", self.group, self.node), qos=1)
            await self.client.subscribe(codec.topic("DCMD", self.group, self.node, "+"), qos=1)
            if self.primary:
                await self.client.subscribe(codec.state_topic(self.primary), qos=1)
        except aiomqtt.MqttError as exc:
            await close_client(self.client)
            self.client = None
            raise TransientError(f"edge session setup failed: {exc}") from exc
        self._reader = asyncio.create_task(self._read_loop(self.client), name=f"sparkplug-edge-read:{self.id}")

    async def _disconnect(self, *, announce: bool) -> None:
        self.born = False
        client, self.client = self.client, None
        if self._reader:
            self._reader.cancel()
            with contextlib.suppress(BaseException):
                await self._reader
            self._reader = None
        if client is not None and announce:
            # a clean disconnect does not fire the will
            with contextlib.suppress(Exception):
                await asyncio.wait_for(client.publish(codec.topic("NDEATH", self.group, self.node),
                                                      self._ndeath(), qos=1), 2)
        await close_client(client)

    async def stop(self) -> None:
        if self._loop_task:
            self._loop_task.cancel()
            with contextlib.suppress(BaseException):
                await self._loop_task
        for t in list(self._tasks):
            t.cancel()
        await self._disconnect(announce=True)

    async def _run(self) -> None:
        try:
            while True:
                if self.primary:
                    if not self._primary_online.is_set():
                        self._set_degraded(f"waiting for primary host '{self.primary}'")
                    await self._wait_either(self._primary_online)
                    if self._lost.is_set():
                        break
                    self._set_degraded(None)
                await self.birth_all()
                await self._wait_either(self._primary_offline)
                if self._lost.is_set():
                    break
                self.log.info("sparkplug edge: primary host %s went offline; NDEATH and reconnect", self.primary)
                await self._disconnect(announce=True)
                await self._connect()
        except asyncio.CancelledError:
            raise
        except Exception as exc:  # noqa: BLE001
            self._on_lost(exc)
            return
        self._on_lost(self._lost_reason or "edge session lost")

    async def _wait_either(self, ev: asyncio.Event) -> None:
        waits = [asyncio.ensure_future(ev.wait()), asyncio.ensure_future(self._lost.wait())]
        try:
            await asyncio.wait(waits, return_when=asyncio.FIRST_COMPLETED)
        finally:
            for w in waits:
                w.cancel()

    async def _read_loop(self, client: aiomqtt.Client) -> None:
        try:
            async for msg in client.messages:
                payload = msg.payload if isinstance(msg.payload, (bytes, bytearray)) else b""
                try:
                    self._dispatch(str(msg.topic), bytes(payload))
                except Exception:  # noqa: BLE001
                    self.log.exception("sparkplug edge: cannot handle message on %s", msg.topic)
        except aiomqtt.MqttError as exc:
            self._lost_reason = f"broker connection lost: {exc}"
            self._lost.set()
        except asyncio.CancelledError:
            raise

    def _spawn(self, coro: Any) -> None:
        t = asyncio.ensure_future(coro)
        self._tasks.add(t)
        t.add_done_callback(self._tasks.discard)

    # -- incoming ------------------------------------------------------------------------

    def _dispatch(self, topic_str: str, payload: bytes) -> None:
        t = codec.parse_topic(topic_str)
        if t is None:
            return
        if t.message_type == "STATE":
            self._on_primary_state(payload)
        elif t.message_type in ("NCMD", "DCMD") and t.group == self.group and t.node == self.node:
            self._on_command(t.device, payload)

    def _on_primary_state(self, payload: bytes) -> None:
        try:
            doc = json.loads(payload)
        except ValueError:
            return
        ts = int(doc.get("timestamp") or 0)
        if ts < self._primary_ts:
            return  # older than what we have seen
        self._primary_ts = ts
        if doc.get("online"):
            self._primary_offline.clear()
            self._primary_online.set()
        else:
            self._primary_online.clear()
            if self.born:
                self._primary_offline.set()

    def _on_command(self, device: str | None, payload: bytes) -> None:
        scope = self.node_metrics if device is None else self.devices.get(device)
        if scope is None:
            return
        by_alias = {m.alias: m for m in scope.values() if m.alias is not None}
        types = {a: m.datatype for a, m in by_alias.items()}
        names = {n: m.datatype for n, m in scope.items()}
        if device is None:
            names[codec.REBIRTH_METRIC] = "Boolean"
        p = codec.decode_payload(payload, types, names)
        for mv in p.metrics:
            if device is None and mv.name == codec.REBIRTH_METRIC:
                if mv.value:
                    self.log.info("sparkplug edge: rebirth requested")
                    self._spawn(self.birth_all())
                continue
            em = scope.get(mv.name) if mv.name else by_alias.get(mv.alias)
            if em is None:
                self.log.warning("sparkplug edge: command for unknown metric %s/%s", device, mv.name or mv.alias)
                continue
            for h in self.handlers:
                res = h(device, em, mv.value)
                if res is not None:
                    self._spawn(res)

    # -- publishing ------------------------------------------------------------------------

    async def _publish(self, mt: str, device: str | None, metrics: list[OutMetric], *, seq: int) -> None:
        if self.client is None:
            raise TransientError("not connected")
        try:
            await self.client.publish(codec.topic(mt, self.group, self.node, device),
                                      codec.encode_payload(metrics, seq=seq), qos=0)
        except aiomqtt.MqttError as exc:
            raise TransientError(f"cannot publish {mt}: {exc}") from exc

    def _next_seq(self) -> int:
        self.seq = (self.seq + 1) % 256
        return self.seq

    async def birth_all(self) -> None:
        """NBIRTH with seq 0, then a DBIRTH for every live device."""
        async with self._lock:
            if self.client is None:
                return
            if self.primary and not self._primary_online.is_set():
                return
            metrics = [OutMetric(codec.BDSEQ_METRIC, "Int64", self.bd_seq),
                       OutMetric(codec.REBIRTH_METRIC, "Boolean", False)]
            metrics += [m.out(birth=True) for m in self.node_metrics.values()]
            self.seq = 0
            await self._publish("NBIRTH", None, metrics, seq=0)
            self.born = True
            self.births += 1
            for dev in sorted(self.devices):
                if self.device_alive.get(dev, True):
                    await self._dbirth(dev)
        for cb in self.birth_listeners:
            cb()

    async def _dbirth(self, device: str) -> None:
        metrics = [m.out(birth=True) for m in self.devices[device].values()]
        await self._publish("DBIRTH", device, metrics, seq=self._next_seq())

    async def _ddeath(self, device: str) -> None:
        await self._publish("DDEATH", device, [], seq=self._next_seq())

    def _build(self, device: str | None, metrics: list[EdgeMetric]) -> dict[str, EdgeMetric]:
        out = {}
        for m in metrics:
            m.alias = self._alias(device, m.name)
            out[m.name] = m
        return out

    async def define_device(self, device: str, metrics: list[EdgeMetric]) -> None:
        """Set the full metric set of ``device``; republishes its DBIRTH (DDEATH first if metrics went away)."""
        async with self._lock:
            old = self.devices.get(device)
            self.devices[device] = self._build(device, metrics)
            alive = self.device_alive.setdefault(device, True)
            if not (self.born and alive):
                return
            if old is not None and set(old) - set(self.devices[device]):
                await self._ddeath(device)
            await self._dbirth(device)

    async def remove_device(self, device: str) -> None:
        async with self._lock:
            if self.devices.pop(device, None) is not None and self.born and self.device_alive.get(device, True):
                await self._ddeath(device)
            self.device_alive.pop(device, None)

    async def set_device_alive(self, device: str, alive: bool) -> None:
        """DDEATH / DBIRTH a device without changing its metrics (e.g. its source was lost)."""
        async with self._lock:
            was = self.device_alive.get(device, True)
            self.device_alive[device] = alive
            if was == alive or not self.born or device not in self.devices:
                return
            if alive:
                await self._dbirth(device)
            else:
                await self._ddeath(device)

    async def set_node_metrics(self, owner: str, metrics: list[EdgeMetric]) -> None:
        """Replace the node-level metrics contributed by ``owner``; a change means a full rebirth."""
        names = [m.name for m in metrics]
        for n in self._node_owners.get(owner, []):
            if n not in names:
                self.node_metrics.pop(n, None)
        self._node_owners[owner] = names
        if not names:
            self._node_owners.pop(owner, None)
        self.node_metrics.update(self._build(None, metrics))
        if self.born:
            await self.birth_all()

    async def update(self, device: str | None, values: list[tuple[str, ValueRecord]]) -> int:
        """Store new values and publish them as one NDATA/DDATA (by alias). Returns metrics sent."""
        async with self._lock:
            scope = self.node_metrics if device is None else self.devices.get(device)
            if scope is None:
                return 0
            out = []
            for name, rec in values:
                em = scope.get(name)
                if em is None:
                    continue
                em.record = rec
                out.append(em)
            if not out or not self.born or (device is not None and not self.device_alive.get(device, True)):
                return 0
            mt = "DDATA" if device else "NDATA"
            await self._publish(mt, device, [m.out(birth=False) for m in out], seq=self._next_seq())
            return len(out)

    def metric(self, device: str | None, name: str) -> EdgeMetric | None:
        scope = self.node_metrics if device is None else self.devices.get(device, {})
        return scope.get(name)

    @property
    def primary_online(self) -> bool:
        return not self.primary or self._primary_online.is_set()

