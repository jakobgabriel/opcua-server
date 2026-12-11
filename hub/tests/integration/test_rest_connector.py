"""The ``rest`` connector against a local HTTP test server."""

from __future__ import annotations

import asyncio

import httpx
import pytest
import uvicorn
from fastapi import FastAPI, Request, Response

from opcua_ramp_hub.api.app import create_app
from opcua_ramp_hub.config import HubConfig
from opcua_ramp_hub.connectors.registry import KindRegistry
from opcua_ramp_hub.connectors.rest import RestConnector, parse_address
from opcua_ramp_hub.hub import Hub

from .conftest import free_port

pytestmark = pytest.mark.integration


class Remote:
    """A small MES-like API: GET /api/orders/current, POST /api/scrap (fails `fail` times first)."""

    def __init__(self):
        self.app = FastAPI()
        self.received: list = []
        self.fail = 0
        self.headers: list[dict] = []
        self.order = {"id": "A-17", "quantity": 120}

        @self.app.get("/api/orders/current")
        async def current(request: Request):
            self.headers.append(dict(request.headers))
            return self.order

        @self.app.post("/api/scrap")
        async def scrap(request: Request):
            if self.fail:
                self.fail -= 1
                return Response(status_code=503)
            self.received.append(await request.json())
            return {"ok": True}

        @self.app.post("/api/reject")
        async def reject():
            return Response(status_code=400)

    async def __aenter__(self):
        self.port = free_port()
        self.server = uvicorn.Server(uvicorn.Config(self.app, host="127.0.0.1", port=self.port, log_level="warning"))
        self.task = asyncio.create_task(self.server.serve())
        while not self.server.started:
            await asyncio.sleep(0.01)
        self.url = f"http://127.0.0.1:{self.port}"
        return self

    async def __aexit__(self, *exc):
        self.server.should_exit = True
        await self.task


@pytest.fixture
async def api():
    kinds = KindRegistry()
    kinds.register(RestConnector)
    hub = Hub(HubConfig(allow_anonymous=True), kinds=kinds, connect_local=False)
    app = create_app(hub, manage_lifecycle=False)
    await hub.start()
    async with Remote() as remote, httpx.AsyncClient(
        transport=httpx.ASGITransport(app=app), base_url="http://hub"
    ) as c:
        r = await c.post("/api/v1/connectors", json={"id": "mes", "kind": "rest", "config": {
            "base_url": remote.url, "auth": {"type": "bearer", "token": "remote-secret"},
            "inbound": True, "inbound_token": "hook-secret"}})
        assert r.status_code == 201, r.text
        for _ in range(50):
            if hub.connectors.get("mes").status()["state"] == "running":
                break
            await asyncio.sleep(0.05)
        yield hub, c, remote
    await hub.stop()


async def until(cond, timeout=5.0):
    for _ in range(int(timeout * 20)):
        try:
            if cond():
                return
        except Exception:  # noqa: BLE001
            pass
        await asyncio.sleep(0.05)
    raise AssertionError("condition not met")


def test_parse_address():
    assert parse_address("/a#/b", "source").method == "GET"
    assert parse_address("/a", "target").method == "POST"
    assert parse_address("put /a", "target").method == "PUT"
    for bad, role in (("a", "source"), ("FETCH /a", "source"), ("/a#/b", "target"), ("/a#b", "source")):
        with pytest.raises(ValueError):
            parse_address(bad, role)


async def test_missing_base_url_without_inbound():
    kinds = KindRegistry()
    kinds.register(RestConnector)
    hub = Hub(HubConfig(allow_anonymous=True), kinds=kinds, connect_local=False)
    app = create_app(hub, manage_lifecycle=False)
    async with httpx.AsyncClient(transport=httpx.ASGITransport(app=app), base_url="http://hub") as c:
        r = await c.post("/api/v1/connectors", json={"id": "x", "kind": "rest", "config": {}})
        assert r.status_code == 422 and r.json()["code"] == "invalid_config"
        assert r.json()["errors"][0]["pointer"] == "/config/base_url"
        r = await c.post("/api/v1/connectors", json={"id": "y", "kind": "rest", "config": {"inbound": True}})
        assert r.status_code == 201 and r.json()["capabilities"] == ["inbound"]


async def test_poll_with_pointer(api):
    hub, c, remote = api
    r = await c.post("/api/v1/routes", json={"id": "qty", "source": "mes:/api/orders/current#/quantity",
                                            "target": "tag:Order/Quantity", "poll_interval_ms": 100})
    assert r.status_code == 201 and r.json()["mode"] == "poll", r.text
    await until(lambda: hub.tags.get("Order/Quantity").current.value == 120)
    remote.order["quantity"] = 121
    await until(lambda: hub.tags.get("Order/Quantity").current.value == 121)
    assert remote.headers[0]["authorization"] == "Bearer remote-secret"
    r = await c.post("/api/v1/connectors/mes/read", json={"addresses": ["/api/orders/current#/id", "/nope",
                                                                         "/api/orders/current#/missing"]})
    items = r.json()["items"]
    assert items[0]["value"] == "A-17"
    assert items[1]["quality"] == "bad" and items[1]["status_detail"] == "HTTP 404"
    assert items[2]["quality"] == "bad"


async def test_write_retries_server_errors(api):
    hub, c, remote = api
    await c.post("/api/v1/tags", json={"name": "Line1/Scrap", "datatype": "int32"})
    r = await c.post("/api/v1/routes", json={"id": "scrap-out", "source": "tag:Line1/Scrap",
                                            "target": "mes:/api/scrap", "body": "value"})
    assert r.status_code == 201, r.text
    remote.fail = 2
    await c.put("/api/v1/tags/Line1/Scrap/value", json={"value": 4})
    await until(lambda: hub.routes.get("scrap-out").forwarded == 1)
    assert remote.received == [4]

    # full record body, and a 400 is not retried
    r = await c.post("/api/v1/connectors/mes/write", json={"address": "/api/scrap", "value": 5})
    assert r.json() == {"ok": True}
    assert remote.received[-1]["value"] == 5 and remote.received[-1]["quality"] == "good"
    r = await c.post("/api/v1/connectors/mes/write", json={"address": "/api/reject", "value": 1})
    assert r.status_code == 502 and "HTTP 400" in r.json()["title"]


async def test_webhook(api):
    hub, c, _ = api
    r = await c.post("/api/v1/routes", json={"id": "scrap-in", "source": "mes:/scrap", "target": "tag:Line1/Scrap",
                                            "mode": "subscribe"})
    assert r.status_code == 201, r.text
    r = await c.post("/api/v1/connectors/mes/inbound/scrap", json={"value": 3}, headers={"X-Hub-Token": "hook-secret"})
    assert r.status_code == 202
    await until(lambda: hub.tags.get("Line1/Scrap").current.value == 3)

    for headers in ({}, {"X-Hub-Token": "wrong"}):
        r = await c.post("/api/v1/connectors/mes/inbound/scrap", json={"value": 9}, headers=headers)
        assert r.status_code == 401 and r.json()["code"] == "unauthorized"
    await asyncio.sleep(0.1)
    assert hub.tags.get("Line1/Scrap").current.value == 3

    r = await c.post("/api/v1/connectors/mes/inbound/other", json={"value": 1}, headers={"X-Hub-Token": "hook-secret"})
    assert r.status_code == 404
