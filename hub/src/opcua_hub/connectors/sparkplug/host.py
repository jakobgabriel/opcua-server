"""Sparkplug B host application session (spec ``connectors/sparkplug``).

Keeps, per edge node, the metric definitions and alias table of the last BIRTH,
the session's ``bdSeq`` and the expected ``seq``. DATA referring to unknown
nodes, aliases or metrics, and sequence gaps that are not filled within
``reorder_timeout_ms``, make the host request a rebirth (rate-limited).
"""

from __future__ import annotations

import asyncio
import contextlib
import json
import logging
import time
from collections.abc import Callable
from dataclasses import dataclass, field
from datetime import datetime
from typing import Any, Protocol

import aiomqtt

from ...values import Quality, ValueRecord, utcnow
from ..base import TransientError
from ..mqtt import close_client, open_client
from . import codec
from .codec import MetricDef, MetricValue, OutMetric, Topic

log = logging.getLogger(__name__)

STALE = "stale"


@dataclass
class HostMetric:
    """A metric known from a BIRTH, with its latest value."""

    definition: MetricDef
    device: str | None
    record: ValueRecord = field(default_factory=lambda: ValueRecord(None, Quality.UNCERTAIN))

    @property
    def name(self) -> str:
        return self.definition.name


@dataclass
class DeviceState:
    device: str
    online: bool = False
    last_birth: datetime | None = None
    metrics: dict[str, HostMetric] = field(default_factory=dict)


@dataclass
class EdgeNodeState:
    group: str
    node: str
    online: bool = False
    bd_seq: int | None = None
    seq: int | None = None
    last_birth: datetime | None = None
    metrics: dict[str, HostMetric] = field(default_factory=dict)
    devices: dict[str, DeviceState] = field(default_factory=dict)
    aliases: dict[int, tuple[str | None, str]] = field(default_factory=dict)
    buffer: dict[int, tuple[Topic, bytes]] = field(default_factory=dict)
    gap_timer: asyncio.TimerHandle | None = None
    last_rebirth_request: float = 0.0

    @property
    def key(self) -> tuple[str, str]:
        return self.group, self.node

    def scope(self, device: str | None) -> dict[str, HostMetric]:
        if device is None:
            return self.metrics
        dev = self.devices.get(device)
        return dev.metrics if dev else {}

    def find(self, device: str | None, name: str) -> HostMetric | None:
        return self.scope(device).get(name)

    def all_metrics(self) -> list[HostMetric]:
        out = list(self.metrics.values())
        for d in self.devices.values():
            out.extend(d.metrics.values())
        return out


class HostListener(Protocol):
    """What bridges receive from the host session (all callbacks are synchronous)."""

    def sp_birth(self, node: EdgeNodeState, device: str | None, metrics: list[HostMetric]) -> None: ...

    def sp_data(self, node: EdgeNodeState, device: str | None,
                updates: list[tuple[HostMetric, ValueRecord, bool]]) -> None: ...

    def sp_death(self, node: EdgeNodeState, device: str | None) -> None: ...


class HostSession:
    def __init__(self, connector_id: str, config: dict[str, Any], *,
                 on_lost: Callable[[BaseException | str], None], logger: logging.Logger | None = None):
        self.id = connector_id
        self.config = config
        self.host_id: str = config["host_id"]
        self.groups: list[str] = list(config.get("groups") or [])
        self.reorder_timeout = config.get("reorder_timeout_ms", 2000) / 1000
        self.rebirth_interval = config.get("rebirth_min_interval_ms", 5000) / 1000
        self.quality_prop = config.get("quality_property", "Quality")
        self.log = logger or log
        self._on_lost = on_lost
        self.client: aiomqtt.Client | None = None
        self._reader: asyncio.Task[None] | None = None
        self._tasks: set[asyncio.Task[Any]] = set()
        self.nodes: dict[tuple[str, str], EdgeNodeState] = {}
        self.listeners: list[HostListener] = []
        self.rebirth_requests = 0
        self._online_ts: datetime | None = None

    # -- lifecycle -----------------------------------------------------------------

    async def start(self) -> None:
        self._online_ts = utcnow()
        will = aiomqtt.Will(codec.state_topic(self.host_id), codec.state_payload(False, self._online_ts),
                            qos=1, retain=True)
        self.client = await open_client(
            self.config, self.config.get("client_id") or f"opcua-hub-{self.id}-host",
            v5=self.config.get("protocol_version", "3.1.1") == "5", will=will, clean=True)
        try:
            for g in self.groups or ["+"]:
                await self.client.subscribe(f"{codec.NAMESPACE}/{g}/#", qos=1)
            await self.client.subscribe(codec.state_topic(self.host_id), qos=1)
            await self._publish_online()
        except aiomqtt.MqttError as exc:
            await close_client(self.client)
            self.client = None
            raise TransientError(f"host session setup failed: {exc}") from exc
        self._reader = asyncio.create_task(self._read_loop(), name=f"sparkplug-host:{self.id}")

    async def _publish_online(self) -> None:
        assert self.client is not None
        await self.client.publish(codec.state_topic(self.host_id),
                                  codec.state_payload(True, self._online_ts), qos=1, retain=True)

    async def stop(self) -> None:
        if self._reader:
            self._reader.cancel()
            with contextlib.suppress(BaseException):
                await self._reader
        for t in list(self._tasks):
            t.cancel()
        for n in self.nodes.values():
            if n.gap_timer:
                n.gap_timer.cancel()
        client, self.client = self.client, None
        if client is not None:
            # a clean disconnect does not fire the will: say offline ourselves
            with contextlib.suppress(Exception):
                await asyncio.wait_for(client.publish(
                    codec.state_topic(self.host_id), codec.state_payload(False), qos=1, retain=True), 2)
        await close_client(client)

    async def _read_loop(self) -> None:
        assert self.client is not None
        try:
            async for msg in self.client.messages:
                payload = msg.payload if isinstance(msg.payload, (bytes, bytearray)) else b""
                try:
                    self.dispatch(str(msg.topic), bytes(payload))
                except Exception:  # noqa: BLE001 - one bad message must not stop the session
                    self.log.exception("sparkplug host: cannot handle message on %s", msg.topic)
        except aiomqtt.MqttError as exc:
            self._on_lost(f"broker connection lost: {exc}")
        except asyncio.CancelledError:
            raise
        except Exception as exc:  # noqa: BLE001
            self._on_lost(exc)

    def _spawn(self, coro: Any) -> None:
        t = asyncio.ensure_future(coro)
        self._tasks.add(t)
        t.add_done_callback(self._tasks.discard)

    # -- message handling ------------------------------------------------------------

    def dispatch(self, topic_str: str, payload: bytes) -> None:
        t = codec.parse_topic(topic_str)
        if t is None:
            return
        if t.message_type == "STATE":
            self._on_state(t, payload)
            return
        if self.groups and t.group not in self.groups:
            return
        if t.message_type in ("NCMD", "DCMD"):
            return  # commands (ours or another host's) are not data
        node = self.nodes.get((t.group, t.node))
        if t.message_type == "NBIRTH":
            self._process(t, payload)
            return
        if t.message_type == "NDEATH":
            self._on_ndeath(t, payload)
            return
        if node is None or not node.online:
            self.log.info("sparkplug: %s from %s/%s before NBIRTH", t.message_type, t.group, t.node)
            self.request_rebirth(t.group, t.node)
            return
        try:
            seq = codec.pb.Payload.FromString(payload).seq
        except Exception:  # noqa: BLE001
            self.log.warning("sparkplug: undecodable payload on %s", topic_str)
            return
        self._sequenced(node, t, payload, seq)

    def _on_state(self, t: Topic, payload: bytes) -> None:
        if t.host_id != self.host_id or self.client is None:
            return
        try:
            doc = json.loads(payload)
        except ValueError:
            return
        if not doc.get("online"):
            self._spawn(self._publish_online())  # someone overwrote our STATE

    def _sequenced(self, node: EdgeNodeState, t: Topic, payload: bytes, seq: int) -> None:
        expected = (node.seq + 1) % 256 if node.seq is not None else seq
        if seq == expected:
            self._process(t, payload)
            node.seq = seq
            self._drain(node)
            return
        node.buffer[seq] = (t, payload)
        if node.gap_timer is None:
            loop = asyncio.get_running_loop()
            node.gap_timer = loop.call_later(self.reorder_timeout, self._gap_timeout, node)

    def _drain(self, node: EdgeNodeState) -> None:
        while node.seq is not None and (node.seq + 1) % 256 in node.buffer:
            nxt = (node.seq + 1) % 256
            t, payload = node.buffer.pop(nxt)
            self._process(t, payload)
            node.seq = nxt
        if not node.buffer and node.gap_timer:
            node.gap_timer.cancel()
            node.gap_timer = None

    def _gap_timeout(self, node: EdgeNodeState) -> None:
        node.gap_timer = None
        if not node.buffer:
            return
        self.log.warning("sparkplug: seq gap from %s/%s not filled in time; requesting rebirth",
                         node.group, node.node)
        self.request_rebirth(node.group, node.node)
        # keep the data flowing: continue from the buffered messages in order
        base = (node.seq + 1) % 256 if node.seq is not None else 0
        for s in sorted(node.buffer, key=lambda s: (s - base) % 256):
            t, payload = node.buffer.pop(s)
            self._process(t, payload)
            node.seq = s

    def _process(self, t: Topic, payload: bytes) -> None:
        mt = t.message_type
        if mt == "NBIRTH":
            self._on_nbirth(t, payload)
            return
        node = self.nodes[(t.group, t.node)]
        if mt == "DBIRTH":
            self._on_dbirth(node, t, payload)
        elif mt in ("NDATA", "DDATA"):
            self._on_data(node, t, payload)
        elif mt == "DDEATH":
            self._on_ddeath(node, t.device)

    def _birth_metrics(self, node: EdgeNodeState, device: str | None,
                       p: codec.Payload) -> dict[str, HostMetric]:
        out: dict[str, HostMetric] = {}
        for mv in p.metrics:
            if not mv.name or mv.datatype is None:
                continue
            if device is None and mv.name == codec.BDSEQ_METRIC:
                continue
            if mv.datatype in codec.UNSUPPORTED:
                self.log.warning("sparkplug: %s/%s metric %s has unsupported type %s (ignored)",
                                 node.group, node.node, mv.name, mv.datatype)
                continue
            hm = HostMetric(MetricDef(mv.name, mv.datatype, mv.alias, mv.properties), device)
            hm.record = mv.record(self.quality_prop).stamped()
            out[mv.name] = hm
            if mv.alias is not None:
                node.aliases[mv.alias] = (device, mv.name)
        return out

    def _on_nbirth(self, t: Topic, payload: bytes) -> None:
        p = codec.decode_payload(payload)
        node = self.nodes.get((t.group, t.node))
        if node is None:
            node = self.nodes[(t.group, t.node)] = EdgeNodeState(t.group, t.node)
        if node.gap_timer:
            node.gap_timer.cancel()
            node.gap_timer = None
        node.buffer.clear()
        node.aliases.clear()
        bd = next((m.value for m in p.metrics if m.name == codec.BDSEQ_METRIC), None)
        node.bd_seq = int(bd) if bd is not None else None
        node.seq = p.seq if p.seq is not None else 0
        node.online = True
        node.last_birth = utcnow()
        # devices must be reborn after an NBIRTH
        for dev in node.devices.values():
            dev.online = False
        node.metrics = self._birth_metrics(node, None, p)
        for lst in self.listeners:
            lst.sp_birth(node, None, list(node.metrics.values()))

    def _on_dbirth(self, node: EdgeNodeState, t: Topic, payload: bytes) -> None:
        p = codec.decode_payload(payload)
        dev = node.devices.get(t.device)
        if dev is None:
            dev = node.devices[t.device] = DeviceState(t.device)
        for alias, (d, _) in list(node.aliases.items()):
            if d == t.device:
                del node.aliases[alias]
        dev.metrics = self._birth_metrics(node, t.device, p)
        dev.online = True
        dev.last_birth = utcnow()
        for lst in self.listeners:
            lst.sp_birth(node, t.device, list(dev.metrics.values()))

    def _on_data(self, node: EdgeNodeState, t: Topic, payload: bytes) -> None:
        device = t.device
        if device is not None and (device not in node.devices or not node.devices[device].online):
            self.request_rebirth(node.group, node.node)
            return
        scope = node.scope(device)
        types = {a: node.find(d, n).definition.datatype for a, (d, n) in node.aliases.items()
                 if d == device and node.find(d, n)}
        names = {n: m.definition.datatype for n, m in scope.items()}
        p = codec.decode_payload(payload, types, names)
        updates: list[tuple[HostMetric, ValueRecord, bool]] = []
        unknown = False
        for mv in p.metrics:
            hm = self._resolve(node, device, mv)
            if hm is None:
                unknown = True
                continue
            rec = mv.record(self.quality_prop).stamped()
            if not mv.is_historical:
                hm.record = rec
            updates.append((hm, rec, mv.is_historical))
        if unknown:
            self.request_rebirth(node.group, node.node)
        if updates:
            for lst in self.listeners:
                lst.sp_data(node, device, updates)

    def _resolve(self, node: EdgeNodeState, device: str | None, mv: MetricValue) -> HostMetric | None:
        if mv.name:
            return node.find(device, mv.name)
        if mv.alias is not None and mv.alias in node.aliases:
            d, name = node.aliases[mv.alias]
            if d == device:
                return node.find(device, name)
        return None

    def _mark_stale(self, metrics: list[HostMetric]) -> None:
        for hm in metrics:
            r = hm.record
            hm.record = ValueRecord(r.value, Quality.UNCERTAIN, source_ts=r.source_ts,
                                    status_detail=STALE).stamped()

    def _on_ndeath(self, t: Topic, payload: bytes) -> None:
        node = self.nodes.get((t.group, t.node))
        if node is None or not node.online:
            return
        try:
            p = codec.decode_payload(payload)
        except Exception:  # noqa: BLE001
            p = codec.Payload(None, None, [])
        bd = next((m.value for m in p.metrics if m.name == codec.BDSEQ_METRIC), None)
        if bd is not None and node.bd_seq is not None and int(bd) != node.bd_seq:
            self.log.info("sparkplug: ignoring NDEATH of %s/%s from an older session (bdSeq %s != %s)",
                          t.group, t.node, bd, node.bd_seq)
            return
        node.online = False
        node.seq = None
        node.buffer.clear()
        if node.gap_timer:
            node.gap_timer.cancel()
            node.gap_timer = None
        for dev in node.devices.values():
            dev.online = False
        self._mark_stale(node.all_metrics())
        for lst in self.listeners:
            lst.sp_death(node, None)

    def _on_ddeath(self, node: EdgeNodeState, device: str | None) -> None:
        dev = node.devices.get(device) if device else None
        if dev is None:
            return
        dev.online = False
        self._mark_stale(list(dev.metrics.values()))
        for lst in self.listeners:
            lst.sp_death(node, device)

    # -- commands --------------------------------------------------------------------

    def request_rebirth(self, group: str, node: str) -> bool:
        state = self.nodes.get((group, node))
        if state is None:
            state = self.nodes[(group, node)] = EdgeNodeState(group, node)
        now = time.monotonic()
        if state.last_rebirth_request and now - state.last_rebirth_request < self.rebirth_interval:
            return False
        state.last_rebirth_request = now
        self.rebirth_requests += 1
        self._spawn(self._send(group, node, None, [OutMetric(codec.REBIRTH_METRIC, "Boolean", True)]))
        return True

    async def _send(self, group: str, node: str, device: str | None, metrics: list[OutMetric],
                    qos: int = 0) -> None:
        if self.client is None:
            raise TransientError("not connected")
        mt = "DCMD" if device else "NCMD"
        try:
            await self.client.publish(codec.topic(mt, group, node, device),
                                      codec.encode_payload(metrics), qos=qos)
        except aiomqtt.MqttError as exc:
            raise TransientError(f"cannot publish {mt}: {exc}") from exc

    async def command(self, group: str, node: str, device: str | None, name: str, value: Any) -> None:
        """Send an NCMD/DCMD writing ``value`` to a metric (name, alias and datatype from its BIRTH)."""
        state = self.nodes.get((group, node))
        if name == codec.REBIRTH_METRIC and device is None:
            await self._send(group, node, None, [OutMetric(codec.REBIRTH_METRIC, "Boolean", bool(value))])
            return
        if state is None or not state.online:
            raise TransientError(f"edge node {group}/{node} is offline")
        if device is not None and (device not in state.devices or not state.devices[device].online):
            raise TransientError(f"device {group}/{node}/{device} is offline")
        hm = state.find(device, name)
        if hm is None:
            raise KeyError(name)
        d = hm.definition
        # QoS 1 so the write-back can wait for the broker's acknowledgement (bridges/common)
        await self._send(group, node, device, [OutMetric(d.name, d.datatype, value, alias=d.alias)], qos=1)
