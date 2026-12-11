"""Routes: move values from one endpoint to another, with optional transforms.

An endpoint is ``tag:<name>`` or ``<connector-id>:<address>``; at least one end
of a route is a tag. Each route runs its own worker with a bounded queue, so a
slow target never blocks other routes.
"""

from __future__ import annotations

import asyncio
import contextlib
import json
import logging
import re
import time
from dataclasses import dataclass, field
from typing import Any

from .connectors.base import DeliveryError
from .connectors.runtime import ConnectorInstance, ConnectorManager
from .errors import HubError, already_exists, not_found
from .tags import Tag, TagRegistry, infer_datatype, validate_name
from .values import Capability, Quality, ValueRecord, format_ts, utcnow

log = logging.getLogger(__name__)

ID_RE = re.compile(r"^[a-z0-9][a-z0-9\-_]{0,62}$")
QUEUE_SIZE = 1000

#: Keys the router understands; every other key is passed to the connector.
ROUTE_KEYS = {
    "id", "enabled", "description", "source", "target", "mode", "poll_interval_ms",
    "create_tag", "tag_template", "extract", "scale", "deadband", "min_interval_ms",
}


def invalid_route(message: str, pointer: str = "") -> HubError:
    return HubError("invalid_route", message, 422, [{"pointer": pointer, "message": message}] if pointer else [])


@dataclass(frozen=True)
class Endpoint:
    raw: str
    tag: str | None = None
    connector: str | None = None
    address: str | None = None

    @property
    def is_tag(self) -> bool:
        return self.tag is not None

    @staticmethod
    def parse(raw: Any, pointer: str) -> Endpoint:
        if not isinstance(raw, str) or ":" not in raw:
            raise invalid_route("an endpoint is 'tag:<name>' or '<connector-id>:<address>'", pointer)
        head, _, rest = raw.partition(":")
        if not rest:
            raise invalid_route("endpoint address is empty", pointer)
        if head == "tag":
            return Endpoint(raw, tag=rest)
        return Endpoint(raw, connector=head, address=rest)


_SEG_BAD = re.compile(r"[^A-Za-z0-9_-]")


def sanitize_segment(seg: str) -> str:
    return _SEG_BAD.sub("_", seg) or "_"


def json_pointer(doc: Any, pointer: str) -> Any:
    if pointer in ("", "/"):
        return doc
    if not pointer.startswith("/"):
        raise KeyError(pointer)
    cur = doc
    for part in pointer[1:].split("/"):
        part = part.replace("~1", "/").replace("~0", "~")
        if isinstance(cur, dict) and part in cur:
            cur = cur[part]
        elif isinstance(cur, list) and part.isdigit() and int(part) < len(cur):
            cur = cur[int(part)]
        else:
            raise KeyError(pointer)
    return cur


class _Drop(Exception):
    """A value was dropped on purpose (deadband/rate limit), not an error."""


class _Fail(Exception):
    """A value could not be processed; counted as dropped with ``last_error``."""


@dataclass
class Route:
    id: str
    spec: dict[str, Any]
    source: Endpoint
    target: Endpoint
    mode: str | None  # "subscribe" | "poll" | None for tag sources
    origin: str = "api"
    enabled: bool = True
    forwarded: int = 0
    dropped: int = 0
    last_error: dict[str, Any] | None = None
    _queue: asyncio.Queue[tuple[str, ValueRecord]] | None = None
    _tasks: list[asyncio.Task[None]] = field(default_factory=list)
    _sub_key: int | None = None
    _last_forward: dict[str, tuple[float, Any]] = field(default_factory=dict)
    _pending: dict[str, asyncio.TimerHandle] = field(default_factory=dict)

    @property
    def options(self) -> dict[str, Any]:
        return {k: v for k, v in self.spec.items() if k not in ROUTE_KEYS}

    def to_json(self) -> dict[str, Any]:
        out = {k: v for k, v in self.spec.items()}
        out.update({
            "id": self.id,
            "enabled": self.enabled,
            "origin": self.origin,
            "mode": self.mode,
            "forwarded": self.forwarded,
            "dropped": self.dropped,
            "last_error": self.last_error,
        })
        return out

    def error(self, msg: str) -> None:
        self.last_error = {"message": msg, "ts": format_ts(utcnow())}


class RouteManager:
    def __init__(self, tags: TagRegistry, connectors: ConnectorManager):
        self.tags = tags
        self.connectors = connectors
        self._routes: dict[str, Route] = {}
        self._by_source_tag: dict[str, set[str]] = {}
        tags.on_value(self._on_tag_value)

    # -- queries -----------------------------------------------------------------

    def get(self, rid: str) -> Route:
        try:
            return self._routes[rid]
        except KeyError:
            raise not_found(f"route '{rid}'") from None

    def all(self) -> list[Route]:
        return [self._routes[k] for k in sorted(self._routes)]

    def using_connector(self, cid: str) -> list[Route]:
        return [r for r in self.all() if cid in (r.source.connector, r.target.connector)]

    # -- validation --------------------------------------------------------------

    def _connector(self, ep: Endpoint, pointer: str) -> ConnectorInstance:
        if ep.connector not in self.connectors:
            raise invalid_route(f"unknown connector '{ep.connector}'", pointer)
        return self.connectors.get(ep.connector)

    def _validate(self, spec: dict[str, Any]) -> tuple[Endpoint, Endpoint, str | None]:
        rid = spec.get("id")
        if not isinstance(rid, str) or not ID_RE.match(rid):
            raise invalid_route("id must match [a-z0-9][a-z0-9-_]{0,62}", "/id")
        src = Endpoint.parse(spec.get("source"), "/source")
        dst = Endpoint.parse(spec.get("target"), "/target")
        if src.raw == dst.raw:
            raise invalid_route("source and target are the same endpoint", "/target")
        if not (src.is_tag or dst.is_tag):
            raise invalid_route(
                "a route links a connector to a tag; to connect two connectors, route "
                "the first into a tag and the tag into the second", "/target")

        mode: str | None = None
        if src.is_tag:
            if src.tag not in self.tags:
                raise invalid_route(f"source tag '{src.tag}' does not exist", "/source")
        else:
            inst = self._connector(src, "/source")
            inst.validate_address(src.address, "source")
            can_sub = inst.has(Capability.SUBSCRIBE) or inst.has(Capability.INBOUND)
            can_poll = inst.has(Capability.READ)
            mode = spec.get("mode") or ("subscribe" if can_sub else "poll" if can_poll else None)
            if mode not in ("subscribe", "poll"):
                raise HubError("capability_not_supported",
                               f"connector '{inst.id}' can neither subscribe nor be polled", 422)
            if (mode == "subscribe" and not can_sub) or (mode == "poll" and not can_poll):
                raise HubError("capability_not_supported",
                               f"connector '{inst.id}' (kind {inst.kind}) cannot serve mode '{mode}'", 422)
            interval = spec.get("poll_interval_ms", 1000)
            if not isinstance(interval, int) or interval < 50:
                raise invalid_route("poll_interval_ms must be an integer >= 50", "/poll_interval_ms")

        if dst.is_tag:
            if dst.tag not in self.tags and not spec.get("create_tag", True):
                raise invalid_route(f"target tag '{dst.tag}' does not exist and create_tag is false", "/target")
            # a wildcard source maps to several tags, so only the base name must be valid
            try:
                validate_name(dst.tag)
            except HubError:
                raise invalid_route(f"invalid target tag name '{dst.tag}'", "/target") from None
        else:
            inst = self._connector(dst, "/target")
            if not (inst.has(Capability.WRITE) or inst.has(Capability.PUBLISH)):
                raise HubError("capability_not_supported",
                               f"connector '{inst.id}' (kind {inst.kind}) cannot write or publish", 422)
            inst.validate_address(dst.address, "target")

        if "extract" in spec and not (isinstance(spec["extract"], str) and (spec["extract"] == "" or spec["extract"].startswith("/"))):
            raise invalid_route("extract must be a JSON pointer", "/extract")
        sc = spec.get("scale")
        if sc is not None and not (isinstance(sc, dict) and all(isinstance(sc.get(k, 0), (int, float)) for k in ("factor", "offset"))):
            raise invalid_route("scale is {factor, offset}", "/scale")
        db = spec.get("deadband")
        if db is not None and not (isinstance(db, dict) and len(db) == 1 and next(iter(db)) in ("absolute", "percent")
                                   and isinstance(next(iter(db.values())), (int, float))):
            raise invalid_route("deadband is {absolute: n} or {percent: n}", "/deadband")
        mi = spec.get("min_interval_ms")
        if mi is not None and (not isinstance(mi, int) or mi < 0):
            raise invalid_route("min_interval_ms must be a non-negative integer", "/min_interval_ms")
        return src, dst, mode

    # -- lifecycle ---------------------------------------------------------------

    async def create(self, spec: dict[str, Any], origin: str = "api") -> Route:
        if spec.get("id") in self._routes:
            raise already_exists(f"route '{spec['id']}'")
        src, dst, mode = self._validate(spec)
        route = Route(spec["id"], dict(spec), src, dst, mode, origin=origin, enabled=spec.get("enabled", True))
        self._routes[route.id] = route
        if route.enabled:
            await self._start(route)
        return route

    async def replace(self, rid: str, spec: dict[str, Any]) -> Route:
        old = self.get(rid)
        spec = {**spec, "id": rid}
        self._validate(spec)
        await self._stop(old)
        del self._routes[rid]
        try:
            return await self.create(spec, origin=old.origin)
        except Exception:
            self._routes[rid] = old
            if old.enabled:
                await self._start(old)
            raise

    async def delete(self, rid: str) -> None:
        route = self.get(rid)
        await self._stop(route)
        del self._routes[rid]

    async def stop_all(self) -> None:
        for r in list(self._routes.values()):
            await self._stop(r)

    async def _start(self, route: Route) -> None:
        route._queue = asyncio.Queue(QUEUE_SIZE)
        route._tasks.append(asyncio.create_task(self._worker(route), name=f"route:{route.id}"))
        if route.source.is_tag:
            self._by_source_tag.setdefault(route.source.tag, set()).add(route.id)
            return
        inst = self.connectors.get(route.source.connector)
        if route.mode == "subscribe":
            options = route.options
            if route.spec.get("deadband") and not (route.spec.get("extract") or route.spec.get("scale")):
                # The deadband applies to the raw source value: the connector may push it down
                # (e.g. as an OPC UA DataChangeFilter). The router applies it again either way.
                options = {**options, "deadband": route.spec["deadband"]}
            route._sub_key = await inst.subscribe(
                route.source.address, options, lambda addr, rec: self._feed(route, addr, rec)
            )
        else:
            route._tasks.append(asyncio.create_task(self._poller(route, inst), name=f"poll:{route.id}"))

    async def _stop(self, route: Route) -> None:
        if route.source.is_tag:
            self._by_source_tag.get(route.source.tag, set()).discard(route.id)
        elif route._sub_key is not None and route.source.connector in self.connectors:
            await self.connectors.get(route.source.connector).unsubscribe(route._sub_key)
        route._sub_key = None
        for h in route._pending.values():
            h.cancel()
        route._pending.clear()
        for t in route._tasks:
            t.cancel()
            with contextlib.suppress(asyncio.CancelledError, Exception):
                await t
        route._tasks.clear()

    # -- sources -----------------------------------------------------------------

    def _on_tag_value(self, tag: Tag, rec: ValueRecord) -> None:
        for rid in self._by_source_tag.get(tag.name, ()):
            route = self._routes.get(rid)
            if route:
                self._feed(route, route.source.raw, rec if rec.origin else rec.with_origin("api"))

    def _feed(self, route: Route, address: str, rec: ValueRecord | DeliveryError) -> None:
        if isinstance(rec, DeliveryError):
            route.dropped += 1
            route.error(str(rec))
            return
        if not route.source.is_tag:
            rec = rec.with_origin(f"{route.source.connector}:{address}")
        q = route._queue
        if q is None:
            return
        if q.full():  # latest value wins
            with contextlib.suppress(asyncio.QueueEmpty):
                q.get_nowait()
            route.dropped += 1
        q.put_nowait((address, rec))

    async def _poller(self, route: Route, inst: ConnectorInstance) -> None:
        interval = route.spec.get("poll_interval_ms", 1000) / 1000
        while True:
            try:
                rec = (await inst.read([route.source.address]))[0]
                self._feed(route, route.source.address, rec)
            except asyncio.CancelledError:
                raise
            except HubError as exc:
                route.dropped += 1
                route.error(f"poll: {exc.message}")
            except Exception as exc:  # noqa: BLE001
                route.dropped += 1
                route.error(f"poll: {exc}")
            await asyncio.sleep(interval)

    # -- pipeline ------------------------------------------------------------------

    async def _worker(self, route: Route) -> None:
        assert route._queue is not None
        while True:
            address, rec = await route._queue.get()
            try:
                out = self._transform(route, rec)
                self._rate_limit(route, address, out)
            except _Pending:
                pass
            except _Drop:
                route.dropped += 1
            except _Fail as exc:
                route.dropped += 1
                route.error(str(exc))
            else:
                await self._deliver(route, address, out)

    def _transform(self, route: Route, rec: ValueRecord) -> ValueRecord:
        spec = route.spec
        value = rec.value
        if value is not None:
            if "extract" in spec:
                doc = value
                if isinstance(doc, str):
                    with contextlib.suppress(ValueError):
                        doc = json.loads(doc)
                try:
                    value = json_pointer(doc, spec["extract"])
                except KeyError:
                    raise _Fail(f"extract: pointer {spec['extract']} not found") from None
            if spec.get("scale"):
                if isinstance(value, str):
                    try:
                        value = float(value)
                    except ValueError:
                        raise _Fail(f"scale: value {value!r:.40} is not numeric") from None
                if isinstance(value, bool) or not isinstance(value, (int, float)):
                    raise _Fail(f"scale: value {value!r:.40} is not numeric")
                value = value * spec["scale"].get("factor", 1) + spec["scale"].get("offset", 0)
        return rec.with_value(value)

    def _passes_deadband(self, route: Route, key: str, value: Any) -> bool:
        db = route.spec.get("deadband")
        last = route._last_forward.get(key)
        if not db or last is None:
            return True
        prev = last[1]
        if isinstance(value, bool) or isinstance(prev, bool) or not isinstance(value, (int, float)) or not isinstance(prev, (int, float)):
            return value != prev
        diff = abs(value - prev)
        if "absolute" in db:
            return diff >= db["absolute"]
        return diff >= abs(prev) * db["percent"] / 100

    def _rate_limit(self, route: Route, address: str, rec: ValueRecord) -> None:
        if rec.quality == Quality.GOOD and not self._passes_deadband(route, address, rec.value):
            raise _Drop
        mi = route.spec.get("min_interval_ms") or 0
        last = route._last_forward.get(address)
        now = time.monotonic()
        if mi and last is not None and now - last[0] < mi / 1000:
            # keep only the latest value; forward it when the interval is over
            if address in route._pending:
                route._pending.pop(address).cancel()
                route.dropped += 1
            delay = mi / 1000 - (now - last[0])
            loop = asyncio.get_running_loop()
            route._pending[address] = loop.call_later(
                delay, lambda: route._pending.pop(address, None) and asyncio.ensure_future(self._deliver(route, address, rec))
            )
            raise _Pending
        return None

    async def _deliver(self, route: Route, address: str, rec: ValueRecord) -> None:
        route._last_forward[address] = (time.monotonic(), rec.value)
        tgt = route.target
        try:
            if tgt.is_tag:
                name = self._target_tag(route, address)
                if name not in self.tags:
                    await self.tags.create({"name": name, "datatype": infer_datatype(rec.value)}, origin=f"route:{route.id}")
                self.tags.write(name, rec if rec.origin else rec.with_origin(route.source.raw))
            else:
                if rec.origin == tgt.raw:
                    return  # never echo a value back to where it came from
                inst = self.connectors.get(tgt.connector)
                await inst.write(tgt.address, rec, route.options)
            route.forwarded += 1
        except HubError as exc:
            route.dropped += 1
            route.error(f"target: {exc.message}")
        except Exception as exc:  # noqa: BLE001
            route.dropped += 1
            route.error(f"target: {exc}")

    def _target_tag(self, route: Route, address: str) -> str:
        base = route.target.tag
        if route.source.is_tag:
            return base
        inst = self.connectors.get(route.source.connector)
        parts = inst.wildcard_parts(route.source.address, address)
        if not parts:
            return base
        segs = [sanitize_segment(p) for p in parts]
        template = route.spec.get("tag_template", "{tag}/{wildcards}")
        name = template.replace("{tag}", base).replace("{wildcards}", "/".join(segs))
        for i, seg in enumerate(segs, start=1):
            name = name.replace("{" + str(i) + "}", seg)
        return name


class _Pending(_Drop):
    """Value held back by ``min_interval_ms``; it is forwarded later, so not counted now."""
