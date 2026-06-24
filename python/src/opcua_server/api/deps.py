from __future__ import annotations

from fastapi import Request

from .opcua_client import OpcuaGateway
from .settings import ApiSettings


def get_gateway(request: Request) -> OpcuaGateway:
    return request.app.state.gateway


def get_settings(request: Request) -> ApiSettings:
    return request.app.state.settings
