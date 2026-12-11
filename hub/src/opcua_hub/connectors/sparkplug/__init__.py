"""The ``sparkplug`` connector kind: Eclipse Sparkplug B 3.0 over MQTT.

Roles: ``host`` (a host application consuming edge nodes), ``edge`` (the hub is
an edge node publishing metrics) or ``both`` (two MQTT sessions, because each
session has its own last-will: STATE for the host, NDEATH for the edge).

Addresses are ``<group>/<edge node>[/<device>]:<metric>``. In source addresses
``+`` may stand for a group, node or device id, and the metric may be ``#`` (all
metrics) or end in ``/#`` (a metric folder). Bridges use the richer
:attr:`SparkplugConnector.host` and :attr:`SparkplugConnector.edge` sessions directly.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any

from ...errors import HubError
from ...tags import infer_datatype
from ...values import Capability, Quality, ValueRecord
from ..base import (
    AddressRole,
    BrowseItem,
    CallbackSubscription,
    Connector,
    Sink,
    Subscription,
    TransientError,
    invalid_address,
)
from ..mqtt import BROKER_PROPERTIES, check_broker_config
from . import codec
from .edge import EdgeMetric, EdgeSession
from .host import STALE, EdgeNodeState, HostMetric, HostSession

ROLES = ("host", "edge", "both")


@dataclass(frozen=True)
class Address:
    group: str
    node: str
    device: str | None
    metric: str

    @staticmethod
    def parse(address: str) -> Address:
        head, sep, metric = address.partition(":")
        if not sep or not metric:
            raise ValueError("expected <group>/<node>[/<device>]:<metric>")
        ids = head.split("/")
        if len(ids) not in (2, 3) or not all(ids):
            raise ValueError("expected <group>/<node>[/<device>] before ':'")
        return Address(ids[0], ids[1], ids[2] if len(ids) == 3 else None, metric)

    def __str__(self) -> str:
        ids = [self.group, self.node] + ([self.device] if self.device else [])
        return "/".join(ids) + ":" + self.metric

    @property
    def wild(self) -> bool:
        return "+" in (self.group, self.node, self.device) or self.metric == "#" or self.metric.endswith("/#")


def _id_match(pattern: str | None, value: str | None) -> bool:
    if pattern is None or value is None:
        return pattern is None and value is None
    return pattern == "+" or pattern == value


def _metric_match(pattern: str, name: str) -> bool:
    if pattern == "#":
        return True
    if pattern.endswith("/#"):
        return name.startswith(pattern[:-1])
    return pattern == name


def address_match(pattern: Address, addr: Address) -> bool:
    return (_id_match(pattern.group, addr.group) and _id_match(pattern.node, addr.node)
            and _id_match(pattern.device, addr.device) and _metric_match(pattern.metric, addr.metric))


@dataclass
class _Sub:
    pattern: Address
    sink: Sink


class SparkplugConnector(Connector):
    kind = "sparkplug"
    title = "Sparkplug B 3.0 (host application and/or edge node)"
    capabilities = frozenset({Capability.SUBSCRIBE, Capability.WRITE, Capability.BROWSE, Capability.READ})
    address_syntax = ("<group>/<edge node>[/<device>]:<metric>; sources may use + for an id and "
                      "# (or a trailing /#) for metrics")
    config_schema = {
        "type": "object",
        "additionalProperties": False,
        "required": ["broker_url", "role"],
        "properties": {
            **BROKER_PROPERTIES,
            "protocol_version": {"enum": ["3.1.1", "5"], "default": "3.1.1"},
            "role": {"enum": list(ROLES)},
            "host_id": {"type": "string", "description": "Host application id (role host/both)"},
            "groups": {"type": "array", "items": {"type": "string"},
                       "description": "Groups the host consumes (default: all)"},
            "group_id": {"type": "string", "description": "Group of the hub's edge node (role edge/both)"},
            "edge_node_id": {"type": "string", "description": "Edge node id of the hub (role edge/both)"},
            "primary_host_id": {"type": "string",
                                "description": "Edge: publish NBIRTH only while this host is online"},
            "reorder_timeout_ms": {"type": "integer", "minimum": 0, "default": 2000},
            "rebirth_min_interval_ms": {"type": "integer", "minimum": 0, "default": 5000},
            "quality_property": {"type": "string", "default": "Quality"},
        },
    }

    @classmethod
    def instance_capabilities(cls, config: dict[str, Any]) -> frozenset[Capability]:
        caps = set(cls.capabilities)
        if config.get("role") in ("edge", "both"):
            caps.add(Capability.PUBLISH)
        return frozenset(caps)

    @classmethod
    def check_config(cls, config: dict[str, Any]) -> list[dict[str, str]]:
        errs = check_broker_config(config)
        role = config.get("role")
        need = []
        if role in ("host", "both"):
            need.append("host_id")
        if role in ("edge", "both"):
            need += ["group_id", "edge_node_id"]
        for key in need:
            if not config.get(key):
                errs.append({"pointer": f"/{key}", "message": f"required for role '{role}'"})
        for key in ("host_id", "group_id", "edge_node_id", "primary_host_id"):
            if config.get(key) and (why := codec.check_id(config[key])):
                errs.append({"pointer": f"/{key}", "message": why})
        for i, g in enumerate(config.get("groups") or []):
            if why := codec.check_id(g):
                errs.append({"pointer": f"/groups/{i}", "message": why})
        if role == "both" and config.get("client_id"):
            errs.append({"pointer": "/client_id", "message": "role 'both' uses two sessions; leave client_id unset"})
        return errs

    def __init__(self, connector_id, config, ctx):
        super().__init__(connector_id, config, ctx)
        role = config.get("role")
        self.host: HostSession | None = None
        self.edge: EdgeSession | None = None
        if role in ("host", "both"):
            self.host = HostSession(connector_id, config, on_lost=ctx.connection_lost, logger=self.log)
            self.host.listeners.append(self)
        if role in ("edge", "both"):
            self.edge = EdgeSession(connector_id, config, store=ctx.store, store_changed=ctx.store_changed,
                                    on_lost=ctx.connection_lost, set_degraded=ctx.set_degraded,
                                    logger=self.log)
            self.edge.handlers.append(self._on_command)
        self._subs: dict[int, _Sub] = {}
        self._next = 1

    # -- lifecycle ----------------------------------------------------------------------

    async def start(self) -> None:
        if self.host:
            await self.host.start()
        if self.edge:
            try:
                await self.edge.start()
            except Exception:
                if self.host:
                    await self.host.stop()
                raise

    async def stop(self) -> None:
        if self.edge:
            await self.edge.stop()
        if self.host:
            await self.host.stop()

    # -- addressing -------------------------------------------------------------------------

    def validate_address(self, address: str, role: AddressRole) -> None:
        try:
            a = Address.parse(address)
        except ValueError as exc:
            raise invalid_address(address, str(exc)) from None
        for v in (a.group, a.node, a.device):
            if v is None or (v == "+" and role == "source"):
                continue
            if why := codec.check_id(v):
                raise invalid_address(address, f"id '{v}' {why}")
        if role == "target" and a.wild:
            raise invalid_address(address, "wildcards are only allowed in source addresses")

    def has_wildcards(self, address: str) -> bool:
        try:
            return Address.parse(address).wild
        except ValueError:
            return False

    def matches(self, pattern: str, address: str) -> bool:
        try:
            return address_match(Address.parse(pattern), Address.parse(address))
        except ValueError:
            return False

    def wildcard_parts(self, pattern: str, address: str) -> list[str] | None:
        try:
            p, a = Address.parse(pattern), Address.parse(address)
        except ValueError:
            return None
        if not p.wild or not address_match(p, a):
            return None
        parts = [v for pv, v in ((p.group, a.group), (p.node, a.node), (p.device, a.device)) if pv == "+"]
        if p.metric == "#":
            parts += a.metric.split("/")
        elif p.metric.endswith("/#"):
            parts += a.metric[len(p.metric) - 1:].split("/")
        return parts

    def _is_own(self, a: Address) -> bool:
        return self.edge is not None and a.group == self.edge.group and a.node == self.edge.node

    # -- host events -> generic subscriptions ---------------------------------------------------

    def _deliver(self, node: EdgeNodeState, device: str | None, hm: HostMetric, rec: ValueRecord) -> None:
        if not self._subs:
            return
        addr = Address(node.group, node.node, device, hm.name)
        text = str(addr)
        for sub in list(self._subs.values()):
            if address_match(sub.pattern, addr):
                sub.sink(text, rec)

    def sp_birth(self, node: EdgeNodeState, device: str | None, metrics: list[HostMetric]) -> None:
        for hm in metrics:
            self._deliver(node, device, hm, hm.record)

    def sp_data(self, node: EdgeNodeState, device: str | None,
                updates: list[tuple[HostMetric, ValueRecord, bool]]) -> None:
        for hm, rec, historical in updates:
            if not historical:
                self._deliver(node, device, hm, rec)

    def sp_death(self, node: EdgeNodeState, device: str | None) -> None:
        metrics = node.all_metrics() if device is None else list(node.scope(device).values())
        for hm in metrics:
            self._deliver(node, hm.device, hm, hm.record)

    def _on_command(self, device: str | None, em: EdgeMetric, value: Any) -> None:
        assert self.edge is not None
        addr = Address(self.edge.group, self.edge.node, device, em.name)
        text = str(addr)
        for sub in list(self._subs.values()):
            if address_match(sub.pattern, addr):
                sub.sink(text, ValueRecord(value).stamped())

    # -- data ---------------------------------------------------------------------------------

    async def subscribe(self, address: str, options: dict[str, Any], sink: Sink) -> Subscription:
        a = Address.parse(address)
        key = self._next
        self._next += 1
        self._subs[key] = _Sub(a, sink)
        if self.host:  # deliver what is already known, like a retained message
            for node in list(self.host.nodes.values()):
                for hm in node.all_metrics():
                    if address_match(a, Address(node.group, node.node, hm.device, hm.name)):
                        self._deliver_one(sink, node, hm)

        def close() -> None:
            self._subs.pop(key, None)

        return CallbackSubscription(close)

    @staticmethod
    def _deliver_one(sink: Sink, node: EdgeNodeState, hm: HostMetric) -> None:
        sink(str(Address(node.group, node.node, hm.device, hm.name)), hm.record)

    async def read(self, addresses: list[str]) -> list[ValueRecord]:
        out = []
        for address in addresses:
            a = Address.parse(address)
            rec: ValueRecord | None = None
            if self._is_own(a):
                em = self.edge.metric(a.device, a.metric)
                rec = em.record if em else None
            elif self.host:
                node = self.host.nodes.get((a.group, a.node))
                hm = node.find(a.device, a.metric) if node else None
                rec = hm.record if hm else None
            out.append(rec or ValueRecord(None, Quality.BAD, status_detail="BadNodeIdUnknown"))
        return out

    async def write(self, address: str, value: ValueRecord, options: dict[str, Any]) -> None:
        a = Address.parse(address)
        if self._is_own(a):
            await self.publish_own(a, value)
            return
        if self.host is None:
            raise TransientError(f"'{address}' is not this edge node and the connector has no host role")
        try:
            await self.host.command(a.group, a.node, a.device, a.metric, value.value)
        except TransientError as exc:
            raise HubError("target_offline", str(exc), 503) from None
        except KeyError:
            raise HubError("unknown_metric", f"metric '{a.metric}' is not in the BIRTH of {a.group}/{a.node}"
                           + (f"/{a.device}" if a.device else ""), 404) from None

    async def publish_own(self, a: Address, value: ValueRecord) -> None:
        """Publish a value of one of the hub's own edge metrics; a new metric is born first."""
        edge = self.edge
        assert edge is not None
        if edge.metric(a.device, a.metric) is None:
            dt, _ = codec.sparkplug_type(infer_datatype(value.value))
            em = EdgeMetric(a.metric, dt, value)
            if a.device is None:
                owner = "api"
                current = [m for m in edge.node_metrics.values() if m.name in edge._node_owners.get(owner, [])]
                await edge.set_node_metrics(owner, current + [em])
            else:
                await edge.define_device(a.device, list(edge.devices.get(a.device, {}).values()) + [em])
            return
        await edge.update(a.device, [(a.metric, value if value.server_ts else value.stamped())])

    async def browse(self, node: str | None) -> list[BrowseItem]:
        items: list[BrowseItem] = []
        nodes = dict(self.host.nodes) if self.host else {}
        if node in (None, ""):
            for g in sorted({k[0] for k in nodes}):
                items.append(BrowseItem(address=g, name=g, node_class="Group", has_children=True))
            return items
        parts = node.split("/")
        if len(parts) == 1:
            for (g, n), st in sorted(nodes.items()):
                if g == parts[0]:
                    items.append(BrowseItem(address=f"{g}/{n}", name=n, node_class="EdgeNode", has_children=True,
                                            extra={"online": st.online}))
            return items
        st = nodes.get((parts[0], parts[1]))
        if st is None:
            return items
        device = parts[2] if len(parts) == 3 else None
        if device is None:
            for d, dev in sorted(st.devices.items()):
                items.append(BrowseItem(address=f"{st.group}/{st.node}/{d}", name=d, node_class="Device",
                                        has_children=True, extra={"online": dev.online}))
        for hm in sorted(st.scope(device).values(), key=lambda m: m.name):
            items.append(BrowseItem(
                address=str(Address(st.group, st.node, device, hm.name)), name=hm.name, node_class="Metric",
                datatype=hm.definition.tag_datatype or hm.definition.datatype,
                extra={"sparkplug_type": hm.definition.datatype, "alias": hm.definition.alias,
                       "properties": hm.definition.properties},
            ))
        return items


__all__ = ["STALE", "Address", "EdgeMetric", "SparkplugConnector"]
