"""``opcua-to-sparkplug``: OPC UA variables as Sparkplug B metrics (spec ``bridges/opcua-to-sparkplug``).

The hub is the edge node (the ``edge`` session of a ``sparkplug`` connector with
role ``edge`` or ``both``). ``target.devices`` groups the selected variables into
devices; variables that match no device become node-level metrics. Aliases are
assigned and persisted by the edge session, so they survive restarts.

Values are reported by exception, batched per device for ``options.batch_ms``.
While the source connector is down every device is dead (DDEATH); it is born
again on recovery. A rescan that adds or removes metrics of a device republishes
its DBIRTH.
"""

from __future__ import annotations

import asyncio
import contextlib
import logging
from dataclasses import dataclass
from typing import Any, ClassVar

from ..connectors.runtime import ACTIVE_STATES
from ..connectors.sparkplug import codec
from ..connectors.sparkplug.edge import EdgeMetric
from ..values import ValueRecord
from .base import Item
from .naming import glob_match, sparkplug_segment
from .opcua_source import OpcUaSourceBridge

log = logging.getLogger(__name__)

NODE = "$node"  # the mapper's "device" segment for node-level metrics


@dataclass
class SpItem:
    node: Any  # SelectedNode
    device: str | None
    metric: str
    em: EdgeMetric


class OpcUaToSparkplug(OpcUaSourceBridge):
    type: ClassVar[str] = "opcua-to-sparkplug"
    target_kinds: ClassVar[tuple[str, ...]] = ("sparkplug",)
    sanitize: ClassVar[str] = "sparkplug"

    def __init__(self, *a: Any, **kw: Any):
        super().__init__(*a, **kw)
        self._edge: Any = None
        self._published: dict[str | None, set[str]] = {}  # device -> metric names in the last BIRTH
        self._batch: dict[str | None, dict[str, ValueRecord]] = {}
        self._flush: dict[str | None, asyncio.TimerHandle] = {}
        self._source_ok = True

    @classmethod
    def validate(cls, spec: dict[str, Any], hub: Any) -> None:
        super().validate(spec, hub)
        cls._check_connector(hub, spec["target"]["connector"], cls.target_kinds, "/target/connector",
                             roles=("edge", "both"))

    @property
    def owner(self) -> str:
        return f"bridge:{self.id}"

    # -- grouping ---------------------------------------------------------------------------------------

    def place(self, node: Any) -> tuple[str | None, list[str]]:
        """``(device, metric path segments)`` of a selected variable."""
        devices = self.target.get("devices", "per_root")
        if devices == "per_root":
            return node.root_name, node.rel_path
        if isinstance(devices, dict):
            depth = devices["per_folder"]
            path = node.path
            if len(path) > depth + 1:  # the variable is below a folder at that depth
                return path[depth], path[depth + 1:]
            return None, path
        key = "/".join(node.path)
        for d in devices:
            if glob_match(d["include"], key):
                return d["device_id"], node.rel_path
        return None, node.path

    # -- edge session ------------------------------------------------------------------------------------

    @property
    def target_inst(self):
        return self.connector(self.target["connector"])

    def _attach(self) -> bool:
        edge = getattr(self.target_inst.connector, "edge", None)
        if edge is self._edge:
            return False
        self._detach()
        if edge is None:
            return False
        self._edge = edge
        edge.handlers.append(self._on_command)
        self._published.clear()
        return True

    def _detach(self) -> None:
        if self._edge is not None:
            with contextlib.suppress(ValueError):
                self._edge.handlers.remove(self._on_command)
            self._edge = None

    async def setup(self) -> None:
        self._attach()
        await super().setup()

    async def teardown(self) -> None:
        for h in self._flush.values():
            h.cancel()
        self._flush.clear()
        edge = self._edge
        if edge is not None:
            for device in [d for d in self._published if d is not None]:
                with contextlib.suppress(Exception):
                    await edge.remove_device(device)
            with contextlib.suppress(Exception):
                await edge.set_node_metrics(self.owner, [])
        self._published.clear()
        self._detach()
        await super().teardown()

    async def connectors_changed(self, ok: bool) -> None:
        if self._attach():
            await self.publish_structure()
        source_ok = self.source_inst.state in ACTIVE_STATES
        if source_ok != self._source_ok:
            self._source_ok = source_ok
            await self._devices_alive(source_ok)

    async def _devices_alive(self, alive: bool) -> None:
        edge = self._edge
        if edge is None:
            return
        for device in [d for d in self._published if d is not None]:
            try:
                await edge.set_device_alive(device, alive)
            except Exception as exc:  # noqa: BLE001 - the broker may be down too
                self.warn("forward_failed", f"{'DBIRTH' if alive else 'DDEATH'} for {device}: {exc}")

    def node_of(self, item: Item) -> Any:
        return item.data.node

    # -- items --------------------------------------------------------------------------------------------

    def _edge_metric(self, key: str, node: Any, metric: str) -> EdgeMetric:
        sp_type, lossy = codec.sparkplug_type(node.datatype or "json")
        if lossy:
            self.warn("lossy_type", f"{node.ua_datatype or 'structure'} is sent as String (JSON)", key)
        props: dict[str, Any] = {}
        unit_prop = self.options.get("eng_unit_property", "engUnit")
        if node.unit:
            props[unit_prop] = node.unit
        if node.eu_range:
            props["engLow"] = node.eu_range.get("low")
            props["engHigh"] = node.eu_range.get("high")
        if node.description:
            props["description"] = node.description
        writable = "write" in node.access and self.write_allowed(key)
        if not writable:
            props["readOnly"] = True
        return EdgeMetric(metric, sp_type, None, props, writable)

    async def add_item(self, key: str, node: Any) -> Item | None:
        device, segments = self.place(node)
        mapped = self.mapper.assign(key, [sparkplug_segment(device) if device else NODE, *segments])
        dev_seg, _, metric = mapped.name.partition("/")
        if not metric:
            return None  # a root that is itself a variable: nothing to name it by
        device = None if dev_seg == NODE else dev_seg
        item = Item(key, f"{device}:{metric}" if device else metric, node.meta(),
                    data=SpItem(node, device, metric, self._edge_metric(key, node, metric)))
        await self.watch(item)
        return item

    async def update_item(self, item: Item, node: Any) -> None:
        sp: SpItem = item.data
        moved = node.address != sp.node.address
        new = self._edge_metric(item.key, node, sp.metric)
        if (new.datatype, new.properties, new.writable) != (sp.em.datatype, sp.em.properties, sp.em.writable):
            new.record = sp.em.record
            sp.em = new
            self._published.pop(sp.device, None)  # its BIRTH must change
        sp.node, item.meta = node, node.meta()
        if moved:
            await self._unsubscribe(item.key)
            await self.watch(item)

    async def rescan(self) -> None:
        await super().rescan()
        await self.publish_structure()

    async def publish_structure(self) -> None:
        """(Re)define every device whose metric set changed since its last BIRTH."""
        edge = self._edge
        if edge is None:
            return
        by_device: dict[str | None, list[SpItem]] = {}
        for item in self.items.values():
            sp: SpItem = item.data
            by_device.setdefault(sp.device, []).append(sp)
        for device in set(self._published) | set(by_device):
            sps = by_device.get(device, [])
            names = {sp.metric for sp in sps}
            if self._published.get(device) == names and device in self._published:
                continue
            await self._read_missing(sps)
            try:
                if device is None:
                    await edge.set_node_metrics(self.owner, [sp.em for sp in sps])
                elif sps:
                    await edge.define_device(device, [sp.em for sp in sps])
                    if not self._source_ok:
                        await edge.set_device_alive(device, False)
                else:
                    await edge.remove_device(device)
            except Exception as exc:  # noqa: BLE001
                self.warn("forward_failed", f"BIRTH for {device or 'the edge node'}: {exc}")
                continue
            if sps:
                self._published[device] = names
            else:
                self._published.pop(device, None)

    async def _read_missing(self, sps: list[SpItem]) -> None:
        """A BIRTH carries current values: read those the subscriptions have not delivered yet."""
        missing = [sp for sp in sps if sp.em.record is None]
        if not missing:
            return
        try:
            recs = await self.source_inst.read([sp.node.address for sp in missing])
        except Exception:  # noqa: BLE001 - the BIRTH goes out without them; DATA follows
            return
        for sp, rec in zip(missing, recs, strict=False):
            if sp.em.record is None:
                sp.em.record = rec

    # -- data ------------------------------------------------------------------------------------------------

    async def forward(self, item: Item, rec: ValueRecord) -> None:
        sp: SpItem = item.data
        if sp.device not in self._published:
            sp.em.record = rec  # goes out with the next BIRTH
            return
        batch = self._batch.setdefault(sp.device, {})
        batch[sp.metric] = rec
        delay = self.options.get("batch_ms", 100) / 1000
        if not delay:
            await self._send_batch(sp.device)
        elif sp.device not in self._flush:
            self._flush[sp.device] = asyncio.get_running_loop().call_later(
                delay, lambda d=sp.device: self.spawn(self._send_batch(d)))

    async def _send_batch(self, device: str | None) -> None:
        self._flush.pop(device, None)
        values = self._batch.pop(device, {})
        edge = self._edge
        if not values or edge is None:
            return
        try:
            await edge.update(device, list(values.items()))
        except Exception as exc:  # noqa: BLE001
            self.dropped += len(values)
            if not self.warnings or self.warnings[-1].get("code") != "forward_failed":
                self.warn("forward_failed", f"DATA for {device or 'the edge node'}: {exc}")

    # -- commands ------------------------------------------------------------------------------------------------

    def _on_command(self, device: str | None, em: EdgeMetric, value: Any) -> None:
        for item in self.items.values():
            if item.data.em is em:
                self.spawn(self._command(item, value))
                return

    async def _command(self, item: Item, value: Any) -> None:
        sp: SpItem = item.data
        if not sp.em.writable or not self.write_allowed(item.key):
            self.writes_rejected += 1
            log.info("bridge %s: command for %s rejected (not allow-listed)", self.id, item.key)
            return
        status = await self.write_source(item, value)
        if status == "Good":
            self.writes_forwarded += 1
        else:
            self.writes_rejected += 1
            self.warn("write_failed", f"command for '{item.key}' failed: {status}", item.key)
