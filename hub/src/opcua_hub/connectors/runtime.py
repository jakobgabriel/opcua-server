"""Connector instances: validation, lifecycle, reconnection, subscriptions, statistics."""

from __future__ import annotations

import asyncio
import contextlib
import copy
import logging
import random
import re
from collections import deque
from collections.abc import Callable
from dataclasses import dataclass, field
from datetime import datetime
from enum import StrEnum
from typing import Any

from ..errors import HubError, already_exists, not_found
from ..events import EventBus
from ..schema_util import mask_secrets, merge_secrets, secret_values, validate
from ..values import Capability, ValueRecord, format_ts, utcnow
from .base import (
    AddressRole,
    BrowseItem,
    CallResult,
    Connector,
    ConnectorContext,
    DeliveryError,
    PermanentError,
    Sink,
    Subscription,
    TransientError,
)
from .registry import KindRegistry, full_config_schema

ID_RE = re.compile(r"^[a-z0-9][a-z0-9\-_]{0,62}$")

log = logging.getLogger(__name__)


class State(StrEnum):
    STOPPED = "stopped"
    STARTING = "starting"
    RUNNING = "running"
    DEGRADED = "degraded"
    RECONNECTING = "reconnecting"
    FAILED = "failed"


ACTIVE_STATES = {State.RUNNING, State.DEGRADED}


class _ScrubFilter(logging.Filter):
    """Removes secret values from a connector's log records."""

    def __init__(self, secrets: list[str]):
        super().__init__()
        self.secrets = [s for s in secrets if len(s) >= 3]

    def filter(self, record: logging.LogRecord) -> bool:
        if self.secrets:
            msg = record.getMessage()
            for s in self.secrets:
                msg = msg.replace(s, "***")
            record.msg, record.args = msg, None
        return True


@dataclass
class _SubSpec:
    address: str
    options: dict[str, Any]
    sink: Sink
    handle: Subscription | None = None


@dataclass
class Counters:
    values_in: int = 0
    values_out: int = 0
    errors: int = 0
    #: Outgoing values dropped because the offline queue was full.
    dropped: int = 0


@dataclass
class ConnectorInstance:
    """One configured connector and its running state."""

    id: str
    kind_cls: type[Connector]
    config: dict[str, Any]
    enabled: bool = True
    description: str | None = None
    origin: str = "api"
    state: State = State.STOPPED
    since: datetime = field(default_factory=utcnow)
    last_error: dict[str, Any] | None = None
    counters: Counters = field(default_factory=Counters)
    connector: Connector | None = None
    _task: asyncio.Task[None] | None = None
    _lost: asyncio.Event | None = None
    _subs: dict[int, _SubSpec] = field(default_factory=dict)
    _events: EventBus | None = None
    _degraded_reason: str | None = None
    #: Persistent per-connector state (see ``ConnectorContext.store``), shared with the manager.
    store: dict[str, Any] = field(default_factory=dict)
    _store_changed: Callable[[], None] | None = None
    #: Writes held while reconnecting, for kinds with ``offline_queue_key``.
    _outbox: deque[tuple[str, ValueRecord, dict[str, Any]]] | None = None

    # -- description -----------------------------------------------------------

    @property
    def kind(self) -> str:
        return self.kind_cls.kind

    @property
    def capabilities(self) -> frozenset[Capability]:
        return self.kind_cls.instance_capabilities(self.config)

    def has(self, cap: Capability) -> bool:
        return cap in self.capabilities

    def to_json(self) -> dict[str, Any]:
        return {
            "id": self.id,
            "kind": self.kind,
            "enabled": self.enabled,
            "description": self.description,
            "origin": self.origin,
            "config": mask_secrets(self.config, full_config_schema(self.kind_cls)),
            "capabilities": sorted(c.value for c in self.capabilities),
            "state": self.state.value,
        }

    def status(self) -> dict[str, Any]:
        return {
            "id": self.id,
            "state": self.state.value,
            "since": format_ts(self.since),
            "last_error": self.last_error,
            "values_in": self.counters.values_in,
            "values_out": self.counters.values_out,
            "errors": self.counters.errors,
            "dropped": self.counters.dropped,
            "queued": len(self._outbox) if self._outbox else 0,
        }

    # -- state -----------------------------------------------------------------

    def _set_state(self, state: State) -> None:
        if state == self.state:
            return
        self.state = state
        self.since = utcnow()
        log.info("connector %s -> %s", self.id, state.value)
        if self._events:
            self._events.publish({"type": "connector", "data": self.status()})

    def _record_error(self, exc: BaseException | str) -> None:
        msg = str(exc) or type(exc).__name__
        for s in secret_values(self.config, full_config_schema(self.kind_cls)):
            msg = msg.replace(s, "***")
        self.last_error = {"message": msg, "ts": format_ts(utcnow())}

    def _logger(self) -> logging.Logger:
        lg = logging.getLogger(f"opcua_hub.connector.{self.id}")
        for f in list(lg.filters):
            lg.removeFilter(f)
        lg.addFilter(_ScrubFilter(secret_values(self.config, full_config_schema(self.kind_cls))))
        return lg

    def _delays(self):
        rc = self.config.get("reconnect") or {}
        delay = float(rc.get("initial_ms", 1000)) / 1000
        factor = float(rc.get("factor", 2))
        max_delay = float(rc.get("max_ms", 60000)) / 1000
        jitter = float(rc.get("jitter", 0.2))
        while True:
            yield delay * (1 + random.uniform(-jitter, jitter))
            delay = min(delay * factor, max_delay)

    # -- lifecycle -------------------------------------------------------------

    def start(self) -> None:
        if self._task and not self._task.done():
            return
        self._task = asyncio.create_task(self._run(), name=f"connector:{self.id}")

    async def stop(self) -> None:
        task, self._task = self._task, None
        if task and not task.done():
            task.cancel()
            with contextlib.suppress(asyncio.CancelledError, Exception):
                await task
        await self._teardown()
        self._set_state(State.STOPPED)

    async def restart(self) -> None:
        await self.stop()
        if self.enabled:
            self.start()

    async def _teardown(self) -> None:
        conn, self.connector = self.connector, None
        for spec in self._subs.values():
            spec.handle = None
        if conn is not None:
            with contextlib.suppress(Exception):
                await conn.stop()

    def _on_lost(self, exc: BaseException | str) -> None:
        self._record_error(exc)
        if self._lost is not None:
            self._lost.set()

    def _on_degraded(self, reason: str | None) -> None:
        self._degraded_reason = reason
        if self.state in ACTIVE_STATES:
            if reason:
                self._record_error(reason)
            self._set_state(State.DEGRADED if reason else State.RUNNING)

    async def _run(self) -> None:
        delays = self._delays()
        first = True
        while True:
            self._set_state(State.STARTING if first else State.RECONNECTING)
            self._lost = asyncio.Event()
            ctx = ConnectorContext(
                connector_id=self.id,
                logger=self._logger(),
                connection_lost=self._on_lost,
                set_degraded=self._on_degraded,
                store=self.store,
                store_changed=self._store_changed or (lambda: None),
            )
            conn = self.kind_cls(self.id, copy.deepcopy(self.config), ctx)
            try:
                await conn.start()
            except PermanentError as exc:
                self._record_error(exc)
                with contextlib.suppress(Exception):
                    await conn.stop()
                self._set_state(State.FAILED)
                return
            except asyncio.CancelledError:
                with contextlib.suppress(Exception):
                    await conn.stop()
                raise
            except Exception as exc:  # noqa: BLE001 - anything else is retried
                self._record_error(exc)
                with contextlib.suppress(Exception):
                    await conn.stop()
                first = False
                self._set_state(State.RECONNECTING)
                await asyncio.sleep(next(delays))
                continue

            self.connector = conn
            delays = self._delays()
            await self._resubscribe()
            self._set_state(State.DEGRADED if self._degraded_reason else State.RUNNING)
            await self._flush_outbox()
            await self._lost.wait()
            first = False
            self._set_state(State.RECONNECTING)
            await self._teardown()
            await asyncio.sleep(next(delays))

    async def _resubscribe(self) -> None:
        for spec in self._subs.values():
            await self._open_sub(spec)

    async def _open_sub(self, spec: _SubSpec) -> None:
        if self.connector is None:
            return
        try:
            spec.handle = await self.connector.subscribe(spec.address, spec.options, spec.sink)
        except Exception as exc:  # noqa: BLE001
            self.counters.errors += 1
            self._record_error(f"subscribe {spec.address}: {exc}")

    # -- operations used by routes and the API ---------------------------------

    def _require(self, *caps: Capability) -> None:
        if not any(self.has(c) for c in caps):
            raise HubError(
                "capability_not_supported",
                f"connector '{self.id}' (kind {self.kind}) does not support {'/'.join(c.value for c in caps)}",
                409,
            )

    def _active(self) -> Connector:
        if self.connector is None or self.state not in ACTIVE_STATES:
            raise HubError("connector_unavailable", f"connector '{self.id}' is {self.state.value}", 503)
        return self.connector

    def validate_address(self, address: str, role: AddressRole) -> None:
        # Address syntax does not depend on a live connection: use a detached instance.
        self._probe().validate_address(address, role)

    def _probe(self) -> Connector:
        return self.connector or self.kind_cls(
            self.id, self.config, ConnectorContext(self.id, log, lambda _e: None, lambda _r: None)
        )

    def matches(self, pattern: str, address: str) -> bool:
        return self._probe().matches(pattern, address)

    def wildcard_parts(self, pattern: str, address: str) -> list[str] | None:
        return self._probe().wildcard_parts(pattern, address)

    def has_wildcards(self, address: str) -> bool:
        return self._probe().has_wildcards(address)

    async def subscribe(self, address: str, options: dict[str, Any], sink: Sink) -> int:
        self._require(Capability.SUBSCRIBE, Capability.INBOUND)

        def counted(addr: str, rec: ValueRecord | DeliveryError) -> None:
            if isinstance(rec, DeliveryError):
                self.counters.errors += 1
            else:
                self.counters.values_in += 1
            sink(addr, rec)

        key = id(counted)
        spec = _SubSpec(address, options, counted)
        self._subs[key] = spec
        if self.connector is not None and self.state in ACTIVE_STATES:
            await self._open_sub(spec)
        return key

    async def unsubscribe(self, key: int) -> None:
        spec = self._subs.pop(key, None)
        if spec and spec.handle:
            with contextlib.suppress(Exception):
                await spec.handle.close()

    async def read(self, addresses: list[str]) -> list[ValueRecord]:
        self._require(Capability.READ)
        conn = self._active()
        try:
            recs = await conn.read(addresses)
        except HubError:
            self.counters.errors += 1
            raise
        except Exception as exc:  # noqa: BLE001
            self.counters.errors += 1
            self._record_error(exc)
            raise HubError("connector_error", f"read failed: {exc}", 502) from exc
        self.counters.values_in += len(recs)
        return [r.stamped() if r.server_ts is None else r for r in recs]

    def _queue_limit(self) -> int:
        key = self.kind_cls.offline_queue_key
        if not key:
            return 0
        return int(self.config.get(key, self.kind_cls.offline_queue_default))

    async def _flush_outbox(self) -> None:
        while self._outbox and self.connector is not None and self.state in ACTIVE_STATES:
            address, value, options = self._outbox.popleft()
            try:
                await self.connector.write(address, value, options)
                self.counters.values_out += 1
            except Exception as exc:  # noqa: BLE001
                self.counters.errors += 1
                self._record_error(f"queued write to {address}: {exc}")

    async def write(self, address: str, value: ValueRecord, options: dict[str, Any] | None = None) -> None:
        self._require(Capability.WRITE, Capability.PUBLISH)
        limit = self._queue_limit()
        # ``queue: False``: fail now instead (asynchronous write-back must restore the node)
        if limit and self.state == State.RECONNECTING and (options or {}).get("queue", True):
            if self._outbox is None or self._outbox.maxlen != limit:
                self._outbox = deque(self._outbox or (), maxlen=limit)
            if len(self._outbox) == limit:
                self.counters.dropped += 1
            self._outbox.append((address, value, options or {}))
            return
        conn = self._active()
        try:
            await conn.write(address, value, options or {})
        except HubError:
            self.counters.errors += 1
            raise
        except Exception as exc:  # noqa: BLE001
            self.counters.errors += 1
            self._record_error(exc)
            raise HubError("connector_error", f"write failed: {exc}", 502) from exc
        self.counters.values_out += 1

    async def browse(self, node: str | None) -> list[BrowseItem]:
        self._require(Capability.BROWSE)
        conn = self._active()
        try:
            return await conn.browse(node)
        except HubError:
            raise
        except Exception as exc:  # noqa: BLE001
            self.counters.errors += 1
            raise HubError("connector_error", f"browse failed: {exc}", 502) from exc

    async def _op(self, what: str, coro: Any) -> Any:
        try:
            return await coro
        except HubError:
            raise
        except Exception as exc:  # noqa: BLE001
            self.counters.errors += 1
            self._record_error(f"{what}: {exc}")
            raise HubError("connector_error", f"{what} failed: {exc}", 502) from exc

    async def call(self, method: str, obj: str | None, args: list[Any] | dict[str, Any],
                   options: dict[str, Any] | None = None) -> CallResult:
        self._require(Capability.CALL)
        return await self._op("call", self._active().call(method, obj, args, options or {}))

    async def history(self, address: str, start: datetime | None, end: datetime | None,
                      limit: int) -> list[ValueRecord]:
        self._require(Capability.HISTORY)
        return await self._op("history", self._active().history(address, start, end, limit))

    async def describe(self, address: str) -> dict[str, Any]:
        self._require(Capability.BROWSE)
        return await self._op("describe", self._active().describe(address))

    async def inbound(self, path: str, body: Any, headers: dict[str, str]) -> None:
        self._require(Capability.INBOUND)
        conn = self._active()
        await conn.handle_inbound(path, body, headers)


class ConnectorManager:
    """All connector instances of the hub."""

    def __init__(self, kinds: KindRegistry, events: EventBus | None = None):
        self.kinds = kinds
        self.events = events
        self._items: dict[str, ConnectorInstance] = {}
        #: Persistent state of every connector, by id (saved in the hub state file).
        self.stores: dict[str, dict[str, Any]] = {}
        #: Called when a connector changed its persistent state.
        self.store_changed: Callable[[], None] = lambda: None

    def _attach_store(self, inst: ConnectorInstance) -> None:
        inst.store = self.stores.setdefault(inst.id, {})
        inst._store_changed = lambda: self.store_changed()

    def __contains__(self, cid: str) -> bool:
        return cid in self._items

    def get(self, cid: str) -> ConnectorInstance:
        try:
            return self._items[cid]
        except KeyError:
            raise not_found(f"connector '{cid}'") from None

    def all(self) -> list[ConnectorInstance]:
        return [self._items[k] for k in sorted(self._items)]

    def _validate(self, spec: dict[str, Any], *, existing: ConnectorInstance | None = None) -> tuple[type[Connector], dict[str, Any]]:
        cid = spec.get("id")
        if not isinstance(cid, str) or not ID_RE.match(cid):
            raise HubError(
                "invalid_config",
                "id must match [a-z0-9][a-z0-9-_]{0,62}",
                422,
                [{"pointer": "/id", "message": "invalid connector id"}],
            )
        kind_cls = self.kinds.get(str(spec.get("kind", "")))
        config = spec.get("config") or {}
        schema = full_config_schema(kind_cls)
        if existing is not None:
            config = merge_secrets(config, existing.config, schema)
        errors = validate(config, schema, prefix="/config")
        if not errors:
            errors = [
                {"pointer": "/config" + e["pointer"], "message": e["message"]}
                for e in kind_cls.check_config(config)
            ]
        if errors:
            raise HubError("invalid_config", f"invalid config for kind '{kind_cls.kind}'", 422, errors)
        return kind_cls, config

    async def create(self, spec: dict[str, Any], origin: str = "api", start: bool = True) -> ConnectorInstance:
        if spec.get("id") in self._items:
            raise already_exists(f"connector '{spec['id']}'")
        kind_cls, config = self._validate(spec)
        inst = ConnectorInstance(
            id=spec["id"],
            kind_cls=kind_cls,
            config=config,
            enabled=bool(spec.get("enabled", True)),
            description=spec.get("description"),
            origin=origin,
            _events=self.events,
        )
        self._attach_store(inst)
        self._items[inst.id] = inst
        if start and inst.enabled:
            inst.start()
        return inst

    async def replace(self, cid: str, spec: dict[str, Any]) -> ConnectorInstance:
        inst = self.get(cid)
        spec = {**spec, "id": cid}
        if spec.get("kind", inst.kind) != inst.kind:
            raise HubError("invalid_config", "the kind of a connector cannot change", 422,
                           [{"pointer": "/kind", "message": "immutable"}])
        spec["kind"] = inst.kind
        kind_cls, config = self._validate(spec, existing=inst)
        inst.config = config
        inst.enabled = bool(spec.get("enabled", True))
        inst.description = spec.get("description")
        await inst.restart()
        return inst

    async def patch(self, cid: str, patch: dict[str, Any]) -> ConnectorInstance:
        inst = self.get(cid)
        merged = {
            "kind": inst.kind,
            "enabled": patch.get("enabled", inst.enabled),
            "description": patch.get("description", inst.description),
            "config": {**inst.config, **(patch.get("config") or {})},
        }
        return await self.replace(cid, merged)

    async def set_enabled(self, cid: str, enabled: bool) -> ConnectorInstance:
        inst = self.get(cid)
        inst.enabled = enabled
        if enabled:
            inst.start()
        else:
            await inst.stop()
        return inst

    async def delete(self, cid: str) -> None:
        inst = self.get(cid)
        await inst.stop()
        del self._items[cid]
        if self.stores.pop(cid, None):
            self.store_changed()

    def add_builtin(self, inst: ConnectorInstance) -> None:
        inst._events = self.events
        self._attach_store(inst)
        self._items[inst.id] = inst

    async def start_all(self) -> None:
        for inst in self._items.values():
            if inst.enabled:
                inst.start()

    async def stop_all(self) -> None:
        await asyncio.gather(*(i.stop() for i in self._items.values()), return_exceptions=True)


__all__ = [
    "ACTIVE_STATES",
    "ConnectorInstance",
    "ConnectorManager",
    "State",
    "TransientError",
]
