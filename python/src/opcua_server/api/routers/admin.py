from __future__ import annotations

import json
import tempfile
from pathlib import Path
from typing import Any

from fastapi import APIRouter, Body, Depends, HTTPException, Query

from ... import config as cfg_mod
from ... import docker_runner as dr
from ..deps import get_gateway, get_settings
from ..models import (
    ConfigRenderRequest,
    HealthResponse,
    LifecycleResponse,
    ServerDownRequest,
    ServerUpRequest,
    ValidateResult,
)
from ..opcua_client import OpcuaGateway
from ..security import require_api_key
from ..settings import ApiSettings

router = APIRouter(prefix="/api/v1/admin", tags=["admin"])


def _repo_root(settings: ApiSettings) -> Path:
    if settings.repo_root:
        return Path(settings.repo_root)
    p = Path(__file__).resolve()
    for parent in p.parents:
        if (parent / "docker" / "Dockerfile").exists():
            return parent
    return Path.cwd()


def _require_lifecycle(settings: ApiSettings) -> None:
    if not settings.enable_lifecycle:
        raise HTTPException(status_code=403, detail="lifecycle endpoints are disabled")


@router.get("/profiles")
async def profiles() -> dict[str, list[str]]:
    return {"profiles": list(cfg_mod.PROFILES)}


@router.post("/config/render")
async def render_config(body: ConfigRenderRequest) -> dict[str, Any]:
    try:
        return cfg_mod.render(
            body.profile,
            port=body.port,
            security=body.security,
            users=body.users,
            simulators=body.simulators,
            nodesets=body.nodesets,
            log_level=body.log_level,
        )
    except ValueError as exc:
        raise HTTPException(status_code=422, detail=str(exc)) from exc


@router.post("/config/validate", response_model=ValidateResult)
async def validate_config(cfg: dict[str, Any] = Body(...)) -> ValidateResult:
    return ValidateResult(errors=cfg_mod.validate(cfg))


@router.post(
    "/server/up",
    response_model=LifecycleResponse,
    dependencies=[Depends(require_api_key)],
)
async def server_up(
    body: ServerUpRequest, settings: ApiSettings = Depends(get_settings)
) -> LifecycleResponse:
    _require_lifecycle(settings)
    repo = _repo_root(settings)

    if body.compose:
        try:
            dr.compose_up(repo, body.profile, detach=body.detach)
        except dr.DockerError as exc:
            raise HTTPException(status_code=502, detail=str(exc)) from exc
        return LifecycleResponse(name=body.name, status="compose-up")

    try:
        rendered = cfg_mod.render(
            body.profile,
            port=body.port,
            security=body.security,
            users=body.users,
            simulators=body.simulators,
            nodesets=body.nodesets,
            log_level=body.log_level,
        )
    except ValueError as exc:
        raise HTTPException(status_code=422, detail=str(exc)) from exc

    port = (rendered.get("endpoint") or {}).get("port", 4840)
    tmp = tempfile.NamedTemporaryFile(
        mode="w", suffix=".json", delete=False, encoding="utf-8"
    )
    json.dump(rendered, tmp, indent=2)
    tmp.flush()
    tmp.close()

    nodeset_mounts = [Path(p).resolve() for p in (body.nodesets or [])]
    try:
        dr.run_container(
            image=body.image,
            name=body.name,
            port=port,
            config_path=Path(tmp.name),
            nodeset_mounts=nodeset_mounts,
            detach=body.detach,
        )
    except dr.DockerError as exc:
        raise HTTPException(status_code=502, detail=str(exc)) from exc
    return LifecycleResponse(
        name=body.name,
        status="started",
        endpoint=f"opc.tcp://localhost:{port}",
    )


@router.post(
    "/server/down",
    response_model=LifecycleResponse,
    dependencies=[Depends(require_api_key)],
)
async def server_down(
    body: ServerDownRequest, settings: ApiSettings = Depends(get_settings)
) -> LifecycleResponse:
    _require_lifecycle(settings)
    if body.compose:
        dr.compose_down(_repo_root(settings), body.profile)
    else:
        dr.stop_container(body.name)
    return LifecycleResponse(name=body.name, status="stopped")


@router.get("/server/health", response_model=HealthResponse)
async def server_health(
    name: str = Query(default="opcua-server"),
    gw: OpcuaGateway = Depends(get_gateway),
) -> HealthResponse:
    try:
        docker_health = dr.inspect_health(name)
    except dr.DockerError:
        docker_health = "unknown"
    return HealthResponse(
        name=name,
        docker_health=docker_health,
        opcua_connected=gw.connected,
    )


@router.get("/server/logs")
async def server_logs(
    name: str = Query(default="opcua-server"),
    tail: int = Query(default=200, ge=1, le=10000),
    settings: ApiSettings = Depends(get_settings),
) -> dict[str, str]:
    _require_lifecycle(settings)
    try:
        res = dr.run(["logs", "--tail", str(tail), name], check=False, capture=True)
    except dr.DockerError as exc:
        raise HTTPException(status_code=502, detail=str(exc)) from exc
    return {"name": name, "logs": (res.stdout or "") + (res.stderr or "")}
