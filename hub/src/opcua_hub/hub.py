"""The hub: wires connectors, tags, routes, the local server and persistence together."""

from __future__ import annotations

import logging
from typing import Any

from .bridges.manager import BridgeManager
from .config import HubConfig
from .connectors.registry import KindRegistry
from .connectors.runtime import ACTIVE_STATES, ConnectorInstance, ConnectorManager
from .errors import HubError
from .events import EventBus
from .local import LocalServer
from .routing import RouteManager
from .state import KINDS, StateStore, load_state, merge
from .tags import Tag, TagRegistry
from .values import ValueRecord

log = logging.getLogger(__name__)

BUILTIN_LOCAL_ID = "local"


class Hub:
    def __init__(self, cfg: HubConfig, kinds: KindRegistry | None = None, connect_local: bool = True):
        self.cfg = cfg
        self.events = EventBus()
        if kinds is None:
            kinds = KindRegistry()
            kinds.load_entry_points()
        self.kinds = kinds
        self.connectors = ConnectorManager(kinds, self.events)
        self.tags = TagRegistry()
        self.routes = RouteManager(self.tags, self.connectors)
        self.bridges = BridgeManager(self)
        self.local = LocalServer(cfg.server, self.tags, historizing=cfg.historizing) if connect_local else None
        self.store = StateStore(cfg.state_file, cfg.persist, self.snapshot)
        self._edited: dict[str, set[str]] = {k: set() for k in KINDS}
        self._deleted: dict[str, set[str]] = {k: set() for k in KINDS}
        self.tags.on_value(self._publish_tag)

    # -- startup / shutdown ---------------------------------------------------------

    async def start(self) -> None:
        state = load_state(self.cfg.state_file if self.cfg.persist else None)
        config_items = {"tags": self.cfg.tags, "connectors": self.cfg.connectors, "routes": self.cfg.routes,
                        "bridges": self.cfg.bridges}
        for kind in KINDS:
            key = "name" if kind == "tags" else "id"
            self._deleted[kind] = set(state["deleted"][kind])
            declared = {c.get(key) for c in config_items[kind]}
            # config objects that also appear in the state file were edited through the API
            self._edited[kind] = {s.get(key) for s in state[kind]} & declared

        self.connectors.stores.update({k: dict(v) for k, v in (state["extra"].get("connector_state") or {}).items()})
        self.connectors.store_changed = self.store.changed
        self.bridges.stores.update({k: dict(v) for k, v in (state["extra"].get("bridge_state") or {}).items()})
        self.bridges.store_changed = self.store.changed
        if self.local:
            self.local.start()
        self._add_builtin_local()
        creators = {
            "tags": lambda s, o: self.tags.create(s, origin=o),
            "connectors": lambda s, o: self.connectors.create(s, origin=o),
            "routes": lambda s, o: self.routes.create(s, origin=o),
            "bridges": lambda s, o: self.bridges.create(s, origin=o),
        }
        for kind in ("tags", "connectors", "routes", "bridges"):  # routes and bridges need connectors
            key = "name" if kind == "tags" else "id"
            for spec, origin in merge(config_items[kind], state[kind], state["deleted"][kind], key):
                try:
                    await creators[kind](spec, origin)
                except HubError as exc:
                    log.error("cannot load %s %r (%s): %s %s", kind[:-1], spec.get(key), origin,
                              exc.message, exc.errors or "")

    def _add_builtin_local(self) -> None:
        try:
            kind_cls = self.kinds.get("opcua")
        except HubError:
            return
        s = self.cfg.server
        config: dict[str, Any] = {
            "endpoint_url": s.endpoint,
            "security_policy": s.security_policy,
            "security_mode": s.security_mode,
            "auth": {"type": "username", "username": s.user, "password": s.password} if s.user else {"type": "anonymous"},
            "application_uri": s.application_uri,
            # The same server the projection talks to, named in the hub's own config.
            "trust_server_cert": True,
            # Same host: a short interval keeps bridge chains through the local server fast.
            "publishing_interval_ms": 100,
        }
        if s.client_cert and s.client_key:
            config["client_certificate"] = s.client_cert
            config["client_private_key"] = s.client_key
        inst = ConnectorInstance(BUILTIN_LOCAL_ID, kind_cls, config, origin="builtin",
                                 description="The local OPC UA server")
        self.connectors.add_builtin(inst)
        inst.start()

    async def stop(self) -> None:
        await self.store.flush()
        await self.bridges.stop_all()
        await self.routes.stop_all()
        await self.connectors.stop_all()
        if self.local:
            await self.local.stop()

    # -- events ---------------------------------------------------------------------

    def _publish_tag(self, tag: Tag, rec: ValueRecord) -> None:
        self.events.publish({"type": "tag", "data": {"name": tag.name, **rec.to_json()}})

    # -- persistence ------------------------------------------------------------------

    def snapshot(self) -> dict[str, Any]:
        def keep(kind: str, key: str, origin: str) -> bool:
            return origin == "api" or (origin == "config" and key in self._edited[kind])

        return {
            "version": 1,
            "connectors": [
                {"id": c.id, "kind": c.kind, "enabled": c.enabled, "description": c.description, "config": c.config}
                for c in self.connectors.all() if keep("connectors", c.id, c.origin)
            ],
            "tags": [t.spec() for t in self.tags.all() if keep("tags", t.name, t.origin)],
            "routes": [{**r.spec, "enabled": r.enabled} for r in self.routes.all() if keep("routes", r.id, r.origin)],
            "bridges": [{**b.spec, "enabled": b.enabled} for b in self.bridges.all() if keep("bridges", b.id, b.origin)],
            "deleted": {k: sorted(v) for k, v in self._deleted.items()},
            "extra": {"connector_state": {k: v for k, v in self.connectors.stores.items() if v},
                      "bridge_state": {k: v for k, v in self.bridges.stores.items() if any(v.values())}},
        }

    def _changed(self, kind: str, key: str, origin: str) -> None:
        if origin == "config":
            self._edited[kind].add(key)
        self.store.changed()

    def _check_deletable(self, kind: str, origin: str, what: str) -> None:
        if origin == "builtin":
            raise HubError("builtin", f"{what} is built in and cannot be deleted", 409)
        if origin == "config" and not self.cfg.persist:
            raise HubError("declared_in_config",
                           f"{what} is declared in the config file; remove it there (or enable hub.persist)", 409)
        if origin.startswith(("bridge:", "route:")) and kind != "tags":
            raise HubError("managed", f"{what} is managed by {origin}", 409)

    def _record_delete(self, kind: str, key: str, origin: str) -> None:
        self._edited[kind].discard(key)
        if origin == "config":
            self._deleted[kind].add(key)
        self.store.changed()

    # -- connectors ---------------------------------------------------------------------

    async def create_connector(self, spec: dict[str, Any]) -> ConnectorInstance:
        inst = await self.connectors.create(spec, origin="api")
        self.store.changed()
        return inst

    def _check_editable_connector(self, inst: ConnectorInstance) -> None:
        if inst.origin == "builtin":
            raise HubError("builtin", f"connector '{inst.id}' is built in and cannot be changed", 409)

    async def replace_connector(self, cid: str, spec: dict[str, Any]) -> ConnectorInstance:
        self._check_editable_connector(self.connectors.get(cid))
        inst = await self.connectors.replace(cid, spec)
        self._changed("connectors", cid, inst.origin)
        return inst

    async def patch_connector(self, cid: str, patch: dict[str, Any]) -> ConnectorInstance:
        self._check_editable_connector(self.connectors.get(cid))
        inst = await self.connectors.patch(cid, patch)
        self._changed("connectors", cid, inst.origin)
        return inst

    async def set_connector_enabled(self, cid: str, enabled: bool) -> ConnectorInstance:
        inst = await self.connectors.set_enabled(cid, enabled)
        if inst.origin != "builtin":
            self._changed("connectors", cid, inst.origin)
        return inst

    async def delete_connector(self, cid: str, cascade: bool = False) -> None:
        inst = self.connectors.get(cid)
        self._check_deletable("connectors", inst.origin, f"connector '{cid}'")
        users = self.routes.using_connector(cid)
        bridges = self.bridges.using_connector(cid)
        if (users or bridges) and not cascade:
            raise HubError("in_use", f"connector '{cid}' is used by routes or bridges", 409,
                           extra={"routes": [r.id for r in users], "bridges": [b.id for b in bridges]})
        for b in bridges:
            await self.delete_bridge(b.id, force=True)
        for r in users:
            await self.delete_route(r.id, force=True)
        await self.connectors.delete(cid)
        self._record_delete("connectors", cid, inst.origin)

    # -- tags ---------------------------------------------------------------------------

    async def create_tag(self, spec: dict[str, Any]) -> Tag:
        tag = await self.tags.create(spec, origin="api")
        self.store.changed()
        return tag

    def _check_tag_editable(self, tag: Tag) -> None:
        if tag.origin.startswith("bridge:"):
            raise HubError("managed_by_bridge", f"tag '{tag.name}' is managed by {tag.origin}", 409)

    async def replace_tag(self, name: str, spec: dict[str, Any]) -> Tag:
        self._check_tag_editable(self.tags.get(name))
        tag = await self.tags.replace(name, spec)
        self._changed("tags", name, tag.origin)
        return tag

    async def delete_tag(self, name: str) -> None:
        tag = self.tags.get(name)
        self._check_tag_editable(tag)
        self._check_deletable("tags", tag.origin, f"tag '{name}'")
        await self.tags.delete(name)
        self._record_delete("tags", name, tag.origin)

    # -- routes ---------------------------------------------------------------------------

    async def create_route(self, spec: dict[str, Any]):
        route = await self.routes.create(spec, origin="api")
        self.store.changed()
        return route

    async def replace_route(self, rid: str, spec: dict[str, Any]):
        route = await self.routes.replace(rid, spec)
        self._changed("routes", rid, route.origin)
        return route

    async def delete_route(self, rid: str, force: bool = False) -> None:
        route = self.routes.get(rid)
        if not force:
            self._check_deletable("routes", route.origin, f"route '{rid}'")
        await self.routes.delete(rid)
        self._record_delete("routes", rid, route.origin)

    # -- bridges ----------------------------------------------------------------------------

    async def create_bridge(self, spec: dict[str, Any]):
        bridge = await self.bridges.create(spec, origin="api")
        self.store.changed()
        return bridge

    async def replace_bridge(self, bid: str, spec: dict[str, Any]):
        bridge = await self.bridges.replace(bid, spec)
        self._changed("bridges", bid, bridge.origin)
        return bridge

    async def delete_bridge(self, bid: str, force: bool = False) -> None:
        bridge = self.bridges.get(bid)
        if not force:
            self._check_deletable("bridges", bridge.origin, f"bridge '{bid}'")
        await self.bridges.delete(bid)
        self._record_delete("bridges", bid, bridge.origin)

    # -- health -----------------------------------------------------------------------------

    def readiness(self) -> tuple[bool, list[dict[str, Any]]]:
        failing: list[dict[str, Any]] = []
        if self.local is not None and not self.local.connected:
            failing.append({"component": "local_server", "error": self.local.last_error})
        for c in self.connectors.all():
            if c.enabled and c.state not in ACTIVE_STATES:
                failing.append({"component": f"connector:{c.id}", "state": c.state.value,
                                "error": (c.last_error or {}).get("message")})
        for b in self.bridges.all():
            if b.enabled and b.state.value == "failed":
                failing.append({"component": f"bridge:{b.id}", "state": "failed", "error": b.reason})
        return not failing, failing
