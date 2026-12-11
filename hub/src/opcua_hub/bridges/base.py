"""The bridge runtime shared by every bridge type (spec ``bridges/common``, design D1).

A bridge holds a *selector* (its ``scan`` or its event-driven discovery), a
name mapper, and one internal pipeline per item. Subclasses implement the
protocol-specific parts:

- ``setup`` / ``teardown``: subscriptions and sessions;
- ``scan``: the current source selection for rescanning bridges (``None`` for
  event-driven ones, which call :meth:`Bridge.reconcile` themselves);
- ``add_item`` / ``remove_item`` / ``mark_missing``: create, delete and mark
  target items;
- ``deliver_write``: write-back in the reverse direction (bridges into OPC UA).
"""

from __future__ import annotations

import asyncio
import contextlib
import logging
import time
from collections import deque
from dataclasses import dataclass, field
from enum import StrEnum
from typing import TYPE_CHECKING, Any, ClassVar

from ..connectors.runtime import ACTIVE_STATES, ConnectorInstance
from ..errors import HubError
from ..tags import Tag
from ..values import Quality, ValueRecord, format_ts, utcnow
from .naming import NameMapper, glob_match, placeholders

if TYPE_CHECKING:
    from ..hub import Hub

log = logging.getLogger(__name__)

MAX_WARNINGS = 20
QUEUE_SIZE = 10000


class BridgeState(StrEnum):
    STARTING = "starting"
    RUNNING = "running"
    DEGRADED = "degraded"
    STOPPED = "stopped"
    FAILED = "failed"


def invalid_bridge(message: str, pointer: str = "") -> HubError:
    return HubError("invalid_bridge", message, 422,
                    [{"pointer": pointer, "message": message}] if pointer else [])


def check_template(template: str, allowed: set[str], pointer: str) -> None:
    unknown = placeholders(template) - allowed
    if unknown:
        raise invalid_bridge(f"unknown placeholder(s) {', '.join(sorted('{' + u + '}' for u in unknown))}; "
                             f"available: {', '.join(sorted('{' + a + '}' for a in allowed))}", pointer)


@dataclass
class Item:
    """One mirrored source item."""

    key: str  # source name: browse path, topic, group/node[/device]:metric
    target: str  # target name: topic, tag name or metric name
    meta: dict[str, Any] = field(default_factory=dict)
    missing_since: float | None = None
    forwarded: int = 0
    last: ValueRecord | None = None  # last value forwarded from the source
    data: Any = None  # bridge-specific runtime data

    def to_json(self) -> dict[str, Any]:
        return {
            "source": self.key,
            "target": self.target,
            "state": "missing" if self.missing_since is not None else "active",
            "forwarded": self.forwarded,
            "last": self.last.to_json() if self.last else None,
            "$meta": self.meta,
        }


class Bridge:
    type: ClassVar[str]
    #: ``(connector kinds, roles)`` allowed for source/target; roles apply to sparkplug.
    source_kinds: ClassVar[tuple[str, ...]] = ()
    target_kinds: ClassVar[tuple[str, ...]] = ()
    #: Whether the bridge creates tags (bridges into OPC UA).
    owns_tags: ClassVar[bool] = False
    sanitize: ClassVar[str] = "tag"

    def __init__(self, hub: Hub, spec: dict[str, Any], origin: str = "api"):
        self.hub = hub
        self.spec = spec
        self.id: str = spec["id"]
        self.origin = origin
        self.enabled: bool = spec.get("enabled", True)
        self.state = BridgeState.STOPPED
        self.since = utcnow()
        self.reason: str | None = None
        self.items: dict[str, Item] = {}
        self.store: dict[str, Any] = hub.bridges.stores.setdefault(self.id, {}) if hasattr(hub, "bridges") else {}
        self.mapper = NameMapper(self.sanitize, self.store.setdefault("names", {}),
                                 lambda: hub.bridges.store_changed() if hasattr(hub, "bridges") else None)
        self.items_skipped = 0
        self._skipped: set[str] = set()
        self.forwarded = 0
        self.dropped = 0
        self.writes_forwarded = 0
        self.writes_rejected = 0
        self.events_dropped = 0
        self.last_rescan: str | None = None
        self.warnings: deque[dict[str, Any]] = deque(maxlen=MAX_WARNINGS)
        self._task: asyncio.Task[None] | None = None
        self._tasks: set[asyncio.Task[Any]] = set()
        self._resync = asyncio.Event()
        self._queue: asyncio.Queue[tuple[Item, ValueRecord]] | None = None
        self._held: dict[str, asyncio.TimerHandle] = {}
        self._last_sent: dict[str, tuple[float, Any]] = {}
        self._hub_methods: set[str] = set()

    # -- config helpers ---------------------------------------------------------------------

    @property
    def source(self) -> dict[str, Any]:
        return self.spec.get("source") or {}

    @property
    def target(self) -> dict[str, Any]:
        return self.spec.get("target") or {}

    @property
    def options(self) -> dict[str, Any]:
        return self.spec.get("options") or {}

    @property
    def write_back(self) -> dict[str, Any]:
        return self.options.get("write_back") or {}

    @property
    def origin_tag(self) -> str:
        return f"bridge:{self.id}"

    def write_allowed(self, key: str) -> bool:
        wb = self.write_back
        return bool(wb.get("enabled")) and glob_match(wb.get("allow"), key)

    def connector_ids(self) -> list[str]:
        out = [self.source.get("connector")]
        if self.target.get("connector"):
            out.append(self.target["connector"])
        return [c for c in out if c]

    def connector(self, cid: str) -> ConnectorInstance:
        return self.hub.connectors.get(cid)

    @classmethod
    def validate(cls, spec: dict[str, Any], hub: Hub) -> None:
        """Type-specific checks (connector kinds and roles, placeholders...)."""
        src = (spec.get("source") or {}).get("connector")
        cls._check_connector(hub, src, cls.source_kinds, "/source/connector")
        if cls.target_kinds:
            tgt = (spec.get("target") or {}).get("connector")
            cls._check_connector(hub, tgt, cls.target_kinds, "/target/connector")

    @staticmethod
    def _check_connector(hub: Hub, cid: Any, kinds: tuple[str, ...], pointer: str,
                         roles: tuple[str, ...] | None = None) -> ConnectorInstance:
        if not isinstance(cid, str) or cid not in hub.connectors:
            raise invalid_bridge(f"unknown connector {cid!r}", pointer)
        inst = hub.connectors.get(cid)
        if inst.kind not in kinds:
            raise invalid_bridge(f"connector '{cid}' is a '{inst.kind}' connector; this bridge needs "
                                 f"{' or '.join(kinds)}", pointer)
        if roles and inst.config.get("role") not in roles:
            raise invalid_bridge(f"connector '{cid}' has role '{inst.config.get('role')}'; this bridge needs "
                                 f"{' or '.join(roles)}", pointer)
        return inst

    # -- status ---------------------------------------------------------------------------------

    def status(self) -> dict[str, Any]:
        return {
            "id": self.id,
            "state": self.state.value,
            "since": format_ts(self.since),
            "reason": self.reason,
            "items": len(self.items),
            "items_skipped": self.items_skipped,
            "forwarded": self.forwarded,
            "dropped": self.dropped,
            "writes_forwarded": self.writes_forwarded,
            "writes_rejected": self.writes_rejected,
            "events_dropped": self.events_dropped,
            "last_rescan": self.last_rescan,
            "warnings": list(self.warnings),
        }

    def to_json(self) -> dict[str, Any]:
        out = {k: v for k, v in self.spec.items()}
        out.update({"id": self.id, "enabled": self.enabled, "origin": self.origin})
        out.update(self.status())
        return out

    def _set_state(self, state: BridgeState, reason: str | None = None) -> None:
        changed = state != self.state or reason != self.reason
        self.state, self.reason = state, reason
        if changed:
            self.since = utcnow()
            log.info("bridge %s -> %s%s", self.id, state.value, f" ({reason})" if reason else "")
            self.hub.events.publish({"type": "bridge", "data": self.status()})

    def warn(self, code: str, message: str, item: str | None = None) -> None:
        w = {"code": code, "message": message, "ts": format_ts(utcnow())}
        if item is not None:
            w["item"] = item
        self.warnings.append(w)
        log.warning("bridge %s: %s: %s", self.id, code, message)
        self.hub.events.publish({"type": "bridge", "data": {**self.status(), "warning": w}})

    def _health(self) -> None:
        """Recompute running/degraded from connectors, limits and subclass reasons."""
        if self.state in (BridgeState.STOPPED, BridgeState.FAILED):
            return
        down = [c for c in self.connector_ids() if c in self.hub.connectors
                and self.hub.connectors.get(c).state not in ACTIVE_STATES]
        if down:
            self._set_state(BridgeState.DEGRADED, f"connector {', '.join(down)} not running")
        elif self.items_skipped:
            self._set_state(BridgeState.DEGRADED, f"max_items reached ({self.items_skipped} skipped)")
        elif (r := self.degraded_reason()) is not None:
            self._set_state(BridgeState.DEGRADED, r)
        elif self.state != BridgeState.STARTING:
            self._set_state(BridgeState.RUNNING)

    def degraded_reason(self) -> str | None:
        return None

    # -- lifecycle --------------------------------------------------------------------------------

    def spawn(self, coro: Any) -> asyncio.Task[Any]:
        t = asyncio.ensure_future(coro)
        self._tasks.add(t)
        t.add_done_callback(self._tasks.discard)
        return t

    def start(self) -> None:
        if self._task and not self._task.done():
            return
        self._task = asyncio.create_task(self._main(), name=f"bridge:{self.id}")

    async def stop(self) -> None:
        task, self._task = self._task, None
        if task:
            task.cancel()
            with contextlib.suppress(asyncio.CancelledError, Exception):
                await task
        for t in list(self._tasks):
            t.cancel()
        for h in self._held.values():
            h.cancel()
        self._held.clear()
        self._queue = None
        with contextlib.suppress(Exception):
            await self.teardown()
        await self.remove_hub_methods()
        self._set_state(BridgeState.STOPPED)

    # -- hub methods (server/hub-methods) -------------------------------------------------------------

    async def add_hub_method(self, folder: str, name: str, handler: Any, inputs: list[tuple[str, str]] | None = None,
                             outputs: list[tuple[str, str]] | None = None, description: str = "") -> bool:
        """Create a method on the local server that runs ``handler``; removed when the bridge stops."""
        local = getattr(self.hub, "local", None)
        if local is None:
            return False
        from ..local import HubMethod

        m = HubMethod(folder, name, handler, list(inputs or []), list(outputs or []), description, self.origin_tag)
        await local.add_method(m)
        self._hub_methods.add(m.key)
        return True

    async def remove_hub_methods(self) -> None:
        local = getattr(self.hub, "local", None)
        keys, self._hub_methods = self._hub_methods, set()
        for key in keys:
            if local is not None:
                with contextlib.suppress(Exception):
                    await local.remove_method(key)

    async def destroy(self) -> None:
        """Stop and remove everything the bridge created (its tags, for bridges into OPC UA)."""
        await self.stop()
        for item in list(self.items.values()):
            with contextlib.suppress(Exception):
                await self.remove_item(item)
        self.items.clear()
        if self.owns_tags:
            for tag in [t for t in self.hub.tags.all() if t.origin == self.origin_tag]:
                with contextlib.suppress(Exception):
                    await self.hub.tags.delete(tag.name)

    def request_resync(self) -> None:
        self._resync.set()

    async def _wait_connectors(self) -> None:
        while True:
            down = [c for c in self.connector_ids() if self.hub.connectors.get(c).state not in ACTIVE_STATES]
            if not down:
                return
            self._set_state(BridgeState.STARTING, f"waiting for connector {', '.join(down)}")
            await asyncio.sleep(0.2)

    async def _main(self) -> None:
        self._set_state(BridgeState.STARTING)
        watch: asyncio.Task[None] | None = None
        try:
            await self._wait_connectors()
            self._queue = asyncio.Queue(QUEUE_SIZE)
            self.spawn(self._worker())
            await self.setup()
            self._set_state(BridgeState.RUNNING)
            watch = self.spawn(self._watch())
            interval = self.options.get("rescan_interval_s", 300)
            while True:
                self._resync.clear()
                await self.rescan()
                self._health()
                timeout = interval if interval and self.scans else None
                grace = self.options.get("remove_grace_s", 60)
                if any(i.missing_since is not None for i in self.items.values()):
                    timeout = min(timeout or grace, max(grace / 4, 0.05))
                with contextlib.suppress(TimeoutError):
                    await asyncio.wait_for(self._resync.wait(), timeout)
        except asyncio.CancelledError:
            raise
        except Exception as exc:  # noqa: BLE001
            log.exception("bridge %s failed", self.id)
            self.warn("failed", f"{type(exc).__name__}: {exc}")
            self._set_state(BridgeState.FAILED, str(exc))
        finally:
            if watch is not None:
                watch.cancel()

    async def _watch(self) -> None:
        """Follow connector states: degraded while one is down, ``connectors_changed`` on recovery."""
        was_ok = True
        while True:
            await asyncio.sleep(0.2)
            ok = all(self.hub.connectors.get(c).state in ACTIVE_STATES
                     for c in self.connector_ids() if c in self.hub.connectors)
            if ok != was_ok:
                was_ok = ok
                try:
                    await self.connectors_changed(ok)
                except Exception as exc:  # noqa: BLE001
                    self.warn("connector_change", str(exc))
                if ok:
                    self.request_resync()
            self._health()

    # -- discovery ------------------------------------------------------------------------------------

    #: Whether ``scan`` enumerates the source (rescanning bridges).
    scans: ClassVar[bool] = False

    async def rescan(self) -> None:
        found = await self.scan()
        self.last_rescan = format_ts(utcnow())
        if found is not None:
            await self.reconcile(found)
        else:
            await self.expire()

    async def reconcile(self, found: dict[str, Any], scope: Any = None) -> None:
        """Add new items, update known ones and start the removal grace for vanished ones.

        ``scope(key)`` limits which existing items the diff applies to (e.g. one Sparkplug
        device for a DBIRTH); ``None`` means all items.
        """
        for key in sorted(found):
            spec = found[key]
            item = self.items.get(key)
            if item is None:
                await self.admit(key, spec)
            else:
                if item.missing_since is not None:
                    item.missing_since = None
                    await self.restored_item(item, spec)
                await self.update_item(item, spec)
        for key, item in list(self.items.items()):
            if key in found or (scope is not None and not scope(key)):
                continue
            if item.missing_since is None:
                item.missing_since = time.monotonic()
                await self.mark_missing(item)
                if not self.scans:
                    self.request_resync()  # wake the main loop so the removal grace is timed
        if scope is None:  # a full scan: forget skipped items that are gone
            self._skipped &= set(found)
            self.items_skipped = len(self._skipped)
        await self.expire()

    async def admit(self, key: str, spec: Any) -> Item | None:
        """Create the item for ``key`` unless ``max_items`` is reached."""
        if key in self.items:
            return self.items[key]
        if len(self.items) >= self.options.get("max_items", 10000):
            if key not in self._skipped:
                self._skipped.add(key)
                self.items_skipped = len(self._skipped)
                if self.items_skipped == 1:
                    self.warn("max_items", f"max_items ({self.options.get('max_items', 10000)}) reached; "
                                           "further items are skipped", key)
                self._health()
            return None
        try:
            item = await self.add_item(key, spec)
        except HubError as exc:
            self.warn("item_failed", exc.message, key)
            return None
        except Exception as exc:  # noqa: BLE001
            self.warn("item_failed", f"{type(exc).__name__}: {exc}", key)
            return None
        if item is None:
            return None
        self.items[key] = item
        if key in self._skipped:
            self._skipped.discard(key)
            self.items_skipped = len(self._skipped)
        for src, name in self.mapper.collisions:
            if src == key:
                self.warn("name_collision", f"'{key}' maps to a name already in use; using '{name}'", key)
        return item

    async def expire(self) -> None:
        grace = self.options.get("remove_grace_s", 60)
        now = time.monotonic()
        for key, item in list(self.items.items()):
            if item.missing_since is not None and now - item.missing_since >= grace:
                await self.remove_item(item)
                self.items.pop(key, None)
                self.mapper.release(key)
                if self._skipped:
                    self.request_resync()  # room for an item skipped by max_items

    # -- data pipeline ----------------------------------------------------------------------------------

    def feed(self, item: Item, rec: ValueRecord) -> None:
        """Queue a source value of ``item`` for :meth:`forward` (latest wins when full)."""
        q = self._queue
        if q is None:
            return
        if q.full():
            with contextlib.suppress(asyncio.QueueEmpty):
                q.get_nowait()
            self.dropped += 1
        q.put_nowait((item, rec))

    def _passes_deadband(self, key: str, rec: ValueRecord) -> bool:
        db = self.options.get("deadband")
        last = self._last_sent.get(key)
        if not db or last is None or rec.quality != Quality.GOOD:
            return True
        prev, value = last[1], rec.value
        if (isinstance(value, bool) or isinstance(prev, bool) or not isinstance(value, (int, float))
                or not isinstance(prev, (int, float))):
            return value != prev
        diff = abs(value - prev)
        if "absolute" in db:
            return diff >= db["absolute"]
        return diff >= abs(prev) * db["percent"] / 100

    async def _worker(self) -> None:
        assert self._queue is not None
        q = self._queue
        while True:
            item, rec = await q.get()
            if self.items.get(item.key) is not item:
                continue  # removed meanwhile
            if not self._passes_deadband(item.key, rec):
                continue
            mi = (self.options.get("min_interval_ms") or 0) / 1000
            last = self._last_sent.get(item.key)
            now = time.monotonic()
            if mi and last is not None and now - last[0] < mi:
                held = self._held.pop(item.key, None)
                if held is not None:
                    held.cancel()
                    self.dropped += 1
                delay = mi - (now - last[0])
                self._held[item.key] = asyncio.get_running_loop().call_later(
                    delay, lambda i=item, r=rec: (self._held.pop(i.key, None), self.spawn(self._send(i, r))))
                continue
            await self._send(item, rec)

    async def _send(self, item: Item, rec: ValueRecord) -> None:
        self._last_sent[item.key] = (time.monotonic(), rec.value)
        try:
            await self.forward(item, rec)
        except Exception as exc:  # noqa: BLE001
            self.dropped += 1
            msg = exc.message if isinstance(exc, HubError) else (str(exc) or type(exc).__name__)
            if not self.warnings or self.warnings[-1].get("code") != "forward_failed":
                self.warn("forward_failed", msg, item.key)
            return
        item.last = rec
        item.forwarded += 1
        self.forwarded += 1

    async def forward(self, item: Item, rec: ValueRecord) -> None:
        """Deliver one source value to the target (hook)."""
        raise NotImplementedError

    # -- tag helpers for bridges into OPC UA ---------------------------------------------------------------

    async def ensure_tag(self, name: str, spec: dict[str, Any]) -> Tag:
        """Create (or adopt after restart) a bridge-owned tag; refuses tags owned by others."""
        existing = self.hub.tags.find(name)
        if existing is not None:
            if existing.origin != self.origin_tag:
                raise HubError("name_conflict", f"tag '{name}' exists and is not owned by this bridge", 409)
            return existing
        return await self.hub.tags.create({**spec, "name": name}, origin=self.origin_tag)

    def write_tag(self, name: str, rec: ValueRecord) -> None:
        self.hub.tags.write(name, rec.with_origin(self.origin_tag))

    def mark_tag(self, name: str, quality: Quality, detail: str) -> None:
        tag = self.hub.tags.find(name)
        if tag is None:
            return
        cur = tag.current
        self.hub.tags.write(name, ValueRecord(cur.value, quality, source_ts=cur.source_ts,
                                              status_detail=detail, origin=self.origin_tag).stamped())

    # -- write-back (bridges into OPC UA, design D5) --------------------------------------------------------

    def tag_written(self, tag: Tag, rec: ValueRecord) -> None:
        """A bridge-owned tag got a value from elsewhere (an OPC UA client, the API or a route)."""
        if rec.origin == self.origin_tag:
            return
        item = self.item_for_tag(tag.name)
        if item is None:
            return
        if not self.write_allowed(item.key):
            self.writes_rejected += 1
            self.warn("write_rejected", f"write to '{tag.name}' is not allowed by write_back", item.key)
            self.spawn(self._restore(item, tag.name))
            return
        self.spawn(self._write_back(item, tag.name, rec))

    def item_for_tag(self, name: str) -> Item | None:
        for item in self.items.values():
            if item.target == name:
                return item
        return None

    async def _write_back(self, item: Item, tag_name: str, rec: ValueRecord) -> None:
        timeout = self.write_back.get("timeout_ms", 5000) / 1000
        try:
            await asyncio.wait_for(self.deliver_write(item, rec), timeout)
        except Exception as exc:  # noqa: BLE001 - every failure restores the node
            msg = exc.message if isinstance(exc, HubError) else (str(exc) or type(exc).__name__)
            if isinstance(exc, TimeoutError):
                msg = f"not confirmed within {timeout:g} s"
            self.warn("write_failed", f"write to '{tag_name}' failed: {msg}", item.key)
            await self._restore(item, tag_name)
            return
        self.writes_forwarded += 1

    async def _restore(self, item: Item, tag_name: str) -> None:
        last = item.last
        if last is None:
            return
        with contextlib.suppress(HubError):
            self.write_tag(tag_name, last.stamped() if last.server_ts is None else last)

    # -- hooks ---------------------------------------------------------------------------------------------

    async def setup(self) -> None:
        pass

    async def teardown(self) -> None:
        pass

    async def scan(self) -> dict[str, Any] | None:
        return None

    async def add_item(self, key: str, spec: Any) -> Item | None:
        raise NotImplementedError

    async def update_item(self, item: Item, spec: Any) -> None:
        pass

    async def remove_item(self, item: Item) -> None:
        pass

    async def mark_missing(self, item: Item) -> None:
        pass

    async def restored_item(self, item: Item, spec: Any) -> None:
        pass

    async def connectors_changed(self, ok: bool) -> None:
        pass

    async def deliver_write(self, item: Item, rec: ValueRecord) -> None:
        raise HubError("not_supported", f"bridge type {self.type} has no write-back", 409)
