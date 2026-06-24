from __future__ import annotations

import asyncio
import json
from typing import Optional

from fastapi import APIRouter, Depends, HTTPException, Query, Request
from sse_starlette.sse import EventSourceResponse

from ..deps import get_gateway
from ..errors import GatewayNotConnected, opcua_error_to_http
from ..models import (
    BrowseResult,
    HistoryResult,
    MethodCallRequest,
    MethodCallResponse,
    NodeValue,
    WriteRequest,
)
from ..opcua_client import OpcuaGateway
from ..security import require_api_key

router = APIRouter(prefix="/api/v1", tags=["address-space"])


def _handle(exc: Exception) -> HTTPException:
    if isinstance(exc, GatewayNotConnected):
        return HTTPException(status_code=503, detail=str(exc))
    if isinstance(exc, asyncio.TimeoutError):
        return HTTPException(status_code=504, detail="OPC UA request timed out")
    if isinstance(exc, HTTPException):
        return exc
    return opcua_error_to_http(exc)


@router.get("/nodes", response_model=BrowseResult)
async def browse(
    root: Optional[str] = Query(default=None, description="NodeId to browse; defaults to Objects"),
    gw: OpcuaGateway = Depends(get_gateway),
) -> BrowseResult:
    try:
        return await gw.browse(root)
    except Exception as exc:  # noqa: BLE001
        raise _handle(exc) from exc


@router.get("/nodes/{node_id:path}/value", response_model=NodeValue)
async def read_value(node_id: str, gw: OpcuaGateway = Depends(get_gateway)) -> NodeValue:
    try:
        return await gw.read(node_id)
    except Exception as exc:  # noqa: BLE001
        raise _handle(exc) from exc


@router.put(
    "/nodes/{node_id:path}/value",
    response_model=NodeValue,
    dependencies=[Depends(require_api_key)],
)
async def write_value(
    node_id: str, body: WriteRequest, gw: OpcuaGateway = Depends(get_gateway)
) -> NodeValue:
    try:
        return await gw.write(node_id, body.value, body.data_type)
    except Exception as exc:  # noqa: BLE001
        raise _handle(exc) from exc


@router.post(
    "/nodes/{node_id:path}/call",
    response_model=MethodCallResponse,
    dependencies=[Depends(require_api_key)],
)
async def call_method(
    node_id: str, body: MethodCallRequest, gw: OpcuaGateway = Depends(get_gateway)
) -> MethodCallResponse:
    try:
        outputs = await gw.call_method(node_id, body.method, body.args)
        return MethodCallResponse(outputs=outputs)
    except Exception as exc:  # noqa: BLE001
        raise _handle(exc) from exc


@router.get("/nodes/{node_id:path}/history", response_model=HistoryResult)
async def read_history(
    node_id: str,
    start: Optional[str] = Query(default=None),
    end: Optional[str] = Query(default=None),
    limit: int = Query(default=100, ge=1, le=10000),
    gw: OpcuaGateway = Depends(get_gateway),
) -> HistoryResult:
    try:
        return await gw.history_read(node_id, start, end, limit)
    except Exception as exc:  # noqa: BLE001
        raise _handle(exc) from exc


@router.get("/subscriptions/stream")
async def subscribe_stream(
    request: Request,
    node_id: list[str] = Query(..., description="One or more NodeIds to monitor"),
    interval_ms: int = Query(default=200, ge=50),
    gw: OpcuaGateway = Depends(get_gateway),
) -> EventSourceResponse:
    async def event_gen():
        try:
            async for ev in gw.subscribe(node_id, interval_ms):
                if await request.is_disconnected():
                    break
                yield {"event": "datachange", "data": json.dumps(ev.model_dump())}
        except GatewayNotConnected as exc:
            yield {"event": "error", "data": json.dumps({"detail": str(exc)})}

    return EventSourceResponse(event_gen())
