from __future__ import annotations

import logging
from contextlib import asynccontextmanager
from typing import Optional

from fastapi import Depends, FastAPI

from .. import __version__
from .deps import get_gateway
from .opcua_client import OpcuaGateway
from .routers import address_space, admin
from .settings import ApiSettings

logging.basicConfig(level=logging.INFO)


def create_app(settings: Optional[ApiSettings] = None) -> FastAPI:
    settings = settings or ApiSettings()

    @asynccontextmanager
    async def lifespan(app: FastAPI):
        gateway = OpcuaGateway(settings)
        app.state.settings = settings
        app.state.gateway = gateway
        await gateway.start()
        try:
            yield
        finally:
            await gateway.stop()

    app = FastAPI(
        title="OPC UA Ramp Server API",
        version=__version__,
        summary="REST gateway controlling the OPC UA server (also usable over OPC UA).",
        lifespan=lifespan,
    )
    # Make settings available before lifespan runs (e.g. for TestClient overrides).
    app.state.settings = settings

    app.include_router(address_space.router)
    app.include_router(admin.router)

    @app.get("/healthz", tags=["meta"])
    async def healthz():
        return {"status": "ok"}

    @app.get("/readyz", tags=["meta"])
    async def readyz(gw: OpcuaGateway = Depends(get_gateway)):
        return {"status": "ready" if gw.connected else "unavailable", "connected": gw.connected}

    @app.get("/api/v1/version", tags=["meta"])
    async def version():
        return {"version": __version__}

    return app


app = create_app()
