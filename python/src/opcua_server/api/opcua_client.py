from __future__ import annotations

import asyncio
import logging
from collections.abc import AsyncIterator
from typing import Any, Optional

from asyncua import Client, ua

from .errors import GatewayNotConnected
from .models import (
    BrowseResult,
    HistoryResult,
    HistorySample,
    MethodArg,
    NodeSummary,
    NodeValue,
)
from .settings import ApiSettings

logger = logging.getLogger("opcua_server.api.gateway")

# AccessLevel bit flags (OPC UA Part 3).
_ACCESS_BITS = [
    (0x01, "CurrentRead"),
    (0x02, "CurrentWrite"),
    (0x04, "HistoryRead"),
    (0x08, "HistoryWrite"),
]


def _access_level_names(mask: int) -> list[str]:
    return [name for bit, name in _ACCESS_BITS if mask & bit]


def _isoformat(dt: Any) -> Optional[str]:
    if dt is None:
        return None
    try:
        return dt.isoformat()
    except AttributeError:
        return str(dt)


class OpcuaGateway:
    """Owns a single long-lived asyncua client to the upstream OPC UA server.

    asyncua sessions are not safe for concurrent in-flight requests, so all
    read/write/call operations are serialized behind ``self._lock``. A background
    task keeps the connection alive and reconnects with backoff.
    """

    def __init__(self, settings: ApiSettings):
        self._settings = settings
        self._client: Optional[Client] = None
        self._lock = asyncio.Lock()
        self._connected = False
        self._demo_ns: Optional[int] = None
        self._reconnect_task: Optional[asyncio.Task] = None
        self._stopping = False

    # --- lifecycle ---

    async def start(self) -> None:
        self._stopping = False
        await self._try_connect()
        self._reconnect_task = asyncio.create_task(self._reconnect_loop())

    async def stop(self) -> None:
        self._stopping = True
        if self._reconnect_task is not None:
            self._reconnect_task.cancel()
            try:
                await self._reconnect_task
            except asyncio.CancelledError:
                pass
        await self._disconnect()

    @property
    def connected(self) -> bool:
        return self._connected

    async def _build_client(self) -> Client:
        s = self._settings
        client = Client(url=s.opcua_url)
        if s.opcua_username:
            client.set_user(s.opcua_username)
        if s.opcua_password:
            client.set_password(s.opcua_password)
        policy = s.opcua_security_policy
        if policy and policy != "None":
            from asyncua.crypto.security_policies import SecurityPolicyBasic256Sha256

            cert = s.opcua_server_cert or ""
            await client.set_security(
                SecurityPolicyBasic256Sha256,
                certificate=cert,
                private_key="",
                server_certificate=cert or None,
            )
        return client

    async def _try_connect(self) -> bool:
        try:
            client = await self._build_client()
            await client.connect()
            self._client = client
            try:
                self._demo_ns = await client.get_namespace_index(self._settings.demo_ns_uri)
            except Exception:  # noqa: BLE001 — demo namespace is optional
                self._demo_ns = None
            self._connected = True
            logger.info("connected to %s (demo ns=%s)", self._settings.opcua_url, self._demo_ns)
            return True
        except Exception as exc:  # noqa: BLE001
            self._connected = False
            self._client = None
            logger.warning("connect to %s failed: %s", self._settings.opcua_url, exc)
            return False

    async def _disconnect(self) -> None:
        self._connected = False
        client, self._client = self._client, None
        if client is not None:
            try:
                await client.disconnect()
            except Exception:  # noqa: BLE001
                pass

    async def _reconnect_loop(self) -> None:
        backoff = 1.0
        while not self._stopping:
            await asyncio.sleep(backoff)
            if self._connected and self._client is not None:
                # Lightweight liveness probe.
                try:
                    async with self._lock:
                        await self._client.nodes.server_state.read_value()
                    backoff = 1.0
                    continue
                except Exception:  # noqa: BLE001
                    logger.warning("connection lost; will reconnect")
                    await self._disconnect()
            ok = await self._try_connect()
            backoff = 1.0 if ok else min(backoff * 2, 30.0)

    # --- helpers ---

    def _require_client(self) -> Client:
        if not self._connected or self._client is None:
            raise GatewayNotConnected("OPC UA server not connected")
        return self._client

    def _resolve_node_id(self, node_id: str) -> str:
        """Expand the friendly ``ns=demo;`` alias to the resolved namespace index."""
        if self._demo_ns is not None and node_id.startswith("ns=demo;"):
            return f"ns={self._demo_ns};" + node_id[len("ns=demo;"):]
        return node_id

    def _variant(self, value: Any, data_type: Optional[str]) -> ua.Variant:
        vtype = ua.VariantType[data_type] if data_type else None
        return ua.Variant(value, vtype) if vtype is not None else ua.Variant(value)

    async def _with_timeout(self, coro):
        return await asyncio.wait_for(coro, timeout=self._settings.request_timeout_s)

    # --- operations ---

    async def browse(self, root: Optional[str]) -> BrowseResult:
        async with self._lock:
            client = self._require_client()
            parent = (
                client.get_node(self._resolve_node_id(root))
                if root
                else client.nodes.objects
            )

            async def _collect() -> list[NodeSummary]:
                out: list[NodeSummary] = []
                for child in await parent.get_children():
                    bn = await child.read_browse_name()
                    nclass = await child.read_node_class()
                    data_type = None
                    access: list[str] = []
                    if nclass == ua.NodeClass.Variable:
                        try:
                            vt = await child.read_data_type_as_variant_type()
                            data_type = vt.name
                        except Exception:  # noqa: BLE001
                            data_type = None
                        try:
                            mask = await child.read_attribute(ua.AttributeIds.AccessLevel)
                            access = _access_level_names(int(mask.Value.Value))
                        except Exception:  # noqa: BLE001
                            access = []
                    try:
                        dn = await child.read_display_name()
                        display = dn.Text or bn.Name
                    except Exception:  # noqa: BLE001
                        display = bn.Name
                    out.append(
                        NodeSummary(
                            node_id=child.nodeid.to_string(),
                            browse_name=f"{bn.NamespaceIndex}:{bn.Name}",
                            display_name=display,
                            node_class=nclass.name,
                            data_type=data_type,
                            access_level=access,
                        )
                    )
                return out

            nodes = await self._with_timeout(_collect())
            root_id = parent.nodeid.to_string()
        return BrowseResult(root=root_id, nodes=nodes)

    async def read(self, node_id: str) -> NodeValue:
        async with self._lock:
            client = self._require_client()
            node = client.get_node(self._resolve_node_id(node_id))

            async def _read() -> NodeValue:
                dv = await node.read_data_value()
                vt = dv.Value.VariantType.name if dv.Value.VariantType is not None else None
                return NodeValue(
                    node_id=node.nodeid.to_string(),
                    value=dv.Value.Value,
                    data_type=vt,
                    status_code=dv.StatusCode.name if dv.StatusCode else "Good",
                    source_timestamp=_isoformat(dv.SourceTimestamp),
                )

            return await self._with_timeout(_read())

    async def write(self, node_id: str, value: Any, data_type: Optional[str]) -> NodeValue:
        async with self._lock:
            client = self._require_client()
            node = client.get_node(self._resolve_node_id(node_id))

            async def _write() -> None:
                vtype_name = data_type
                if vtype_name is None:
                    vt = await node.read_data_type_as_variant_type()
                    vtype_name = vt.name
                variant = self._variant(value, vtype_name)
                await node.write_value(ua.DataValue(variant))

            await self._with_timeout(_write())
        # Read-back outside the same critical section is fine; read() re-locks.
        return await self.read(node_id)

    async def call_method(
        self, node_id: str, method: str, args: list[MethodArg]
    ) -> list[Any]:
        async with self._lock:
            client = self._require_client()
            parent = client.get_node(self._resolve_node_id(node_id))
            method_node = client.get_node(self._resolve_node_id(method))
            variants = [self._variant(a.value, a.data_type) for a in args]

            async def _call() -> list[Any]:
                result = await parent.call_method(method_node, *variants)
                if result is None:
                    return []
                return list(result) if isinstance(result, (list, tuple)) else [result]

            return await self._with_timeout(_call())

    async def history_read(
        self, node_id: str, start: Any, end: Any, limit: int
    ) -> HistoryResult:
        async with self._lock:
            client = self._require_client()
            node = client.get_node(self._resolve_node_id(node_id))

            async def _hist() -> list[HistorySample]:
                values = await node.read_raw_history(start, end, limit)
                return [
                    HistorySample(
                        value=dv.Value.Value,
                        status_code=dv.StatusCode.name if dv.StatusCode else "Good",
                        source_timestamp=_isoformat(dv.SourceTimestamp),
                    )
                    for dv in values
                ]

            samples = await self._with_timeout(_hist())
            resolved = node.nodeid.to_string()
        return HistoryResult(node_id=resolved, samples=samples)

    async def subscribe(
        self, node_ids: list[str], interval_ms: int
    ) -> AsyncIterator[NodeValue]:
        """Yield NodeValue events as monitored items change. Caller owns the loop."""
        queue: asyncio.Queue = asyncio.Queue()

        class _Handler:
            def datachange_notification(self, node, value, data):  # noqa: ANN001
                src = None
                try:
                    src = data.monitored_item.Value.SourceTimestamp
                except Exception:  # noqa: BLE001
                    src = None
                queue.put_nowait(
                    NodeValue(
                        node_id=node.nodeid.to_string(),
                        value=value,
                        source_timestamp=_isoformat(src),
                    )
                )

        async with self._lock:
            client = self._require_client()
            sub = await client.create_subscription(interval_ms, _Handler())
            nodes = [client.get_node(self._resolve_node_id(n)) for n in node_ids]
            for node in nodes:
                await sub.subscribe_data_change(node)

        try:
            while True:
                yield await queue.get()
        finally:
            try:
                await sub.delete()
            except Exception:  # noqa: BLE001
                pass
