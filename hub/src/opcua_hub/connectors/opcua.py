"""The ``opcua`` connector kind: the hub as a client of an OPC UA server.

Addresses are NodeId strings (``ns=2;s=Speed``, ``i=2258``) or the stable
``nsu=<namespace uri>;s=Speed`` form, which is resolved against the server's
namespace array after every connect.
"""

from __future__ import annotations

import asyncio
import base64
import contextlib
import hashlib
import uuid
from dataclasses import dataclass
from datetime import UTC, datetime, timedelta
from pathlib import Path
from typing import Any

from asyncua import Client, ua
from asyncua.crypto import security_policies as sp
from asyncua.crypto import uacrypto
from cryptography.hazmat.primitives.serialization import Encoding

from ..errors import HubError
from ..values import Capability, Quality, ValueRecord
from .base import (
    AddressRole,
    BrowseItem,
    CallbackSubscription,
    CallResult,
    Connector,
    PermanentError,
    Sink,
    Subscription,
    TransientError,
    invalid_address,
)

POLICIES: dict[str, type[sp.SecurityPolicy] | None] = {
    "None": None,
    "Basic256Sha256": sp.SecurityPolicyBasic256Sha256,
    "Aes128_Sha256_RsaOaep": sp.SecurityPolicyAes128Sha256RsaOaep,
    "Aes256_Sha256_RsaPss": sp.SecurityPolicyAes256Sha256RsaPss,
}
MODES = {
    "None": ua.MessageSecurityMode.None_,
    "Sign": ua.MessageSecurityMode.Sign,
    "SignAndEncrypt": ua.MessageSecurityMode.SignAndEncrypt,
}
#: Status codes that mean "the configuration is wrong", so retrying is pointless.
AUTH_FAILURES = {
    ua.StatusCodes.BadIdentityTokenInvalid,
    ua.StatusCodes.BadIdentityTokenRejected,
    ua.StatusCodes.BadUserAccessDenied,
    ua.StatusCodes.BadSecurityPolicyRejected,
    ua.StatusCodes.BadCertificateUntrusted,
    ua.StatusCodes.BadCertificateInvalid,
}
NODE_CLASSES = {c.value: c.name for c in ua.NodeClass}


def jsonable(v: Any) -> Any:
    """An OPC UA value as plain JSON (datetimes as RFC 3339, bytes as base64)."""
    if v is None or isinstance(v, (bool, int, float, str)):
        return v
    if isinstance(v, datetime):
        d = v if v.tzinfo else v.replace(tzinfo=UTC)
        return d.astimezone(UTC).isoformat(timespec="milliseconds").replace("+00:00", "Z")
    if isinstance(v, (bytes, bytearray)):
        return base64.b64encode(v).decode()
    if isinstance(v, uuid.UUID):
        return str(v)
    if isinstance(v, (list, tuple)):
        return [jsonable(x) for x in v]
    if isinstance(v, ua.LocalizedText):
        return v.Text
    if isinstance(v, ua.QualifiedName):
        return f"{v.NamespaceIndex}:{v.Name}"
    if isinstance(v, (ua.NodeId, ua.StatusCode)):
        return v.to_string()
    if hasattr(v, "__dataclass_fields__"):  # structures
        return {k: jsonable(getattr(v, k)) for k in v.__dataclass_fields__}
    return str(v)


def quality_of(code: ua.StatusCode | None) -> Quality:
    if code is None or code.is_good():
        return Quality.GOOD
    if code.is_uncertain():
        return Quality.UNCERTAIN
    return Quality.BAD


def _status_name(code: ua.StatusCode | None) -> str | None:
    if code is None or code.is_good():
        return None
    return code.name


def _to_ua(value: Any, vt: ua.VariantType) -> Any:
    if isinstance(value, list):
        return [_to_ua(x, vt) for x in value]
    if value is None:
        return None
    try:
        if vt == ua.VariantType.Boolean:
            if isinstance(value, str):
                if value.lower() in ("true", "1"):
                    return True
                if value.lower() in ("false", "0"):
                    return False
                raise ValueError
            return bool(value)
        if vt in (ua.VariantType.SByte, ua.VariantType.Byte, ua.VariantType.Int16, ua.VariantType.UInt16,
                  ua.VariantType.Int32, ua.VariantType.UInt32, ua.VariantType.Int64, ua.VariantType.UInt64):
            f = float(value)
            if not f.is_integer():
                raise ValueError
            return int(f)
        if vt in (ua.VariantType.Float, ua.VariantType.Double):
            return float(value)
        if vt == ua.VariantType.String:
            return value if isinstance(value, str) else str(value)
        if vt == ua.VariantType.DateTime:
            return datetime.fromisoformat(str(value).replace("Z", "+00:00"))
        if vt == ua.VariantType.Guid:
            return uuid.UUID(str(value))
        if vt == ua.VariantType.ByteString:
            return base64.b64decode(value) if isinstance(value, str) else bytes(value)
        if vt == ua.VariantType.LocalizedText:
            return ua.LocalizedText(str(value))
    except (TypeError, ValueError, OverflowError):
        raise ValueError(f"value {value!r:.40} does not fit OPC UA type {vt.name}") from None
    return value


def split_nsu(address: str) -> tuple[str, str]:
    """``nsu=<uri>;s=x`` → (uri, "s=x")."""
    uri, sep, rest = address[4:].partition(";")
    if not sep or not uri or not rest:
        raise ValueError("expected nsu=<uri>;<i|s|g|b>=<id>")
    return uri, rest


EVENTS_PREFIX = "events:"
DEFAULT_EVENT_FIELDS = ("EventId", "EventType", "SourceNode", "SourceName", "Time", "ReceiveTime",
                        "Message", "Severity")
ACCESS_BITS = (("read", 0), ("write", 1), ("history_read", 2), ("history_write", 3))


@dataclass
class _EventSub:
    address: str
    sink: Sink
    fields: list[str]
    min_severity: int


def _access(mask: int | None) -> list[str]:
    return [] if mask is None else [name for name, bit in ACCESS_BITS if mask & (1 << bit)]


class _Handler:
    def __init__(self, owner: OpcUaConnector):
        self.owner = owner

    def datachange_notification(self, node, val, data) -> None:  # asyncua callback
        self.owner._on_change(data.monitored_item.ClientHandle, data.monitored_item.Value)

    def event_notification(self, event) -> None:  # asyncua callback
        self.owner._on_event(event)

    def status_change_notification(self, status) -> None:
        self.owner.ctx.connection_lost(f"subscription status changed: {status}")


class OpcUaConnector(Connector):
    kind = "opcua"
    title = "OPC UA client"
    capabilities = frozenset({Capability.READ, Capability.WRITE, Capability.SUBSCRIBE, Capability.BROWSE,
                              Capability.CALL, Capability.EVENTS, Capability.HISTORY})
    address_syntax = ("NodeId: ns=<n>;i=|s=|g=|b=<id>, or nsu=<namespace uri>;s=<id> (recommended); "
                      "events:<NodeId> as a source subscribes to the node's events")
    config_schema = {
        "type": "object",
        "additionalProperties": False,
        "required": ["endpoint_url"],
        "properties": {
            "endpoint_url": {"type": "string", "pattern": "^opc\\.tcp://", "examples": ["opc.tcp://plc1:4840"]},
            "security_policy": {"enum": list(POLICIES), "default": "None"},
            "security_mode": {"enum": list(MODES), "default": "None"},
            "auth": {
                "type": "object",
                "additionalProperties": False,
                "properties": {
                    "type": {"enum": ["anonymous", "username", "certificate"], "default": "anonymous"},
                    "username": {"type": ["string", "null"]},
                    "password": {"type": ["string", "null"], "x-secret": True},
                },
            },
            "client_certificate": {"type": "string", "description": "Path to the hub's client certificate (DER or PEM)"},
            "client_private_key": {"type": "string", "description": "Path to its private key"},
            "application_uri": {"type": "string", "default": "urn:opcua-server:hub"},
            "trust_server_cert": {
                "type": "boolean", "default": False,
                "description": "Accept any server certificate. Otherwise it must be listed in trusted_server_certs.",
            },
            "trusted_server_certs": {
                "type": "array", "items": {"type": "string"},
                "description": "Paths to trusted server certificates, or directories of them",
            },
            "session_timeout_ms": {"type": "integer", "minimum": 1000, "default": 60000},
            "publishing_interval_ms": {"type": "integer", "minimum": 10, "default": 500},
            "request_timeout_ms": {"type": "integer", "minimum": 100, "default": 10000},
            "call_timeout_ms": {"type": "integer", "minimum": 100, "default": 10000},
        },
    }

    @classmethod
    def check_config(cls, config: dict[str, Any]) -> list[dict[str, str]]:
        errs = []
        policy = config.get("security_policy", "None")
        mode = config.get("security_mode", "None")
        if (policy == "None") != (mode == "None"):
            errs.append({"pointer": "/security_mode",
                         "message": "security_mode must be None exactly when security_policy is None"})
        needs_cert = policy != "None" or (config.get("auth") or {}).get("type") == "certificate"
        if needs_cert and not (config.get("client_certificate") and config.get("client_private_key")):
            errs.append({"pointer": "/client_certificate",
                         "message": "client_certificate and client_private_key are required for this security setup"})
        auth = config.get("auth") or {}
        if auth.get("type") == "username" and not auth.get("username"):
            errs.append({"pointer": "/auth/username", "message": "username is required for username auth"})
        return errs

    def __init__(self, connector_id, config, ctx):
        super().__init__(connector_id, config, ctx)
        self.client: Client | None = None
        self._ns: list[str] = []
        self._watch: asyncio.Task | None = None
        self._sub = None
        self._handles: dict[int, tuple[str, Sink]] = {}
        self._events: dict[int, _EventSub] = {}  # server handle -> event subscription
        self._dtypes: dict[str, ua.VariantType] = {}
        self._next_handle = 1
        self._types: dict[str, ua.VariantType] = {}

    # -- lifecycle --------------------------------------------------------------

    async def start(self) -> None:
        cfg = self.config
        timeout = cfg.get("request_timeout_ms", 10000) / 1000
        c = Client(cfg["endpoint_url"], timeout=timeout)
        c.application_uri = cfg.get("application_uri", "urn:opcua-server:hub")
        c.session_timeout = cfg.get("session_timeout_ms", 60000)
        auth = cfg.get("auth") or {}
        if auth.get("type") == "username":
            c.set_user(auth["username"])
            c.set_password(auth.get("password") or "")
        try:
            policy = POLICIES[cfg.get("security_policy", "None")]
            if policy is not None:
                server_cert = await self._trusted_server_cert(c, policy, MODES[cfg["security_mode"]])
                await c.set_security(policy, cfg["client_certificate"], cfg["client_private_key"],
                                     server_certificate=server_cert, mode=MODES[cfg["security_mode"]])
            if auth.get("type") == "certificate":
                c.user_certificate = await uacrypto.load_certificate(cfg["client_certificate"])
                c.user_private_key = await uacrypto.load_private_key(cfg["client_private_key"])
            await c.connect(auto_reconnect=False)
        except PermanentError:
            raise
        except ua.UaStatusCodeError as exc:
            if exc.code in AUTH_FAILURES:
                raise PermanentError(f"{cfg['endpoint_url']}: {exc}") from exc
            raise TransientError(f"{cfg['endpoint_url']}: {exc}") from exc
        except (OSError, TimeoutError) as exc:
            raise TransientError(f"cannot reach {cfg['endpoint_url']}: {exc or type(exc).__name__}") from exc
        self.client = c
        self._ns = await c.get_namespace_array()
        self._sub = await c.create_subscription(cfg.get("publishing_interval_ms", 500), _Handler(self))
        self._watch = asyncio.create_task(self._watchdog())

    async def _trusted_server_cert(self, c: Client, policy: type[sp.SecurityPolicy],
                                   mode: ua.MessageSecurityMode) -> bytes:
        """Fetch the server certificate for this policy/mode and check it against the trust list."""
        endpoints = await c.connect_and_get_server_endpoints()
        matching = [e for e in endpoints if e.SecurityPolicyUri == policy.URI and e.SecurityMode == mode]
        if not matching:
            offered = sorted({f"{e.SecurityPolicyUri.rsplit('#', 1)[-1]}/{e.SecurityMode.name}" for e in endpoints})
            raise PermanentError(f"the server offers no {policy.URI.rsplit('#', 1)[-1]}/{mode.name} endpoint "
                                 f"(it offers {', '.join(offered)})")
        cert = matching[0].ServerCertificate
        if self.config.get("trust_server_cert"):
            return cert
        trusted = await self._load_trusted()
        if hashlib.sha256(cert).digest() not in trusted:
            fp = hashlib.sha256(cert).hexdigest()
            raise PermanentError(f"the server certificate is untrusted (sha256 {fp}); add it to "
                                 "trusted_server_certs or set trust_server_cert")
        return cert

    async def _load_trusted(self) -> set[bytes]:
        out: set[bytes] = set()
        for entry in self.config.get("trusted_server_certs", []):
            p = Path(entry)
            files = [f for f in p.iterdir() if f.is_file()] if p.is_dir() else [p]
            for f in files:
                try:
                    cert = await uacrypto.load_certificate(f)
                except Exception as exc:  # noqa: BLE001
                    self.log.warning("cannot load trusted certificate %s: %s", f, exc)
                    continue
                out.add(hashlib.sha256(cert.public_bytes(Encoding.DER)).digest())
        return out

    async def _watchdog(self) -> None:
        while True:
            await asyncio.sleep(1.0)
            try:
                await self.client.check_connection()
            except Exception as exc:  # noqa: BLE001
                self.ctx.connection_lost(exc or "connection lost")
                return

    async def stop(self) -> None:
        if self._watch:
            self._watch.cancel()
            with contextlib.suppress(BaseException):
                await self._watch
        client, self.client = self.client, None
        if client is not None:
            with contextlib.suppress(Exception):
                await asyncio.wait_for(client.disconnect(), 5)
            with contextlib.suppress(Exception):
                client.disconnect_socket()

    # -- addressing ------------------------------------------------------------

    def validate_address(self, address: str, role: AddressRole) -> None:
        if address.startswith(EVENTS_PREFIX):
            if role != "source":
                raise invalid_address(address, "events: addresses can only be route sources")
            address = address[len(EVENTS_PREFIX):]
        try:
            if address.startswith("nsu="):
                _, rest = split_nsu(address)
                ua.NodeId.from_string(rest)
            else:
                ua.NodeId.from_string(address)
        except Exception as exc:  # noqa: BLE001
            raise invalid_address(address, f"not a NodeId ({exc})") from None

    def node_id(self, address: str) -> ua.NodeId:
        if address.startswith("nsu="):
            uri, rest = split_nsu(address)
            if uri not in self._ns:
                raise ua.UaStatusCodeError(ua.StatusCodes.BadNodeIdUnknown)
            return ua.NodeId.from_string(f"ns={self._ns.index(uri)};{rest}")
        return ua.NodeId.from_string(address)

    def stable_address(self, nid: ua.NodeId) -> str:
        """``nsu=`` form for non-zero namespaces, so the address survives index changes."""
        s = nid.to_string()
        if nid.NamespaceIndex and nid.NamespaceIndex < len(self._ns):
            return f"nsu={self._ns[nid.NamespaceIndex]};{s.split(';', 1)[1]}"
        return s

    # -- data -------------------------------------------------------------------

    def _client(self) -> Client:
        if self.client is None:
            raise TransientError("not connected")
        return self.client

    async def read(self, addresses: list[str]) -> list[ValueRecord]:
        c = self._client()
        out: list[ValueRecord | None] = [None] * len(addresses)
        ids: list[tuple[int, ua.NodeId]] = []
        for i, a in enumerate(addresses):
            try:
                ids.append((i, self.node_id(a)))
            except ua.UaStatusCodeError:
                out[i] = ValueRecord(None, Quality.BAD, status_detail="BadNodeIdUnknown")
        if ids:
            params = ua.ReadParameters()
            params.TimestampsToReturn = ua.TimestampsToReturn.Both
            for _, nid in ids:
                rv = ua.ReadValueId()
                rv.NodeId = nid
                rv.AttributeId = ua.AttributeIds.Value
                params.NodesToRead.append(rv)
            results = await c.uaclient.read(params)
            for (i, _), dv in zip(ids, results, strict=True):
                out[i] = self._record(dv)
        return out  # type: ignore[return-value]

    def _record(self, dv: ua.DataValue) -> ValueRecord:
        value = dv.Value.Value if dv.Value is not None else None
        return ValueRecord(
            jsonable(value),
            quality_of(dv.StatusCode),
            source_ts=_aware(dv.SourceTimestamp) or _aware(dv.ServerTimestamp),
            status_detail=_status_name(dv.StatusCode),
        )

    async def _variant_type(self, nid: ua.NodeId) -> ua.VariantType:
        key = nid.to_string()
        if key not in self._types:
            node = self._client().get_node(nid)
            self._types[key] = await node.read_data_type_as_variant_type()
        return self._types[key]

    async def write(self, address: str, value: ValueRecord, options: dict[str, Any]) -> None:
        c = self._client()
        nid = self.node_id(address)
        vt = await self._variant_type(nid)
        try:
            raw = _to_ua(value.value, vt)
        except ValueError as exc:
            raise HubError("type_mismatch", str(exc), 422) from None
        dv = ua.DataValue(ua.Variant(raw, vt, is_array=isinstance(raw, list)))
        if options.get("write_timestamps"):
            dv.SourceTimestamp = value.source_ts
        if value.quality != Quality.GOOD:
            dv.StatusCode = ua.StatusCode(ua.StatusCodes.Uncertain if value.quality == Quality.UNCERTAIN
                                           else ua.StatusCodes.Bad)
        wv = ua.WriteValue()
        wv.NodeId = nid
        wv.AttributeId = ua.AttributeIds.Value
        wv.Value = dv
        params = ua.WriteParameters()
        params.NodesToWrite.append(wv)
        (code,) = await c.uaclient.write(params)
        if not code.is_good():
            raise HubError("connector_error", f"write failed: write to {address} failed: {code.name}", 502,
                           extra={"status": code.name})

    async def subscribe(self, address: str, options: dict[str, Any], sink: Sink) -> Subscription:
        if address.startswith(EVENTS_PREFIX):
            return await self._subscribe_events(address, options, sink)
        self._client()
        nid = self.node_id(address)
        handle = self._next_handle
        self._next_handle += 1
        rv = ua.ReadValueId()
        rv.NodeId = nid
        rv.AttributeId = ua.AttributeIds.Value
        mparams = ua.MonitoringParameters()
        mparams.ClientHandle = handle
        mparams.SamplingInterval = float(options.get("sampling_interval_ms",
                                                     self.config.get("publishing_interval_ms", 500)))
        mparams.QueueSize = int(options.get("queue_size", 10))
        mparams.DiscardOldest = True
        db = options.get("deadband") or {}
        if isinstance(db, dict) and "absolute" in db:
            f = ua.DataChangeFilter()
            f.Trigger = ua.DataChangeTrigger.StatusValue
            f.DeadbandType = ua.DeadbandType.Absolute
            f.DeadbandValue = float(db["absolute"])
            mparams.Filter = f
        req = ua.MonitoredItemCreateRequest()
        req.ItemToMonitor = rv
        req.MonitoringMode = ua.MonitoringMode.Reporting
        req.RequestedParameters = mparams
        self._handles[handle] = (address, sink)
        try:
            results = await self._sub.create_monitored_items([req])
            res = results[0]
            if isinstance(res, ua.StatusCode) and not res.is_good() and mparams.Filter is not None:
                # The server cannot apply the deadband: let the router do it instead.
                mparams.Filter = None
                res = (await self._sub.create_monitored_items([req]))[0]
            if isinstance(res, ua.StatusCode):
                res.check()
        except Exception:
            self._handles.pop(handle, None)
            raise
        server_handle = res
        sub = self._sub

        async def close() -> None:
            self._handles.pop(handle, None)
            if self.client is not None:
                with contextlib.suppress(Exception):
                    await sub.unsubscribe(server_handle)

        return CallbackSubscription(close)

    def _on_change(self, handle: int, dv: ua.DataValue) -> None:
        entry = self._handles.get(handle)
        if entry is None:
            return
        address, sink = entry
        sink(address, self._record(dv))

    async def browse(self, node: str | None) -> list[BrowseItem]:
        c = self._client()
        nid = self.node_id(node) if node else ua.NodeId(ua.ObjectIds.ObjectsFolder)
        refs = await c.get_node(nid).get_references(
            refs=ua.ObjectIds.HierarchicalReferences, direction=ua.BrowseDirection.Forward, includesubtypes=True
        )
        items: list[BrowseItem] = []
        variables: list[tuple[BrowseItem, ua.NodeId]] = []
        for r in refs:
            child = r.NodeId
            nc = NODE_CLASSES.get(r.NodeClass.value if hasattr(r.NodeClass, "value") else r.NodeClass)
            item = BrowseItem(
                address=self.stable_address(child),
                name=r.BrowseName.Name,
                display_name=r.DisplayName.Text,
                node_class=nc,
                has_children=nc in ("Object", "ObjectType", "View", "Variable"),
                extra={"node_id": child.to_string()},
            )
            items.append(item)
            if nc == "Variable":
                variables.append((item, child))
        if variables:
            params = ua.ReadParameters()
            for _, vid in variables:
                rv = ua.ReadValueId()
                rv.NodeId = vid
                rv.AttributeId = ua.AttributeIds.DataType
                params.NodesToRead.append(rv)
            for (item, _), dv in zip(variables, await c.uaclient.read(params), strict=True):
                if dv.Value is not None and isinstance(dv.Value.Value, ua.NodeId):
                    dt = dv.Value.Value
                    item.datatype = (ua.ObjectIdNames.get(dt.Identifier) if dt.NamespaceIndex == 0
                                     else self.stable_address(dt))
        return items


    # -- events -------------------------------------------------------------------

    async def _subscribe_events(self, address: str, options: dict[str, Any], sink: Sink) -> Subscription:
        self._client()
        nid = self.node_id(address[len(EVENTS_PREFIX):])
        fields = list(options.get("fields") or DEFAULT_EVENT_FIELDS)
        if not all(isinstance(f, str) and f for f in fields):
            raise invalid_address(address, "fields must be a list of event field names")
        if "Time" not in fields:
            fields.append("Time")
        ef = ua.EventFilter()
        for name in fields:
            op = ua.SimpleAttributeOperand()
            op.TypeDefinitionId = ua.NodeId(ua.ObjectIds.BaseEventType)
            op.BrowsePath = [ua.QualifiedName(part, 0) for part in name.split("/")]
            op.AttributeId = ua.AttributeIds.Value
            ef.SelectClauses.append(op)
        handle = self._next_handle
        self._next_handle += 1
        rv = ua.ReadValueId()
        rv.NodeId = nid
        rv.AttributeId = ua.AttributeIds.EventNotifier
        mparams = ua.MonitoringParameters()
        mparams.ClientHandle = handle
        mparams.SamplingInterval = 0
        mparams.QueueSize = int(options.get("queue_size", 100))
        mparams.DiscardOldest = True
        mparams.Filter = ef
        req = ua.MonitoredItemCreateRequest()
        req.ItemToMonitor = rv
        req.MonitoringMode = ua.MonitoringMode.Reporting
        req.RequestedParameters = mparams
        (res,) = await self._sub.create_monitored_items([req])
        if isinstance(res, ua.StatusCode):
            res.check()
        server_handle = res
        self._events[server_handle] = _EventSub(address, sink, fields, int(options.get("min_severity", 0)))
        sub = self._sub

        async def close() -> None:
            self._events.pop(server_handle, None)
            if self.client is not None:
                with contextlib.suppress(Exception):
                    await sub.unsubscribe(server_handle)

        return CallbackSubscription(close)

    def _on_event(self, event: Any) -> None:
        es = self._events.get(getattr(event, "server_handle", None))
        if es is None:
            return
        values = {name: jsonable(getattr(event, name.replace("/", "_"), None)) for name in es.fields}
        sev = values.get("Severity")
        if es.min_severity and (not isinstance(sev, int) or sev < es.min_severity):
            return
        ts = getattr(event, "Time", None)
        es.sink(es.address, ValueRecord(values, Quality.GOOD,
                                        source_ts=_aware(ts) if isinstance(ts, datetime) else None))

    # -- methods ------------------------------------------------------------------

    async def _datatype_variant(self, dt: ua.NodeId) -> ua.VariantType | None:
        """The builtin type a data type is encoded as (walking up HasSubtype), or None for structures."""
        key = dt.to_string()
        if key in self._dtypes:
            return self._dtypes[key]
        cur, vt = dt, None
        for _ in range(8):
            if cur.NamespaceIndex == 0 and isinstance(cur.Identifier, int):
                if cur.Identifier == ua.ObjectIds.Enumeration:
                    vt = ua.VariantType.Int32
                    break
                if cur.Identifier == ua.ObjectIds.Structure:
                    break
                if 1 <= cur.Identifier <= 25:
                    vt = ua.VariantType(cur.Identifier)
                    break
            parents = await self._client().get_node(cur).get_references(
                refs=ua.ObjectIds.HasSubtype, direction=ua.BrowseDirection.Inverse)
            if not parents:
                break
            cur = parents[0].NodeId
        self._dtypes[key] = vt
        return vt

    async def _arguments(self, method: ua.NodeId, prop: str) -> list[ua.Argument]:
        try:
            node = await self._client().get_node(method).get_child([f"0:{prop}"])
        except ua.UaStatusCodeError:
            return []
        return list(await node.read_value() or [])

    async def _parent(self, method: ua.NodeId) -> ua.NodeId:
        refs = await self._client().get_node(method).get_references(
            refs=ua.ObjectIds.HasComponent, direction=ua.BrowseDirection.Inverse)
        if not refs:
            raise HubError("invalid_arguments", "the method has no parent object; give \"object\"", 422,
                           [{"pointer": "/object", "message": "required for this method"}])
        return refs[0].NodeId

    def _type_name(self, dt: ua.NodeId) -> str:
        if dt.NamespaceIndex == 0 and isinstance(dt.Identifier, int):
            return ua.ObjectIdNames.get(dt.Identifier, dt.to_string())
        return self.stable_address(dt)

    async def call(self, method: str, obj: str | None, args: list[Any] | dict[str, Any],
                   options: dict[str, Any]) -> CallResult:
        c = self._client()
        try:
            mid = self.node_id(method)
            oid = self.node_id(obj) if obj else await self._parent(mid)
        except ua.UaStatusCodeError:
            raise HubError("not_found", f"unknown node in {method!r}/{obj!r}", 404) from None
        inputs = await self._arguments(mid, "InputArguments")
        outputs = await self._arguments(mid, "OutputArguments")
        names = [a.Name for a in inputs]
        if isinstance(args, dict):
            unknown = sorted(set(args) - set(names))
            missing = [n for n in names if n not in args]
            if unknown or missing:
                errs = [{"pointer": f"/args/{n}", "message": "unknown argument"} for n in unknown]
                errs += [{"pointer": f"/args/{n}", "message": "missing argument"} for n in missing]
                raise HubError("invalid_arguments", f"{method} takes ({', '.join(names)})", 422, errs)
            ordered = [args[n] for n in names]
        else:
            if len(args) != len(inputs):
                raise HubError("invalid_arguments",
                               f"{method} takes {len(inputs)} argument(s) ({', '.join(names)}), got {len(args)}",
                               422, [{"pointer": "/args", "message": f"expected {len(inputs)} arguments"}])
            ordered = list(args)
        variants = []
        for i, (arg, value) in enumerate(zip(inputs, ordered, strict=True)):
            pointer = f"/args/{arg.Name if isinstance(args, dict) else i}"
            vt = await self._datatype_variant(arg.DataType)
            if vt is None:
                raise HubError("invalid_arguments", f"argument {arg.Name}: structured types are not supported yet",
                               422, [{"pointer": pointer, "message": "structured type"}])
            is_array = arg.ValueRank is not None and arg.ValueRank >= 1
            if is_array and not isinstance(value, list):
                raise HubError("type_mismatch", f"argument {arg.Name} must be an array", 422,
                               [{"pointer": pointer, "message": "expected an array"}])
            try:
                raw = _to_ua(value, vt)
            except ValueError as exc:
                raise HubError("type_mismatch", f"argument {arg.Name}: {exc}", 422,
                               [{"pointer": pointer, "message": str(exc)}]) from None
            variants.append(ua.Variant(raw, vt, is_array=is_array))
        req = ua.CallMethodRequest()
        req.ObjectId = oid
        req.MethodId = mid
        req.InputArguments = variants
        timeout = options.get("timeout_ms", self.config.get("call_timeout_ms", 10000)) / 1000
        try:
            (res,) = await asyncio.wait_for(c.uaclient.call([req]), timeout)
        except TimeoutError:
            raise HubError("method_timeout", f"{method} did not return within {timeout:g}s", 504) from None
        code = res.StatusCode
        if not code.is_good():
            if code.value == ua.StatusCodes.BadUserAccessDenied:
                raise HubError("forbidden", f"the server refused the call: {code.name}", 403)
            detail = [{"pointer": f"/args/{i}", "message": r.name}
                      for i, r in enumerate(res.InputArgumentResults or []) if not r.is_good()]
            raise HubError("method_failed", f"{method} failed: {code.name}", 502, detail)
        values = [jsonable(v.Value) for v in (res.OutputArguments or [])]
        return CallResult(values, [a.Name for a in outputs][: len(values)], code.name or "Good")

    # -- history and node details ---------------------------------------------------

    async def history(self, address: str, start: datetime | None, end: datetime | None,
                      limit: int) -> list[ValueRecord]:
        node = self._client().get_node(self.node_id(address))
        start = start or datetime(1970, 1, 1, tzinfo=UTC)
        end = end or (datetime.now(UTC) + timedelta(days=1))
        try:
            values = await node.read_raw_history(start, end, numvalues=limit)
        except ua.UaStatusCodeError as exc:
            raise HubError("history_unavailable", f"no history for {address}: {exc.code.name if hasattr(exc.code, 'name') else exc}",
                           409) from None
        out = [self._record(dv) for dv in values if dv.Value is not None and dv.Value.Value is not None]
        out.sort(key=lambda r: r.source_ts or datetime.min.replace(tzinfo=UTC))
        return out

    async def describe(self, address: str) -> dict[str, Any]:
        c = self._client()
        try:
            nid = self.node_id(address)
        except ua.UaStatusCodeError:
            raise HubError("not_found", f"unknown namespace in {address}", 404) from None
        attrs = [ua.AttributeIds.NodeClass, ua.AttributeIds.BrowseName, ua.AttributeIds.DisplayName,
                 ua.AttributeIds.Description, ua.AttributeIds.DataType, ua.AttributeIds.ValueRank,
                 ua.AttributeIds.AccessLevel, ua.AttributeIds.UserAccessLevel, ua.AttributeIds.Historizing,
                 ua.AttributeIds.Executable, ua.AttributeIds.UserExecutable]
        params = ua.ReadParameters()
        for a in attrs:
            rv = ua.ReadValueId()
            rv.NodeId = nid
            rv.AttributeId = a
            params.NodesToRead.append(rv)
        dvs = await c.uaclient.read(params)
        got = {a: (dv.Value.Value if dv.StatusCode.is_good() and dv.Value is not None else None)
               for a, dv in zip(attrs, dvs, strict=True)}
        if got[ua.AttributeIds.NodeClass] is None:
            raise HubError("not_found", f"node {address} does not exist", 404)
        nc = ua.NodeClass(got[ua.AttributeIds.NodeClass]).name
        bn = got[ua.AttributeIds.BrowseName]
        out: dict[str, Any] = {
            "address": self.stable_address(nid),
            "node_id": nid.to_string(),
            "node_class": nc,
            "browse_name": bn.Name if bn else None,
            "display_name": jsonable(got[ua.AttributeIds.DisplayName]),
            "description": jsonable(got[ua.AttributeIds.Description]) or None,
        }
        if nc in ("Variable", "VariableType"):
            dt = got[ua.AttributeIds.DataType]
            out.update({
                "datatype": self._type_name(dt) if dt is not None else None,
                "value_rank": got[ua.AttributeIds.ValueRank],
                "access": _access(got[ua.AttributeIds.AccessLevel]),
                "user_access": _access(got[ua.AttributeIds.UserAccessLevel]),
                "historizing": bool(got[ua.AttributeIds.Historizing]),
            })
        if nc == "Method":
            def args(lst: list[ua.Argument]) -> list[dict[str, Any]]:
                return [{"name": a.Name, "datatype": self._type_name(a.DataType), "value_rank": a.ValueRank,
                         "description": jsonable(a.Description) or None} for a in lst]

            out.update({
                "executable": bool(got[ua.AttributeIds.UserExecutable]),
                "input_arguments": args(await self._arguments(nid, "InputArguments")),
                "output_arguments": args(await self._arguments(nid, "OutputArguments")),
            })
        return out


def _aware(d: datetime | None) -> datetime | None:
    if d is None:
        return None
    return d if d.tzinfo else d.replace(tzinfo=UTC)
