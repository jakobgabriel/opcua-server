"""The management API (FastAPI)."""

from __future__ import annotations

import asyncio
import fnmatch
import hmac
import json
import logging
from collections.abc import AsyncIterator
from contextlib import asynccontextmanager
from typing import Any

from fastapi import Body, Depends, FastAPI, Query, Request
from fastapi.exceptions import RequestValidationError
from fastapi.openapi.utils import get_openapi
from fastapi.responses import JSONResponse, Response, StreamingResponse
from starlette.exceptions import HTTPException as StarletteHTTPException

from .. import __version__
from ..bridges.manager import bridge_schema
from ..config import hash_token
from ..connectors.registry import full_config_schema
from ..errors import HubError
from ..hub import Hub
from ..tags import paginate
from ..values import Capability, ValueRecord, parse_ts
from .models import (
    BatchIn,
    CallIn,
    ConnectorIn,
    ConnectorPatch,
    ConnectorReplace,
    ReadIn,
    RouteIn,
    TagIn,
    TagUpdate,
    ValueIn,
    WriteIn,
    route_spec,
)

log = logging.getLogger(__name__)

PREFIX = "/api/v1"
ROLES = {"viewer": 0, "operator": 1, "admin": 2}
PROBLEM = "application/problem+json"


def problem(status: int, code: str, title: str, errors: list[dict[str, str]] | None = None,
            extra: dict[str, Any] | None = None) -> JSONResponse:
    body: dict[str, Any] = {
        "type": f"https://github.com/jakobgabriel/opcua-server/blob/main/docs/rest-api.md#{code}",
        "title": title,
        "status": status,
        "code": code,
    }
    if errors:
        body["errors"] = errors
    if extra:
        body.update(extra)
    return JSONResponse(body, status_code=status, media_type=PROBLEM)


def _record(body: ValueIn) -> ValueRecord:
    ts = parse_ts(body.source_ts) if body.source_ts else None
    if body.source_ts and ts is None:
        raise HubError("invalid_request", "source_ts is not RFC 3339", 422,
                       [{"pointer": "/source_ts", "message": "not RFC 3339"}])
    return ValueRecord(body.value, body.quality, source_ts=ts, origin="api").stamped()


def create_app(hub: Hub, manage_lifecycle: bool = True) -> FastAPI:
    cfg = hub.cfg
    if not cfg.tokens and not cfg.allow_anonymous:
        raise HubError("invalid_config",
                       "the API needs hub.auth.tokens (or hub.auth.allow_anonymous: true)", 422,
                       [{"pointer": "/hub/auth", "message": "no tokens configured"}])
    if cfg.allow_anonymous:
        log.warning("hub.auth.allow_anonymous is true: the API accepts requests without a token")

    @asynccontextmanager
    async def lifespan(app: FastAPI) -> AsyncIterator[None]:
        if manage_lifecycle:
            await hub.start()
        try:
            yield
        finally:
            if manage_lifecycle:
                await hub.stop()

    app = FastAPI(
        title="opcua-server hub API",
        version=__version__,
        description="REST control plane for the opcua-server OPC UA server: tags, connectors, routes.",
        openapi_url=f"{PREFIX}/openapi.json",
        docs_url=f"{PREFIX}/docs" if cfg.docs_ui else None,
        redoc_url=None,
        lifespan=lifespan,
    )
    app.state.hub = hub

    # -- errors -----------------------------------------------------------------------

    @app.exception_handler(HubError)
    async def _hub_error(_: Request, exc: HubError) -> JSONResponse:
        return problem(exc.status, exc.code, exc.message, exc.errors, exc.extra)

    @app.exception_handler(RequestValidationError)
    async def _validation(_: Request, exc: RequestValidationError) -> JSONResponse:
        errors = []
        for e in exc.errors():
            loc = [str(p) for p in e.get("loc", ()) if p not in ("body", "query", "path")]
            errors.append({"pointer": "/" + "/".join(loc), "message": e.get("msg", "invalid")})
        return problem(422, "invalid_request", "request does not match the API schema", errors)

    @app.exception_handler(StarletteHTTPException)
    async def _http(_: Request, exc: StarletteHTTPException) -> JSONResponse:
        code = {404: "not_found", 405: "method_not_allowed"}.get(exc.status_code, "http_error")
        return problem(exc.status_code, code, str(exc.detail))

    # -- auth -----------------------------------------------------------------------------

    digests = [(t.sha256, t.role) for t in cfg.tokens]

    def role_of(request: Request) -> str | None:
        header = request.headers.get("authorization", "")
        if header.lower().startswith("bearer "):
            digest = hash_token(header[7:].strip())
            for d, role in digests:
                if hmac.compare_digest(d, digest):
                    return role
            raise HubError("unauthorized", "invalid token", 401)
        if cfg.allow_anonymous:
            return "admin"
        raise HubError("unauthorized", "missing bearer token", 401)

    def require(min_role: str):
        def dep(request: Request) -> str:
            role = role_of(request)
            if ROLES[role] < ROLES[min_role]:
                raise HubError("forbidden", f"this needs the {min_role} role", 403)
            return role

        return Depends(dep)

    viewer, operator, admin = require("viewer"), require("operator"), require("admin")

    # -- health ---------------------------------------------------------------------------

    @app.get("/healthz", tags=["health"])
    async def healthz() -> dict[str, str]:
        return {"status": "ok"}

    @app.get("/readyz", tags=["health"])
    async def readyz() -> JSONResponse:
        ok, failing = hub.readiness()
        return JSONResponse({"ready": ok, "failing": failing}, status_code=200 if ok else 503)

    # -- connector kinds ---------------------------------------------------------------

    @app.get(f"{PREFIX}/connector-kinds", tags=["connectors"], dependencies=[viewer])
    async def list_kinds() -> dict[str, Any]:
        return {"items": [hub.kinds.describe(k) for k in hub.kinds.all()]}

    @app.get(f"{PREFIX}/connector-kinds/{{kind}}", tags=["connectors"], dependencies=[viewer])
    async def get_kind(kind: str) -> dict[str, Any]:
        cls = hub.kinds.get(kind)
        return hub.kinds.describe(cls)

    # -- connectors ------------------------------------------------------------------------

    @app.get(f"{PREFIX}/connectors", tags=["connectors"], dependencies=[viewer])
    async def list_connectors(limit: int = 100, cursor: str | None = None, prefix: str | None = None) -> dict[str, Any]:
        keys, nxt = paginate([c.id for c in hub.connectors.all()], limit, cursor, prefix)
        return {"items": [hub.connectors.get(k).to_json() for k in keys], "next_cursor": nxt}

    @app.post(f"{PREFIX}/connectors", tags=["connectors"], status_code=201, dependencies=[admin])
    async def create_connector(body: ConnectorIn) -> dict[str, Any]:
        return (await hub.create_connector(body.model_dump())).to_json()

    @app.get(f"{PREFIX}/connectors/{{cid}}", tags=["connectors"], dependencies=[viewer])
    async def get_connector(cid: str) -> dict[str, Any]:
        return hub.connectors.get(cid).to_json()

    @app.put(f"{PREFIX}/connectors/{{cid}}", tags=["connectors"], dependencies=[admin])
    async def replace_connector(cid: str, body: ConnectorReplace) -> dict[str, Any]:
        spec = body.model_dump()
        if spec.get("kind") is None:
            spec.pop("kind")
        return (await hub.replace_connector(cid, spec)).to_json()

    @app.patch(f"{PREFIX}/connectors/{{cid}}", tags=["connectors"], dependencies=[admin])
    async def patch_connector(cid: str, body: ConnectorPatch) -> dict[str, Any]:
        return (await hub.patch_connector(cid, body.model_dump(exclude_none=True))).to_json()

    @app.delete(f"{PREFIX}/connectors/{{cid}}", tags=["connectors"], status_code=204, dependencies=[admin])
    async def delete_connector(cid: str, cascade: bool = False) -> Response:
        await hub.delete_connector(cid, cascade=cascade)
        return Response(status_code=204)

    @app.post(f"{PREFIX}/connectors/{{cid}}/start", tags=["connectors"], dependencies=[admin])
    async def start_connector(cid: str) -> dict[str, Any]:
        return (await hub.set_connector_enabled(cid, True)).status()

    @app.post(f"{PREFIX}/connectors/{{cid}}/stop", tags=["connectors"], dependencies=[admin])
    async def stop_connector(cid: str) -> dict[str, Any]:
        return (await hub.set_connector_enabled(cid, False)).status()

    @app.get(f"{PREFIX}/connectors/{{cid}}/status", tags=["connectors"], dependencies=[viewer])
    async def connector_status(cid: str) -> dict[str, Any]:
        return hub.connectors.get(cid).status()

    @app.get(f"{PREFIX}/connectors/{{cid}}/browse", tags=["connectors"], dependencies=[viewer])
    async def browse(cid: str, node: str | None = None) -> dict[str, Any]:
        items = await hub.connectors.get(cid).browse(node)
        return {"node": node, "items": [i.to_json() for i in items]}

    @app.post(f"{PREFIX}/connectors/{{cid}}/read", tags=["connectors"], dependencies=[viewer])
    async def read(cid: str, body: ReadIn) -> dict[str, Any]:
        inst = hub.connectors.get(cid)
        for a in body.addresses:
            inst.validate_address(a, "source")
        recs = await inst.read(body.addresses)
        return {"items": [{"address": a, **r.to_json()} for a, r in zip(body.addresses, recs, strict=True)]}

    @app.post(f"{PREFIX}/connectors/{{cid}}/write", tags=["connectors"], dependencies=[operator])
    async def write(cid: str, body: WriteIn) -> dict[str, Any]:
        inst = hub.connectors.get(cid)
        inst.validate_address(body.address, "target")
        await inst.write(body.address, _record(body), body.options)
        return {"ok": True}

    @app.post(f"{PREFIX}/connectors/{{cid}}/call", tags=["connectors"], dependencies=[operator])
    async def call(cid: str, body: CallIn) -> dict[str, Any]:
        """Invoke a method (capability ``call``); ``args`` by position or by argument name."""
        inst = hub.connectors.get(cid)
        inst.validate_address(body.method, "target")
        if body.object:
            inst.validate_address(body.object, "target")
        opts = {"timeout_ms": body.timeout_ms} if body.timeout_ms else {}
        return (await inst.call(body.method, body.object, body.args, opts)).to_json()

    @app.get(f"{PREFIX}/connectors/{{cid}}/node", tags=["connectors"], dependencies=[viewer])
    async def describe(cid: str, address: str) -> dict[str, Any]:
        """Attributes of one node; for methods also the input and output arguments."""
        inst = hub.connectors.get(cid)
        inst.validate_address(address, "source")
        return await inst.describe(address)

    @app.get(f"{PREFIX}/connectors/{{cid}}/history", tags=["connectors"], dependencies=[viewer])
    async def connector_history(cid: str, address: str, from_: str | None = Query(None, alias="from"),
                                to: str | None = None, limit: int = Query(1000, ge=1, le=10000)) -> dict[str, Any]:
        """Raw history of any node the connector reaches (capability ``history``)."""
        inst = hub.connectors.get(cid)
        inst.validate_address(address, "source")
        start, end = parse_ts(from_), parse_ts(to)
        if (from_ and start is None) or (to and end is None):
            raise HubError("invalid_request", "from/to must be RFC 3339", 422)
        recs = await inst.history(address, start, end, limit)
        return {"address": address, "items": [r.to_json() for r in recs]}

    @app.get(f"{PREFIX}/connectors/{{cid}}/events", tags=["connectors"], dependencies=[viewer],
             response_class=StreamingResponse, responses={200: {"content": {"text/event-stream": {}}}})
    async def connector_events(request: Request, cid: str, node: str = "i=2253", min_severity: int = 0,
                               heartbeat_s: float = 15.0) -> StreamingResponse:
        """Server-Sent Events (``event: opcua-event``) for the events of ``node`` (default: the Server object)."""
        inst = hub.connectors.get(cid)
        if not inst.has(Capability.EVENTS):
            raise HubError("capability_not_supported",
                           f"connector '{cid}' (kind {inst.kind}) does not support events", 409)
        address = f"events:{node}"
        inst.validate_address(address, "source")
        q: asyncio.Queue[ValueRecord] = asyncio.Queue(maxsize=1000)

        def sink(_addr: str, rec: Any) -> None:
            if isinstance(rec, ValueRecord) and not q.full():
                q.put_nowait(rec)

        key = await inst.subscribe(address, {"min_severity": min_severity}, sink)

        async def gen() -> AsyncIterator[bytes]:
            try:
                yield b": connected\n\n"
                while True:
                    try:
                        rec = await asyncio.wait_for(q.get(), timeout=heartbeat_s)
                    except TimeoutError:
                        if await request.is_disconnected():
                            return
                        yield b": keep-alive\n\n"
                        continue
                    yield f"event: opcua-event\ndata: {json.dumps(rec.value)}\n\n".encode()
            finally:
                await inst.unsubscribe(key)

        return StreamingResponse(gen(), media_type="text/event-stream",
                                 headers={"Cache-Control": "no-cache", "X-Accel-Buffering": "no"})

    @app.post(f"{PREFIX}/connectors/{{cid}}/inbound/{{path:path}}", tags=["connectors"], status_code=202)
    async def inbound(cid: str, path: str, request: Request) -> dict[str, Any]:
        """Webhook for connectors with the ``inbound`` capability; authenticated by ``X-Hub-Token``."""
        inst = hub.connectors.get(cid)
        try:
            body = await request.json()
        except ValueError:
            raise HubError("invalid_request", "body must be JSON", 400) from None
        await inst.inbound("/" + path, body, {k.lower(): v for k, v in request.headers.items()})
        return {"accepted": True}

    # -- tags ---------------------------------------------------------------------------------

    @app.get(f"{PREFIX}/tags", tags=["tags"], dependencies=[viewer])
    async def list_tags(limit: int = 100, cursor: str | None = None, prefix: str | None = None) -> dict[str, Any]:
        keys, nxt = paginate([t.name for t in hub.tags.all()], limit, cursor, prefix)
        return {"items": [hub.tags.get(k).to_json() for k in keys], "next_cursor": nxt}

    @app.post(f"{PREFIX}/tags", tags=["tags"], status_code=201, dependencies=[admin])
    async def create_tag(body: TagIn) -> dict[str, Any]:
        spec = body.model_dump(exclude_none=True)
        if "value" in body.model_fields_set:
            spec["value"] = body.value
        return (await hub.create_tag(spec)).to_json()

    @app.post(f"{PREFIX}/tags/values", tags=["tags"], status_code=207)
    async def batch(body: BatchIn, request: Request) -> dict[str, Any]:
        role = role_of(request)
        need = "operator" if body.writes else "viewer"
        if ROLES[role] < ROLES[need]:
            raise HubError("forbidden", f"this needs the {need} role", 403)
        results: list[dict[str, Any]] = []
        for name in body.reads:
            try:
                results.append({"name": name, "ok": True, **hub.tags.get(name).current.to_json()})
            except HubError as exc:
                results.append({"name": name, "ok": False, "code": exc.code, "error": exc.message})
        for w in body.writes:
            try:
                tag = hub.tags.write(w.name, _record(w))
                results.append({"name": w.name, "ok": True, **tag.current.to_json()})
            except HubError as exc:
                results.append({"name": w.name, "ok": False, "code": exc.code, "error": exc.message})
        return {"results": results}

    @app.get(f"{PREFIX}/tags/{{name:path}}/value", tags=["tags"], dependencies=[viewer])
    async def get_value(name: str) -> dict[str, Any]:
        return {"name": name, **hub.tags.get(name).current.to_json()}

    @app.put(f"{PREFIX}/tags/{{name:path}}/value", tags=["tags"], dependencies=[operator])
    async def put_value(name: str, body: ValueIn) -> dict[str, Any]:
        tag = hub.tags.write(name, _record(body))
        return {"name": name, **tag.current.to_json()}

    @app.get(f"{PREFIX}/tags/{{name:path}}/history", tags=["tags"], dependencies=[viewer])
    async def history(name: str, from_: str | None = Query(None, alias="from"), to: str | None = None,
                      limit: int = Query(1000, ge=1, le=10000)) -> dict[str, Any]:
        tag = hub.tags.get(name)
        if hub.local is None:
            raise HubError("history_disabled", "no local server", 409)
        start, end = parse_ts(from_), parse_ts(to)
        if (from_ and start is None) or (to and end is None):
            raise HubError("invalid_request", "from/to must be RFC 3339", 422)
        recs = await hub.local.history(tag, start, end, limit)
        return {"name": name, "items": [r.to_json() for r in recs]}

    @app.get(f"{PREFIX}/tags/{{name:path}}", tags=["tags"], dependencies=[viewer])
    async def get_tag(name: str) -> dict[str, Any]:
        return hub.tags.get(name).to_json()

    @app.put(f"{PREFIX}/tags/{{name:path}}", tags=["tags"], dependencies=[admin])
    async def replace_tag(name: str, body: TagUpdate) -> dict[str, Any]:
        return (await hub.replace_tag(name, body.model_dump(exclude_none=True))).to_json()

    @app.delete(f"{PREFIX}/tags/{{name:path}}", tags=["tags"], status_code=204, dependencies=[admin])
    async def delete_tag(name: str) -> Response:
        await hub.delete_tag(name)
        return Response(status_code=204)

    # -- routes ----------------------------------------------------------------------------------

    @app.get(f"{PREFIX}/routes", tags=["routes"], dependencies=[viewer])
    async def list_routes(limit: int = 100, cursor: str | None = None, prefix: str | None = None) -> dict[str, Any]:
        keys, nxt = paginate([r.id for r in hub.routes.all()], limit, cursor, prefix)
        return {"items": [hub.routes.get(k).to_json() for k in keys], "next_cursor": nxt}

    @app.post(f"{PREFIX}/routes", tags=["routes"], status_code=201, dependencies=[admin])
    async def create_route(body: RouteIn) -> dict[str, Any]:
        return (await hub.create_route(route_spec(body))).to_json()

    @app.get(f"{PREFIX}/routes/{{rid}}", tags=["routes"], dependencies=[viewer])
    async def get_route(rid: str) -> dict[str, Any]:
        return hub.routes.get(rid).to_json()

    @app.put(f"{PREFIX}/routes/{{rid}}", tags=["routes"], dependencies=[admin])
    async def replace_route(rid: str, body: RouteIn) -> dict[str, Any]:
        return (await hub.replace_route(rid, route_spec(body))).to_json()

    @app.delete(f"{PREFIX}/routes/{{rid}}", tags=["routes"], status_code=204, dependencies=[admin])
    async def delete_route(rid: str) -> Response:
        await hub.delete_route(rid)
        return Response(status_code=204)

    # -- bridges ----------------------------------------------------------------------------------

    bridge_body = Body(..., description="A bridge definition (schema `Bridge` in components)",
                       examples=[{"id": "uns-out", "type": "opcua-to-mqtt",
                                  "source": {"connector": "local", "roots": ["nsu=urn:opcua-server:demo;s=Demo"]},
                                  "target": {"connector": "broker1", "prefix": "acme/plant1"}}])

    @app.get(f"{PREFIX}/bridges", tags=["bridges"], dependencies=[viewer])
    async def list_bridges(limit: int = 100, cursor: str | None = None, prefix: str | None = None) -> dict[str, Any]:
        keys, nxt = paginate([b.id for b in hub.bridges.all()], limit, cursor, prefix)
        return {"items": [hub.bridges.get(k).to_json() for k in keys], "next_cursor": nxt}

    @app.post(f"{PREFIX}/bridges", tags=["bridges"], status_code=201, dependencies=[admin])
    async def create_bridge(body: dict[str, Any] = bridge_body) -> dict[str, Any]:
        return (await hub.create_bridge(body)).to_json()

    @app.get(f"{PREFIX}/bridges/{{bid}}", tags=["bridges"], dependencies=[viewer])
    async def get_bridge(bid: str) -> dict[str, Any]:
        return hub.bridges.get(bid).to_json()

    @app.put(f"{PREFIX}/bridges/{{bid}}", tags=["bridges"], dependencies=[admin])
    async def replace_bridge(bid: str, body: dict[str, Any] = bridge_body) -> dict[str, Any]:
        return (await hub.replace_bridge(bid, body)).to_json()

    @app.delete(f"{PREFIX}/bridges/{{bid}}", tags=["bridges"], status_code=204, dependencies=[admin])
    async def delete_bridge(bid: str) -> Response:
        await hub.delete_bridge(bid)
        return Response(status_code=204)

    @app.post(f"{PREFIX}/bridges/{{bid}}/resync", tags=["bridges"], status_code=202, dependencies=[operator])
    async def resync_bridge(bid: str) -> dict[str, Any]:
        return (await hub.bridges.resync(bid)).status()

    @app.get(f"{PREFIX}/bridges/{{bid}}/items", tags=["bridges"], dependencies=[viewer])
    async def bridge_items(bid: str, limit: int = 100, cursor: str | None = None,
                           prefix: str | None = None) -> dict[str, Any]:
        return hub.bridges.items(bid, limit, cursor, prefix)

    # -- stream -----------------------------------------------------------------------------------

    @app.get(f"{PREFIX}/stream", tags=["stream"], dependencies=[viewer],
             response_class=StreamingResponse,
             responses={200: {"content": {"text/event-stream": {}}}})
    async def stream(request: Request, tags: str | None = None, heartbeat_s: float = 15.0) -> StreamingResponse:
        """Server-Sent Events: ``tag`` events for value changes, ``connector`` and ``bridge`` events for
        state changes (a ``bridge`` event with a ``warning`` key reports e.g. ``write_failed``).

        ``tags`` is a comma-separated list of names; a trailing ``*`` matches a prefix.
        """
        patterns = [p.strip() for p in tags.split(",") if p.strip()] if tags else None
        q = hub.events.subscribe()

        def wanted(ev: dict[str, Any]) -> bool:
            if ev["type"] != "tag" or patterns is None:
                return True
            name = ev["data"]["name"]
            return any(fnmatch.fnmatchcase(name, p) for p in patterns)

        async def gen() -> AsyncIterator[bytes]:
            try:
                yield b": connected\n\n"
                while True:
                    try:
                        ev = await asyncio.wait_for(q.get(), timeout=heartbeat_s)
                    except TimeoutError:
                        if await request.is_disconnected():
                            return
                        yield b": keep-alive\n\n"
                        continue
                    if wanted(ev):
                        yield f"event: {ev['type']}\ndata: {json.dumps(ev['data'])}\n\n".encode()
            finally:
                hub.events.unsubscribe(q)

        return StreamingResponse(gen(), media_type="text/event-stream",
                                 headers={"Cache-Control": "no-cache", "X-Accel-Buffering": "no"})

    # -- OpenAPI: include every kind's config schema -------------------------------------------

    def custom_openapi() -> dict[str, Any]:
        if app.openapi_schema:
            return app.openapi_schema
        doc = get_openapi(title=app.title, version=app.version, description=app.description, routes=app.routes)
        doc["openapi"] = "3.1.0"
        comps = doc.setdefault("components", {})
        schemas = comps.setdefault("schemas", {})
        for kind in hub.kinds.all():
            schemas[f"ConnectorConfig_{kind.kind}"] = full_config_schema(kind)
        bs = bridge_schema()
        for name, sub in bs["$defs"].items():
            schemas[name] = json.loads(json.dumps(sub).replace('"#/$defs/', '"#/components/schemas/'))
        schemas["Bridge"] = {"$ref": "#/components/schemas/bridge"}
        comps.setdefault("securitySchemes", {})["bearer"] = {"type": "http", "scheme": "bearer"}
        doc["security"] = [{"bearer": []}]
        app.openapi_schema = doc
        return doc

    app.openapi = custom_openapi  # type: ignore[method-assign]
    return app
