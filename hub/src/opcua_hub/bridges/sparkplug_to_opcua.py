"""``sparkplug-to-opcua``: Sparkplug B edge nodes as an OPC UA node tree (spec ``bridges/sparkplug-to-opcua``).

The bridge listens to the host session of a ``sparkplug`` connector (role
``host`` or ``both``). Items come from BIRTH certificates only; every metric
becomes a bridge-owned tag named by ``target.name_template``. Each edge node
and device also gets read-only ``_Online`` and ``_LastBirth`` nodes.

The source name of a metric (for ``include``/``exclude`` and
``write_back.allow``) is ``{group}/{node}[/{device}]/{metric}``.
"""

from __future__ import annotations

import contextlib
from typing import Any, ClassVar

from ..connectors.sparkplug import codec
from ..connectors.sparkplug.host import EdgeNodeState, HostMetric
from ..errors import HubError
from ..local import MethodFailed
from ..values import Quality, ValueRecord
from .base import Bridge, Item, check_template
from .naming import expand, selected

CONTROL_PREFIXES = ("Node Control/", "Device Control/")
#: Properties that become node attributes; the rest is shown under ``$meta``.
MAPPED_PROPERTIES = {"engLow", "engHigh", "description", "readOnly", "Quality"}

Scope = tuple[str, str, str | None]  # group, node, device


class SparkplugToOpcUa(Bridge):
    type: ClassVar[str] = "sparkplug-to-opcua"
    source_kinds: ClassVar[tuple[str, ...]] = ("sparkplug",)
    owns_tags: ClassVar[bool] = True
    sanitize: ClassVar[str] = "tag"
    PLACEHOLDERS: ClassVar[set[str]] = {"root", "group", "node", "device", "metric"}

    def __init__(self, *a: Any, **kw: Any):
        super().__init__(*a, **kw)
        self._host: Any = None
        self._status: dict[Scope, tuple[str, str]] = {}  # scope -> (_Online tag, _LastBirth tag)

    @classmethod
    def validate(cls, spec: dict[str, Any], hub: Any) -> None:
        super().validate(spec, hub)
        cls._check_connector(hub, spec["source"]["connector"], cls.source_kinds, "/source/connector",
                             roles=("host", "both"))
        check_template((spec.get("target") or {}).get("name_template", "{root}/{group}/{node}/{device}/{metric}"),
                       cls.PLACEHOLDERS, "/target/name_template")

    # -- naming ------------------------------------------------------------------------------------------

    @staticmethod
    def key_of(scope: Scope, metric: str) -> str:
        g, n, d = scope
        return "/".join(p for p in (g, n, d, metric) if p)

    def _segments(self, scope: Scope, metric: str | None) -> list[str]:
        g, n, d = scope
        template = self.target.get("name_template", "{root}/{group}/{node}/{device}/{metric}")
        if metric is None:  # the folder of a node/device: the template up to {metric}
            template = template.split("{metric}")[0]
        return expand(template, {"root": self.target.get("root", "Sparkplug"), "group": g, "node": n,
                                 "device": d, "metric": metric})

    def write_allowed(self, key: str) -> bool:
        if self.options.get("include_control") and key.endswith("/Node Control/Rebirth"):
            return True
        return super().write_allowed(key)

    # -- host session --------------------------------------------------------------------------------------

    @property
    def source_inst(self):
        return self.connector(self.source["connector"])

    def _attach(self) -> None:
        conn = self.source_inst.connector
        host = getattr(conn, "host", None)
        if host is self._host:
            return
        self._detach()
        if host is None:
            return
        self._host = host
        host.listeners.append(self)
        # what the session already knows (BIRTHs that arrived before the bridge started)
        for node in list(host.nodes.values()):
            if node.online or node.metrics:
                self.sp_birth(node, None, list(node.metrics.values()))
            for dev in list(node.devices.values()):
                self.sp_birth(node, dev.device, list(dev.metrics.values()))
                if not dev.online:
                    self.sp_death(node, dev.device)
            if not node.online and node.last_birth is not None:
                self.sp_death(node, None)

    def _detach(self) -> None:
        if self._host is not None:
            with contextlib.suppress(ValueError):
                self._host.listeners.remove(self)
            self._host = None

    async def setup(self) -> None:
        self._attach()

    async def teardown(self) -> None:
        self._detach()
        self._status.clear()  # Rebirth() methods go with the bridge; recreated from the BIRTHs on start

    async def connectors_changed(self, ok: bool) -> None:
        if ok:
            self._attach()  # a restarted connector has a new host session
        else:
            for scope in list(self._status):
                self._set_online(scope, False)
            for item in self.items.values():
                self.mark_tag(item.target, Quality.UNCERTAIN, "UncertainLastUsableValue")

    # -- HostListener ----------------------------------------------------------------------------------------

    def sp_birth(self, node: EdgeNodeState, device: str | None, metrics: list[HostMetric]) -> None:
        self.spawn(self._birth(node, device, metrics))

    def sp_data(self, node: EdgeNodeState, device: str | None,
                updates: list[tuple[HostMetric, ValueRecord, bool]]) -> None:
        scope = (node.group, node.node, device)
        history: dict[str, list[ValueRecord]] = {}
        for hm, rec, historical in updates:
            item = self.items.get(self.key_of(scope, hm.name))
            if item is None or item.missing_since is not None:
                continue
            if historical:
                history.setdefault(item.target, []).append(rec)
            else:
                self.feed(item, rec)
        for tag_name, recs in history.items():
            self.spawn(self._history(tag_name, recs))

    def sp_death(self, node: EdgeNodeState, device: str | None) -> None:
        def hit(scope: Scope) -> bool:
            # an NDEATH also ends every device of the node
            return scope[:2] == (node.group, node.node) and (device is None or scope[2] == device)

        for scope in [s for s in self._status if hit(s)]:
            self._set_online(scope, False)
        for item in self.items.values():
            if hit(item.data):
                self.mark_tag(item.target, Quality.UNCERTAIN, "UncertainLastUsableValue")

    # -- births -------------------------------------------------------------------------------------------------

    async def _birth(self, node: EdgeNodeState, device: str | None, metrics: list[HostMetric]) -> None:
        scope: Scope = (node.group, node.node, device)
        found: dict[str, tuple[Scope, HostMetric]] = {}
        for hm in metrics:
            if hm.name.startswith(CONTROL_PREFIXES) and not self.options.get("include_control"):
                continue
            key = self.key_of(scope, hm.name)
            if not selected(key, self.source.get("include"), self.source.get("exclude")):
                continue
            if hm.definition.tag_datatype is None:
                self.warn("unsupported_type", f"metric type {hm.definition.datatype} is not supported", key)
                continue
            found[key] = (scope, hm)
        if not found and not any(i.data == scope for i in self.items.values()):
            return
        await self._ensure_status(scope)
        await self.reconcile(found, scope=lambda k: self.items[k].data == scope)
        for key, (_, hm) in found.items():
            item = self.items.get(key)
            if item is not None:
                self.feed(item, hm.record)
        last = node.last_birth if device is None else node.devices[device].last_birth
        self._set_online(scope, True, last)
        self._health()

    def _tag_spec(self, key: str, hm: HostMetric) -> dict[str, Any]:
        props = hm.definition.properties or {}
        unit_prop = self.options.get("eng_unit_property", "engUnit")
        spec: dict[str, Any] = {
            "datatype": hm.definition.tag_datatype,
            "access": "readwrite" if self.write_allowed(key) and not props.get("readOnly") else "read",
            "description": props.get("description") if isinstance(props.get("description"), str) else None,
            "unit": props.get(unit_prop) if isinstance(props.get(unit_prop), str) else None,
        }
        lo, hi = props.get("engLow"), props.get("engHigh")
        if isinstance(lo, (int, float)) and isinstance(hi, (int, float)) and not isinstance(lo, bool):
            spec["eu_range"] = {"low": lo, "high": hi}
        return {k: v for k, v in spec.items() if v is not None}

    def _meta(self, hm: HostMetric, spec: dict[str, Any]) -> dict[str, Any]:
        unit_prop = self.options.get("eng_unit_property", "engUnit")
        others = {k: v for k, v in (hm.definition.properties or {}).items()
                  if k not in MAPPED_PROPERTIES and k != unit_prop}
        meta = {"sparkplug_type": hm.definition.datatype, "alias": hm.definition.alias, **spec}
        if others:
            meta["properties"] = others
        return meta

    async def add_item(self, key: str, spec_in: tuple[Scope, HostMetric]) -> Item | None:
        scope, hm = spec_in
        mapped = self.mapper.assign(key, self._segments(scope, hm.name))
        spec = self._tag_spec(key, hm)
        if len(mapped.display) == mapped.name.count("/") + 1:
            spec["display_path"] = mapped.display
        tag = await self.ensure_tag(mapped.name, spec)
        if tag.datatype != spec["datatype"] or self._spec_differs(tag, spec):
            tag = await self.hub.tags.replace(tag.name, spec)
        return Item(key, tag.name, self._meta(hm, spec), data=scope)

    @staticmethod
    def _spec_differs(tag: Any, spec: dict[str, Any]) -> bool:
        return (tag.access != spec.get("access", "readwrite") or tag.unit != spec.get("unit")
                or tag.description != spec.get("description") or tag.eu_range != (
                    {k: float(v) for k, v in spec["eu_range"].items()} if spec.get("eu_range") else None))

    async def update_item(self, item: Item, spec_in: tuple[Scope, HostMetric]) -> None:
        """A re-BIRTH: carry over a changed datatype or properties."""
        hm = spec_in[1]
        tag = self.hub.tags.find(item.target)
        spec = self._tag_spec(item.key, hm)
        if tag is not None and (tag.datatype != spec["datatype"] or self._spec_differs(tag, spec)):
            if tag.display_path:
                spec["display_path"] = tag.display_path
            await self.hub.tags.replace(tag.name, spec)
        item.meta = self._meta(hm, spec)

    async def mark_missing(self, item: Item) -> None:
        self.mark_tag(item.target, Quality.BAD, "BadNodeIdUnknown")

    async def remove_item(self, item: Item) -> None:
        if self.hub.tags.find(item.target) is not None:
            with contextlib.suppress(Exception):
                await self.hub.tags.delete(item.target)

    # -- status nodes ---------------------------------------------------------------------------------------------

    async def _ensure_status(self, scope: Scope) -> None:
        if scope in self._status:
            return
        folder = self._segments(scope, None)
        base = self.key_of(scope, "")
        names = []
        for leaf, dt in (("_Online", "bool"), ("_LastBirth", "datetime")):
            mapped = self.mapper.assign(f"{base}#{leaf}", [*folder, leaf])
            spec: dict[str, Any] = {"datatype": dt, "access": "read",
                                    "description": f"Sparkplug {'device' if scope[2] else 'edge node'} "
                                                   f"{'online state' if leaf == '_Online' else 'time of the last BIRTH'}"}
            if len(mapped.display) == mapped.name.count("/") + 1:
                spec["display_path"] = mapped.display
            await self.ensure_tag(mapped.name, spec)
            names.append(mapped.name)
        self._status[scope] = (names[0], names[1])
        group, node, _ = scope
        await self.add_hub_method(
            names[0].rpartition("/")[0], "Rebirth", lambda _values: self._rebirth(group, node),
            description=f"Sends an NCMD Node Control/Rebirth to edge node {group}/{node}")

    async def _rebirth(self, group: str, node: str) -> list[Any]:
        host = self._host
        if host is None:
            raise MethodFailed("BadNotConnected", "the sparkplug connector is not running")
        try:
            await host.command(group, node, None, codec.REBIRTH_METRIC, True)
        except HubError as exc:
            raise MethodFailed("BadNotConnected", exc.message) from None
        except Exception as exc:  # noqa: BLE001
            raise MethodFailed("BadCommunicationError", str(exc)) from None
        return []

    def _set_online(self, scope: Scope, online: bool, last_birth: Any = None) -> None:
        names = self._status.get(scope)
        if names is None:
            return
        with contextlib.suppress(HubError):
            self.write_tag(names[0], ValueRecord(online).stamped())
            if last_birth is not None:
                self.write_tag(names[1], ValueRecord(last_birth).stamped())

    # -- data -------------------------------------------------------------------------------------------------------

    async def forward(self, item: Item, rec: ValueRecord) -> None:
        if self.hub.tags.find(item.target) is None:
            return
        self.write_tag(item.target, rec if rec.status_detail != "stale" else
                       ValueRecord(rec.value, Quality.UNCERTAIN, source_ts=rec.source_ts,
                                   status_detail="UncertainLastUsableValue").stamped())

    async def _history(self, tag_name: str, recs: list[ValueRecord]) -> None:
        tag = self.hub.tags.find(tag_name)
        local = getattr(self.hub, "local", None)
        if tag is None or local is None:
            self.dropped += len(recs)
            return
        try:
            await local.history_insert(tag, recs)
        except Exception as exc:  # noqa: BLE001
            self.dropped += len(recs)
            msg = exc.message if isinstance(exc, HubError) else str(exc)
            if not self.warnings or self.warnings[-1].get("code") != "history_failed":
                self.warn("history_failed", f"historical values for '{tag_name}' dropped: {msg}", tag_name)

    # -- write-back --------------------------------------------------------------------------------------------------

    async def deliver_write(self, item: Item, rec: ValueRecord) -> None:
        host = self._host
        if host is None:
            raise HubError("target_offline", "the sparkplug connector is not running", 503)
        group, node, device = item.data
        name = item.key[len(self.key_of(item.data, "")) + 1:]
        try:
            await host.command(group, node, device, name, rec.value)
        except KeyError:
            raise HubError("write_failed", f"metric {name} is no longer defined", 409) from None
        if name == codec.REBIRTH_METRIC:
            # a control write is a trigger, not a value: show the last value again
            self.spawn(self._restore(item, item.target))
