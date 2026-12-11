"""Projection of the tag registry onto the local OPC UA server (design D4/D6).

The hub is an ordinary OPC UA client of the C server, logged in as a user with
role ``hub``. It owns namespace ``urn:opcua-server:hub``: on every (re)connect it
deletes whatever is there and recreates one variable per tag under
``Objects/Hub``. Values are written in batches; a subscription on writable tag
nodes tells the hub when an OPC UA client wrote a value.
"""

from __future__ import annotations

import asyncio
import base64
import contextlib
import json
import logging
import uuid
from collections import deque
from collections.abc import Awaitable, Callable
from dataclasses import dataclass, field
from datetime import UTC, datetime, timedelta
from typing import Any

from asyncua import Client, ua

from .config import HUB_NS_URI, ServerConn
from .errors import HubError
from .tags import Tag, TagRegistry
from .values import Quality, ValueRecord

log = logging.getLogger(__name__)

ROOT_FOLDER = "folder:"
CALLS_NODE = "_Calls"
COMPLETE_NODE = "_Calls/Complete"
CALL_EVENT_TYPE = "HubMethodCallEventType"
ORIGIN_OPCUA_CLIENT = "opcua-client"

VARIANT_TYPES: dict[str, ua.VariantType] = {
    "bool": ua.VariantType.Boolean,
    "int8": ua.VariantType.SByte,
    "int16": ua.VariantType.Int16,
    "int32": ua.VariantType.Int32,
    "int64": ua.VariantType.Int64,
    "uint8": ua.VariantType.Byte,
    "uint16": ua.VariantType.UInt16,
    "uint32": ua.VariantType.UInt32,
    "uint64": ua.VariantType.UInt64,
    "float": ua.VariantType.Float,
    "double": ua.VariantType.Double,
    "string": ua.VariantType.String,
    "datetime": ua.VariantType.DateTime,
    "guid": ua.VariantType.Guid,
    "bytes": ua.VariantType.ByteString,
    "json": ua.VariantType.String,
}

QUALITY_CODES = {
    Quality.GOOD: ua.StatusCodes.Good,
    Quality.UNCERTAIN: ua.StatusCodes.Uncertain,
    Quality.BAD: ua.StatusCodes.Bad,
}


def base_type(datatype: str) -> str:
    return datatype[:-2] if datatype.endswith("[]") else datatype


def quality_of(code: ua.StatusCode | None) -> Quality:
    if code is None or code.is_good():
        return Quality.GOOD
    if code.is_uncertain():
        return Quality.UNCERTAIN
    return Quality.BAD


def status_for(rec: ValueRecord) -> ua.StatusCode:
    """Quality → StatusCode, keeping a specific code from ``status_detail`` when it agrees."""
    if rec.status_detail and hasattr(ua.StatusCodes, rec.status_detail):
        code = ua.StatusCode(getattr(ua.StatusCodes, rec.status_detail))
        if quality_of(code) == rec.quality:
            return code
    return ua.StatusCode(QUALITY_CODES[rec.quality])


def _scalar_to_ua(v: Any, dt: str) -> Any:
    if dt == "datetime":
        return datetime.fromisoformat(v.replace("Z", "+00:00"))
    if dt == "guid":
        return uuid.UUID(v)
    if dt == "bytes":
        return base64.b64decode(v)
    if dt == "json":
        return json.dumps(v)
    return v


def _scalar_from_ua(v: Any, dt: str) -> Any:
    if v is None:
        return None
    if dt == "datetime" and isinstance(v, datetime):
        d = v if v.tzinfo else v.replace(tzinfo=UTC)
        return d.astimezone(UTC).isoformat(timespec="milliseconds").replace("+00:00", "Z")
    if dt == "guid":
        return str(v)
    if dt == "bytes" and isinstance(v, (bytes, bytearray)):
        return base64.b64encode(v).decode()
    if dt == "json" and isinstance(v, str):
        try:
            return json.loads(v)
        except ValueError:
            return v
    return v


def to_variant(value: Any, datatype: str) -> ua.Variant:
    vt = VARIANT_TYPES[base_type(datatype)]
    if value is None:
        return ua.Variant(None, vt)
    if datatype.endswith("[]"):
        return ua.Variant([_scalar_to_ua(x, base_type(datatype)) for x in value], vt, is_array=True)
    return ua.Variant(_scalar_to_ua(value, datatype), vt)


def from_ua(value: Any, datatype: str) -> Any:
    if isinstance(value, list):
        return [_scalar_from_ua(x, base_type(datatype)) for x in value]
    return _scalar_from_ua(value, base_type(datatype))


def _ts(d: datetime | None) -> datetime | None:
    if d is None:
        return None
    return d if d.tzinfo else d.replace(tzinfo=UTC)


class MethodFailed(Exception):
    """Raised by a hub-method handler: the call returns ``status`` (an OPC UA status code name)."""

    def __init__(self, status: str, message: str = ""):
        super().__init__(message or status)
        self.status = status


@dataclass
class HubMethod:
    """A method the hub implements on the local server (spec server/hub-methods).

    ``folder`` is a tag folder path ("" is ``Objects/Hub``). ``inputs``/``outputs`` are
    ``(name, datatype)`` pairs using hub datatypes. ``handler`` gets the converted input
    values and returns the output values, or raises :class:`MethodFailed`.
    """

    folder: str
    name: str
    handler: Callable[[list[Any]], Awaitable[list[Any]]]
    inputs: list[tuple[str, str]] = field(default_factory=list)
    outputs: list[tuple[str, str]] = field(default_factory=list)
    description: str = ""
    owner: str = ""

    @property
    def key(self) -> str:
        return f"{self.folder}/{self.name}" if self.folder else self.name

    @property
    def node_id(self) -> str:
        return f"method:{self.key}"


class _CallHandler:
    def __init__(self, owner: LocalServer):
        self.owner = owner

    def event_notification(self, event) -> None:  # asyncua callback
        self.owner._on_call(event)

    def status_change_notification(self, status) -> None:  # pragma: no cover
        log.warning("hub-method subscription status change: %s", status)


class _Handler:
    def __init__(self, owner: LocalServer):
        self.owner = owner

    def datachange_notification(self, node, val, data) -> None:  # asyncua callback
        self.owner._on_datachange(node.nodeid, data.monitored_item.Value)

    def status_change_notification(self, status) -> None:  # pragma: no cover
        log.warning("subscription status change: %s", status)


class LocalServer:
    """Keeps ``urn:opcua-server:hub`` on the C server in step with the tag registry."""

    def __init__(self, conn: ServerConn, tags: TagRegistry, historizing: bool = False):
        self.conn = conn
        self.tags = tags
        self.historizing = historizing
        self.client: Client | None = None
        self.ns: int | None = None
        self.connected = False
        self.last_error: str | None = None
        self._task: asyncio.Task[None] | None = None
        self._flush_task: asyncio.Task[None] | None = None
        self._pending_writes: dict[str, tuple[Tag, ValueRecord]] = {}
        self._echo: dict[str, deque[Any]] = {}
        self._folders: set[str] = set()
        self._subscription = None
        self._handles: dict[str, int] = {}
        #: Tags whose monitored item was just created: its first notification only reports
        #: the node's current value (possibly the server's default), not a client write.
        self._initial: set[str] = set()
        self._methods: dict[str, HubMethod] = {}
        self._calls_sub = None
        self._call_tasks: set[asyncio.Task[None]] = set()
        #: Whether the server offers hub methods (Hub/_Calls exists).
        self.methods_supported = False
        self._lock = asyncio.Lock()
        self._lost = asyncio.Event()
        self._ready = asyncio.Event()
        tags.add_listener(self)

    # -- lifecycle ---------------------------------------------------------------

    def start(self) -> None:
        self._task = asyncio.create_task(self._run(), name="local-server")

    async def stop(self) -> None:
        for t in (self._task, self._flush_task):
            if t:
                t.cancel()
                with contextlib.suppress(asyncio.CancelledError, Exception):
                    await t
        await self._disconnect()

    async def wait_ready(self, timeout: float = 10.0) -> None:
        await asyncio.wait_for(self._ready.wait(), timeout)

    async def _disconnect(self) -> None:
        self.connected = False
        self._ready.clear()
        client, self.client = self.client, None
        self._subscription = None
        self._calls_sub = None
        self.methods_supported = False
        self._handles.clear()
        self._initial.clear()
        if client is not None:
            with contextlib.suppress(Exception):
                await client.disconnect()

    async def _connect(self) -> None:
        c = Client(self.conn.endpoint, timeout=10)
        c.application_uri = self.conn.application_uri
        if self.conn.user:
            c.set_user(self.conn.user)
            c.set_password(self.conn.password or "")
        if self.conn.security_policy != "None":
            if not (self.conn.client_cert and self.conn.client_key):
                raise HubError("invalid_config", "hub.server.client_cert/client_key are needed for a secure policy", 422)
            await c.set_security_string(
                f"{self.conn.security_policy},{self.conn.security_mode},{self.conn.client_cert},{self.conn.client_key}"
            )
        await c.connect()
        self.client = c
        self.ns = await c.get_namespace_index(HUB_NS_URI)

    async def _run(self) -> None:
        delay = 0.5
        while True:
            try:
                async with self._lock:
                    await self._connect()
                    await self._resync()
                self.connected = True
                self.last_error = None
                self._ready.set()
                delay = 0.5
                log.info("connected to local server %s (hub ns=%s)", self.conn.endpoint, self.ns)
                self._flush_task = asyncio.create_task(self._flush_loop(), name="local-flush")
                while True:
                    await asyncio.sleep(1.0)
                    await self.client.check_connection()
            except asyncio.CancelledError:
                raise
            except Exception as exc:  # noqa: BLE001
                self.last_error = f"{type(exc).__name__}: {exc}"
                log.warning("local server connection: %s", self.last_error)
            if self._flush_task:
                self._flush_task.cancel()
                with contextlib.suppress(asyncio.CancelledError, Exception):
                    await self._flush_task
                self._flush_task = None
            await self._disconnect()
            await asyncio.sleep(delay)
            delay = min(delay * 2, 10.0)

    # -- full sync ---------------------------------------------------------------

    def _nid(self, s: str) -> ua.NodeId:
        return ua.NodeId(s, self.ns)

    async def _resync(self) -> None:
        await self._delete_namespace_tree()
        self._folders.clear()
        self._echo.clear()
        self._subscription = await self.client.create_subscription(50, _Handler(self))
        await self._ensure_folder("")
        for tag in self.tags.all():
            await self._create_node(tag)
        await self._subscribe_calls()
        for m in list(self._methods.values()):
            await self._create_method(m)

    async def _delete_namespace_tree(self) -> None:
        root = self.client.get_node(self._nid(ROOT_FOLDER))
        try:
            await root.read_browse_name()
        except ua.UaError:
            return
        order: list[ua.NodeId] = []

        keep = {self._nid(ROOT_FOLDER), self._nid(CALLS_NODE)}  # created by the server

        async def walk(node) -> None:
            for child in await node.get_children(refs=ua.ObjectIds.HierarchicalReferences):
                if child.nodeid.NamespaceIndex == self.ns and child.nodeid not in keep:
                    await walk(child)
            order.append(node.nodeid)

        await walk(root)
        order = [n for n in order if n not in keep]
        for i in range(0, len(order), 500):
            await self._delete_ids(order[i:i + 500])

    async def _delete_ids(self, ids: list[ua.NodeId]) -> None:
        params = ua.DeleteNodesParameters()
        items = []
        for nid in ids:
            it = ua.DeleteNodesItem()
            it.NodeId = nid
            it.DeleteTargetReferences = True
            items.append(it)
        params.NodesToDelete = items
        await self.client.uaclient.delete_nodes(params)

    # -- node creation -------------------------------------------------------------

    def _display(self, tag: Tag) -> list[str]:
        return tag.display_path or tag.name.split("/")

    async def _ensure_folder(self, path: str, display: str | None = None) -> ua.NodeId:
        nid = self._nid(ROOT_FOLDER + path)
        if path in self._folders:
            return nid
        if path == "":
            parent, name = ua.NodeId(ua.ObjectIds.ObjectsFolder), "Hub"
        else:
            head, _, _ = path.rpartition("/")
            parent = await self._ensure_folder(head)
            name = display or path.rpartition("/")[2]
        attrs = ua.ObjectAttributes()
        attrs.DisplayName = ua.LocalizedText(name)
        attrs.SpecifiedAttributes = ua.NodeAttributesMask.DisplayName
        item = ua.AddNodesItem()
        item.RequestedNewNodeId = nid
        item.BrowseName = ua.QualifiedName(name, self.ns)
        item.NodeClass = ua.NodeClass.Object
        item.ParentNodeId = parent
        item.ReferenceTypeId = ua.NodeId(ua.ObjectIds.Organizes)
        item.TypeDefinition = ua.NodeId(ua.ObjectIds.FolderType)
        item.NodeAttributes = attrs
        res = await self.client.uaclient.add_nodes([item])
        code = res[0].StatusCode
        if not code.is_good() and code.value != ua.StatusCodes.BadNodeIdExists:
            raise HubError("opcua_error", f"cannot create folder {path or 'Hub'}: {code.name}", 502)
        self._folders.add(path)
        return nid

    async def _create_node(self, tag: Tag) -> None:
        display = self._display(tag)
        segments = tag.name.split("/")
        parent_path = ""
        for i, seg in enumerate(segments[:-1]):
            parent_path = seg if i == 0 else f"{parent_path}/{seg}"
            await self._ensure_folder(parent_path, display[i])
        parent = self._nid(ROOT_FOLDER + parent_path)

        rw = ua.AccessLevel.CurrentRead.mask | ua.AccessLevel.CurrentWrite.mask
        hist = (ua.AccessLevel.HistoryRead.mask | ua.AccessLevel.HistoryWrite.mask) if self.historizing else 0
        attrs = ua.VariableAttributes()
        attrs.DisplayName = ua.LocalizedText(display[-1])
        attrs.Description = ua.LocalizedText(tag.description or "")
        attrs.DataType = ua.NodeId(VARIANT_TYPES[base_type(tag.datatype)].value)
        attrs.ValueRank = 1 if tag.datatype.endswith("[]") else -1
        attrs.AccessLevel = rw | hist
        attrs.UserAccessLevel = (ua.AccessLevel.CurrentRead.mask if tag.access == "read" else rw) | hist
        attrs.Historizing = self.historizing
        attrs.MinimumSamplingInterval = 0.0
        mask = (
            ua.NodeAttributesMask.DisplayName | ua.NodeAttributesMask.Description
            | ua.NodeAttributesMask.DataType | ua.NodeAttributesMask.ValueRank
            | ua.NodeAttributesMask.AccessLevel | ua.NodeAttributesMask.UserAccessLevel
            | ua.NodeAttributesMask.Historizing | ua.NodeAttributesMask.MinimumSamplingInterval
        )
        if tag.current.value is not None:
            attrs.Value = to_variant(tag.current.value, tag.datatype)
            mask |= ua.NodeAttributesMask.Value
        attrs.SpecifiedAttributes = mask
        item = ua.AddNodesItem()
        item.RequestedNewNodeId = self._nid(tag.name)
        item.BrowseName = ua.QualifiedName(display[-1], self.ns)
        item.NodeClass = ua.NodeClass.Variable
        item.ParentNodeId = parent
        item.ReferenceTypeId = ua.NodeId(ua.ObjectIds.Organizes)
        item.TypeDefinition = ua.NodeId(ua.ObjectIds.BaseDataVariableType)
        item.NodeAttributes = attrs
        res = await self.client.uaclient.add_nodes([item])
        code = res[0].StatusCode
        if code.value == ua.StatusCodes.BadNodeIdExists:
            await self._delete_ids([self._nid(tag.name)])
            res = await self.client.uaclient.add_nodes([item])
            code = res[0].StatusCode
        if not code.is_good():
            raise HubError("opcua_error", f"cannot create node for tag {tag.name}: {code.name}", 502)
        if tag.unit:
            await self._add_engineering_units(tag)
        if tag.eu_range:
            await self._add_property(tag, "EURange", ua.ObjectIds.Range,
                                     ua.Variant(ua.Range(tag.eu_range["low"], tag.eu_range["high"])))
        if tag.current.value is not None or tag.current.quality != Quality.GOOD:
            self._pending_writes[tag.name] = (tag, tag.current)
        if tag.access == "readwrite" and self._subscription is not None:
            self._initial.add(tag.name)
            handle = await self._subscription.subscribe_data_change(
                self.client.get_node(self._nid(tag.name)), queuesize=20, sampling_interval=0
            )
            self._handles[tag.name] = handle

    async def _add_engineering_units(self, tag: Tag) -> None:
        eu = ua.EUInformation()
        eu.DisplayName = ua.LocalizedText(tag.unit)
        eu.Description = ua.LocalizedText(tag.unit)
        eu.NamespaceUri = "http://www.opcfoundation.org/UA/units/un/cefact"
        eu.UnitId = -1
        await self._add_property(tag, "EngineeringUnits", ua.ObjectIds.EUInformation, ua.Variant(eu))

    async def _add_property(self, tag: Tag, name: str, datatype: int, value: ua.Variant) -> None:
        attrs = ua.VariableAttributes()
        attrs.DisplayName = ua.LocalizedText(name)
        attrs.DataType = ua.NodeId(datatype)
        attrs.ValueRank = -1
        attrs.AccessLevel = ua.AccessLevel.CurrentRead.mask
        attrs.UserAccessLevel = ua.AccessLevel.CurrentRead.mask
        attrs.Value = value
        attrs.SpecifiedAttributes = (
            ua.NodeAttributesMask.DisplayName | ua.NodeAttributesMask.DataType | ua.NodeAttributesMask.ValueRank
            | ua.NodeAttributesMask.AccessLevel | ua.NodeAttributesMask.UserAccessLevel | ua.NodeAttributesMask.Value
        )
        item = ua.AddNodesItem()
        item.RequestedNewNodeId = self._nid(f"{tag.name}#{name}")
        item.BrowseName = ua.QualifiedName(name, 0)
        item.NodeClass = ua.NodeClass.Variable
        item.ParentNodeId = self._nid(tag.name)
        item.ReferenceTypeId = ua.NodeId(ua.ObjectIds.HasProperty)
        item.TypeDefinition = ua.NodeId(ua.ObjectIds.PropertyType)
        item.NodeAttributes = attrs
        res = await self.client.uaclient.add_nodes([item])
        if not res[0].StatusCode.is_good():
            log.warning("%s for %s: %s", name, tag.name, res[0].StatusCode.name)

    async def _remove_node(self, tag: Tag) -> None:
        self._initial.discard(tag.name)
        handle = self._handles.pop(tag.name, None)
        if handle is not None and self._subscription is not None:
            with contextlib.suppress(Exception):
                await self._subscription.unsubscribe(handle)
        self._pending_writes.pop(tag.name, None)
        self._echo.pop(tag.name, None)
        ids = [self._nid(f"{tag.name}#EngineeringUnits"), self._nid(f"{tag.name}#EURange"), self._nid(tag.name)]
        await self._delete_ids(ids)
        # remove folders left empty
        path = tag.name.rpartition("/")[0]
        while path:
            remaining = [t for t in self.tags.all() if t.name.startswith(path + "/") and t.name != tag.name]
            if remaining or any(m.folder == path or m.folder.startswith(path + "/") for m in self._methods.values()):
                break
            await self._delete_ids([self._nid(ROOT_FOLDER + path)])
            self._folders.discard(path)
            path = path.rpartition("/")[0]

    # -- hub methods (server/hub-methods) ------------------------------------------

    async def add_method(self, method: HubMethod) -> None:
        """Register a hub-implemented method; it is (re)created on every connect."""
        old = self._methods.get(method.key)
        self._methods[method.key] = method
        if not self.connected:
            return
        async with self._lock:
            if old is not None:
                await self._delete_method(old)
            await self._create_method(method)

    async def remove_method(self, key: str) -> None:
        m = self._methods.pop(key, None)
        if m is None or not self.connected:
            return
        async with self._lock:
            await self._delete_method(m)

    def methods(self, owner: str | None = None) -> list[HubMethod]:
        return [m for m in self._methods.values() if owner is None or m.owner == owner]

    def _arguments(self, args: list[tuple[str, str]]) -> ua.Variant:
        out = []
        for name, dt in args:
            a = ua.Argument()
            a.Name = name
            a.DataType = ua.NodeId(VARIANT_TYPES[base_type(dt)].value)
            a.ValueRank = 1 if dt.endswith("[]") else -1
            a.ArrayDimensions = [0] if dt.endswith("[]") else []
            a.Description = ua.LocalizedText("")
            out.append(a)
        return ua.Variant(out, ua.VariantType.ExtensionObject)

    async def _create_method(self, m: HubMethod) -> None:
        parent = await self._ensure_folder(m.folder) if m.folder else self._nid(ROOT_FOLDER)
        attrs = ua.MethodAttributes()
        attrs.DisplayName = ua.LocalizedText(m.name)
        attrs.Description = ua.LocalizedText(m.description)
        attrs.Executable = True
        attrs.UserExecutable = True
        attrs.SpecifiedAttributes = (ua.NodeAttributesMask.DisplayName | ua.NodeAttributesMask.Description
                                     | ua.NodeAttributesMask.Executable | ua.NodeAttributesMask.UserExecutable)
        item = ua.AddNodesItem()
        item.RequestedNewNodeId = self._nid(m.node_id)
        item.BrowseName = ua.QualifiedName(m.name, self.ns)
        item.NodeClass = ua.NodeClass.Method
        item.ParentNodeId = parent
        item.ReferenceTypeId = ua.NodeId(ua.ObjectIds.HasComponent)
        item.NodeAttributes = attrs
        items = [item]
        for prop, args in (("InputArguments", m.inputs), ("OutputArguments", m.outputs)):
            if not args:
                continue
            va = ua.VariableAttributes()
            va.DisplayName = ua.LocalizedText(prop)
            va.DataType = ua.NodeId(ua.ObjectIds.Argument)
            va.ValueRank = 1
            va.ArrayDimensions = [len(args)]
            va.Value = self._arguments(args)
            va.AccessLevel = va.UserAccessLevel = ua.AccessLevel.CurrentRead.mask
            va.SpecifiedAttributes = (ua.NodeAttributesMask.DisplayName | ua.NodeAttributesMask.DataType
                                      | ua.NodeAttributesMask.ValueRank | ua.NodeAttributesMask.ArrayDimensions
                                      | ua.NodeAttributesMask.Value | ua.NodeAttributesMask.AccessLevel
                                      | ua.NodeAttributesMask.UserAccessLevel)
            p = ua.AddNodesItem()
            p.RequestedNewNodeId = self._nid(f"{m.node_id}#{prop}")
            p.BrowseName = ua.QualifiedName(prop, 0)
            p.NodeClass = ua.NodeClass.Variable
            p.ParentNodeId = self._nid(m.node_id)
            p.ReferenceTypeId = ua.NodeId(ua.ObjectIds.HasProperty)
            p.TypeDefinition = ua.NodeId(ua.ObjectIds.PropertyType)
            p.NodeAttributes = va
            items.append(p)
        res = await self.client.uaclient.add_nodes(items)
        for r in res:
            if not r.StatusCode.is_good() and r.StatusCode.value != ua.StatusCodes.BadNodeIdExists:
                log.warning("hub method %s: %s", m.key, r.StatusCode.name)

    async def _delete_method(self, m: HubMethod) -> None:
        await self._delete_ids([self._nid(f"{m.node_id}#InputArguments"), self._nid(f"{m.node_id}#OutputArguments"),
                                self._nid(m.node_id)])

    async def _subscribe_calls(self) -> None:
        calls = self.client.get_node(self._nid(CALLS_NODE))
        try:
            await calls.read_browse_name()
        except ua.UaError:
            log.warning("the local server has no Hub/_Calls: hub methods are unavailable")
            return
        self._calls_sub = await self.client.create_subscription(50, _CallHandler(self))
        await self._calls_sub.subscribe_events(calls, self.client.get_node(self._nid(CALL_EVENT_TYPE)))
        self.methods_supported = True

    def _on_call(self, event: Any) -> None:
        task = asyncio.get_running_loop().create_task(self._handle_call(event))
        self._call_tasks.add(task)
        task.add_done_callback(self._call_tasks.discard)

    async def _handle_call(self, event: Any) -> None:
        call_id = getattr(event, "CallId", None)
        method_id = getattr(event, "MethodId", None)
        raw = getattr(event, "InputArguments", None) or []
        m = None
        if isinstance(method_id, ua.NodeId) and method_id.NamespaceIndex == self.ns and isinstance(method_id.Identifier, str):
            m = self._methods.get(method_id.Identifier.removeprefix("method:"))
        status, outputs = "Good", []
        try:
            if m is None:
                raise MethodFailed("BadMethodInvalid")
            args = [a.Value if isinstance(a, ua.Variant) else a for a in raw]
            if len(args) < len(m.inputs):
                raise MethodFailed("BadArgumentsMissing")
            if len(args) > len(m.inputs):
                raise MethodFailed("BadTooManyArguments")
            try:
                values = [from_ua(v, dt) for v, (_, dt) in zip(args, m.inputs, strict=True)]
            except Exception as exc:  # noqa: BLE001
                raise MethodFailed("BadTypeMismatch", str(exc)) from exc
            result = await m.handler(values)
            outputs = [to_variant(v, dt) for v, (_, dt) in zip(result or [], m.outputs, strict=False)]
        except MethodFailed as exc:
            status = exc.status
        except Exception as exc:  # noqa: BLE001
            log.warning("hub method %s failed: %s", m.key if m else method_id, exc)
            status = "BadInternalError"
        await self._complete(call_id, status, outputs)

    async def _complete(self, call_id: Any, status: str, outputs: list[ua.Variant]) -> None:
        if self.client is None or not isinstance(call_id, str):
            return
        code = getattr(ua.StatusCodes, status, ua.StatusCodes.BadInternalError)
        try:
            await self.client.get_node(self._nid(CALLS_NODE)).call_method(
                self._nid(COMPLETE_NODE),
                ua.Variant(call_id, ua.VariantType.String),
                ua.Variant(ua.StatusCode(code), ua.VariantType.StatusCode),
                ua.Variant(outputs, ua.VariantType.Variant),
            )
        except Exception as exc:  # noqa: BLE001
            log.info("completing hub call %s: %s", call_id, exc)

    # -- TagListener -------------------------------------------------------------

    async def tag_created(self, tag: Tag) -> None:
        if not self.connected:
            return  # created on next resync
        async with self._lock:
            await self._create_node(tag)

    async def tag_deleted(self, tag: Tag) -> None:
        if not self.connected:
            return
        async with self._lock:
            await self._remove_node(tag)

    def tag_value(self, tag: Tag, record: ValueRecord) -> None:
        if record.origin == ORIGIN_OPCUA_CLIENT:
            return  # the server already has it
        self._pending_writes[tag.name] = (tag, record)

    # -- writes ------------------------------------------------------------------

    async def _flush_loop(self) -> None:
        interval = max(self.conn.write_batch_ms, 1) / 1000
        while True:
            await asyncio.sleep(interval)
            if self._pending_writes and self.connected:
                try:
                    await self.flush()
                except asyncio.CancelledError:
                    raise
                except Exception as exc:  # noqa: BLE001 - keep flushing; connection watch handles loss
                    log.warning("flush failed: %s", exc)

    async def flush(self) -> None:
        batch, self._pending_writes = self._pending_writes, {}
        if not batch or self.client is None:
            return
        nodes = []
        for name, (tag, rec) in batch.items():
            if self.tags.find(name) is not tag:
                continue
            if rec.value is None:
                continue  # OPC UA cannot write "no value" into a typed scalar; keep the node as is
            wv = ua.WriteValue()
            wv.NodeId = self._nid(name)
            wv.AttributeId = ua.AttributeIds.Value
            wv.Value = ua.DataValue(
                to_variant(rec.value, tag.datatype),
                StatusCode=status_for(rec),
                SourceTimestamp=_ts(rec.source_ts),
            )
            nodes.append((name, tag, wv))
            if tag.access == "readwrite":
                self._echo.setdefault(name, deque(maxlen=64)).append(wv.Value.Value.Value)
        for i in range(0, len(nodes), 500):
            chunk = nodes[i:i + 500]
            params = ua.WriteParameters()
            params.NodesToWrite = [wv for _, _, wv in chunk]
            try:
                results = await self.client.uaclient.write(params)
            except Exception as exc:  # noqa: BLE001
                log.warning("batched write failed: %s", exc)
                for name, _tag, _ in chunk:  # retry on next tick
                    self._pending_writes.setdefault(name, batch[name])
                raise
            for (name, _, _), code in zip(chunk, results, strict=False):
                if not code.is_good():
                    log.warning("write %s: %s", name, code.name)

    def _on_datachange(self, nodeid: ua.NodeId, dv: ua.DataValue) -> None:
        name = nodeid.Identifier if isinstance(nodeid.Identifier, str) else None
        tag = self.tags.find(name) if name else None
        if tag is None:
            return
        if name in self._initial:
            self._initial.discard(name)
            return
        value = dv.Value.Value if dv.Value is not None else None
        echoes = self._echo.get(name)
        if echoes:
            for i, v in enumerate(echoes):
                if v == value:
                    for _ in range(i + 1):
                        echoes.popleft()
                    return
        if value is None:
            return  # node created without a value
        rec = ValueRecord(
            from_ua(value, tag.datatype),
            quality_of(dv.StatusCode),
            source_ts=_ts(dv.SourceTimestamp) or _ts(dv.ServerTimestamp),
            origin=ORIGIN_OPCUA_CLIENT,
        )
        try:
            self.tags.write(name, rec)
        except HubError as exc:
            log.warning("OPC UA client wrote incompatible value to %s: %s", name, exc.message)

    # -- history -----------------------------------------------------------------

    async def history_insert(self, tag: Tag, records: list[ValueRecord]) -> None:
        """Insert past values (e.g. Sparkplug historical metrics) into the node's history."""
        if not self.historizing:
            raise HubError("history_disabled", "historizing is not enabled on the server", 409)
        if not self.connected or self.client is None:
            raise HubError("server_unavailable", "not connected to the local OPC UA server", 503)
        values = []
        for rec in records:
            dv = ua.DataValue(to_variant(rec.value, tag.datatype), StatusCode=status_for(rec),
                              SourceTimestamp=rec.source_ts, ServerTimestamp=rec.server_ts or rec.source_ts)
            values.append(dv)
        details = ua.UpdateDataDetails(NodeId=self._nid(tag.name),
                                       PerformInsertReplace=ua.PerformUpdateType.Update, UpdateValues=values)
        params = ua.HistoryUpdateParameters(HistoryUpdateDetails=[details])
        (res,) = await self.client.uaclient.history_update(params)
        if not res.StatusCode.is_good():
            raise HubError("opcua_error", f"history insert for {tag.name}: {res.StatusCode.name}", 502)

    async def history(self, tag: Tag, start: datetime | None, end: datetime | None, limit: int) -> list[ValueRecord]:
        if not self.historizing:
            raise HubError("history_disabled", "historizing is not enabled on the server", 409)
        if not self.connected or self.client is None:
            raise HubError("server_unavailable", "not connected to the local OPC UA server", 503)
        node = self.client.get_node(self._nid(tag.name))
        # Open bounds make some servers return only the first value; be explicit.
        start = start or datetime(1970, 1, 1, tzinfo=UTC)
        end = end or (datetime.now(UTC) + timedelta(days=1))
        values = await node.read_raw_history(start, end, numvalues=limit)
        out = []
        for dv in values:
            if dv.Value is None or dv.Value.Value is None:
                continue  # bounding values / the empty initial value
            out.append(ValueRecord(
                from_ua(dv.Value.Value if dv.Value else None, tag.datatype),
                quality_of(dv.StatusCode),
                source_ts=_ts(dv.SourceTimestamp),
                server_ts=_ts(dv.ServerTimestamp) or _ts(dv.SourceTimestamp),
            ))
        out.sort(key=lambda r: r.source_ts or r.server_ts)
        return out
