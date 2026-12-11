from __future__ import annotations

import asyncio
import json

import httpx
import pytest
import uvicorn
from openapi_spec_validator import validate

from opcua_ramp_hub.api.app import create_app
from opcua_ramp_hub.config import ApiToken, HubConfig, hash_token
from opcua_ramp_hub.connectors.registry import KindRegistry
from opcua_ramp_hub.errors import HubError
from opcua_ramp_hub.hub import Hub

from .integration.conftest import free_port
from .memory_kind import MemoryConnector

TOKENS = {"viewer": "v-tok", "operator": "o-tok", "admin": "a-tok"}


def make_cfg(**kw) -> HubConfig:
    cfg = HubConfig(tokens=[ApiToken(r, r, hash_token(t)) for r, t in TOKENS.items()])
    for k, v in kw.items():
        setattr(cfg, k, v)
    return cfg


def kinds() -> KindRegistry:
    k = KindRegistry()
    k.register(MemoryConnector)
    MemoryConnector.starts = 0
    return k


async def make(cfg: HubConfig):
    hub = Hub(cfg, kinds=kinds(), connect_local=False)
    app = create_app(hub, manage_lifecycle=False)
    await hub.start()
    return hub, app


def client(app, role="admin"):
    headers = {"Authorization": f"Bearer {TOKENS[role]}"} if role else {}
    return httpx.AsyncClient(transport=httpx.ASGITransport(app=app), base_url="http://hub", headers=headers)


@pytest.fixture
async def api():
    hub, app = await make(make_cfg())
    yield hub, app
    await hub.stop()


async def wait_running(c, cid):
    for _ in range(200):
        if (await c.get(f"/api/v1/connectors/{cid}/status")).json()["state"] == "running":
            return
        await asyncio.sleep(0.01)
    raise AssertionError("connector not running")


# -- 6.1 errors and auth ------------------------------------------------------------

async def test_missing_token_401_problem_json(api):
    _, app = api
    async with client(app, role=None) as c:
        r = await c.get("/api/v1/tags")
    assert r.status_code == 401
    assert r.headers["content-type"].startswith("application/problem+json")
    assert r.json()["code"] == "unauthorized"


async def test_operator_cannot_delete_connector(api):
    _, app = api
    async with client(app) as c:
        await c.post("/api/v1/connectors", json={"id": "plc1", "kind": "memory"})
    async with client(app, "operator") as c:
        r = await c.delete("/api/v1/connectors/plc1")
    assert r.status_code == 403 and r.json()["code"] == "forbidden"


async def test_viewer_is_read_only(api):
    _, app = api
    async with client(app) as c:
        await c.post("/api/v1/tags", json={"name": "A", "datatype": "double"})
    async with client(app, "viewer") as c:
        assert (await c.get("/api/v1/tags/A")).status_code == 200
        assert (await c.put("/api/v1/tags/A/value", json={"value": 1})).status_code == 403


def test_refuses_to_start_without_auth():
    with pytest.raises(HubError) as exc:
        create_app(Hub(HubConfig(), kinds=kinds(), connect_local=False))
    assert exc.value.code == "invalid_config"


async def test_anonymous_allowed_when_configured():
    hub, app = await make(HubConfig(allow_anonymous=True))
    async with client(app, role=None) as c:
        assert (await c.get("/api/v1/tags")).status_code == 200
    await hub.stop()


async def test_not_found_and_validation_errors(api):
    _, app = api
    async with client(app) as c:
        r = await c.get("/api/v1/tags/Does/Not/Exist")
        assert r.status_code == 404 and r.json()["code"] == "not_found"
        r = await c.post("/api/v1/tags", json={"name": "x"})
        assert r.status_code == 422 and r.json()["code"] == "invalid_request"
        assert r.json()["errors"][0]["pointer"] == "/datatype"


# -- 6.2 resources ---------------------------------------------------------------------

async def test_tag_crud_and_values(api):
    _, app = api
    async with client(app) as c:
        r = await c.post("/api/v1/tags", json={"name": "Line1/Speed", "datatype": "double", "unit": "m/min"})
        assert r.status_code == 201 and r.json()["quality"] == "uncertain"
        r = await c.put("/api/v1/tags/Line1/Speed/value", json={"value": "12.5"})
        assert r.json()["value"] == 12.5
        assert (await c.get("/api/v1/tags/Line1/Speed/value")).json()["value"] == 12.5
        r = await c.put("/api/v1/tags/Line1/Speed", json={"datatype": "float", "unit": "m/s"})
        assert r.json()["unit"] == "m/s" and r.json()["value"] == 12.5
        assert (await c.post("/api/v1/tags", json={"name": "Line1//x", "datatype": "double"})).json()["code"] == "invalid_name"
        assert (await c.delete("/api/v1/tags/Line1/Speed")).status_code == 204
        assert (await c.get("/api/v1/tags/Line1/Speed")).status_code == 404


async def test_batch_write_207(api):
    _, app = api
    async with client(app) as c:
        await c.post("/api/v1/tags", json={"name": "A", "datatype": "double"})
        await c.post("/api/v1/tags", json={"name": "B", "datatype": "int32"})
    async with client(app, "operator") as c:
        r = await c.post("/api/v1/tags/values", json={"writes": [{"name": "A", "value": 1}, {"name": "B", "value": "x"}]})
    assert r.status_code == 207
    res = {x["name"]: x for x in r.json()["results"]}
    assert res["A"]["ok"] and not res["B"]["ok"] and res["B"]["code"] == "type_mismatch"
    async with client(app, "viewer") as c:
        r = await c.post("/api/v1/tags/values", json={"reads": ["A"]})
        assert r.status_code == 207 and r.json()["results"][0]["value"] == 1.0
        assert (await c.post("/api/v1/tags/values", json={"writes": [{"name": "A", "value": 2}]})).status_code == 403


async def test_paging_250_tags(api):
    hub, app = api
    for i in range(250):
        await hub.tags.create({"name": f"T{i:03d}", "datatype": "bool"})
    async with client(app) as c:
        r1 = (await c.get("/api/v1/tags", params={"limit": 100})).json()
        r2 = (await c.get("/api/v1/tags", params={"limit": 100, "cursor": r1["next_cursor"]})).json()
        r3 = (await c.get("/api/v1/tags", params={"limit": 100, "cursor": r2["next_cursor"]})).json()
        assert len(r1["items"]) == 100 and len(r3["items"]) == 50 and r3["next_cursor"] is None
        assert len((await c.get("/api/v1/tags", params={"prefix": "T24"})).json()["items"]) == 10
        assert (await c.get("/api/v1/tags", params={"limit": 5000})).status_code == 422


async def test_connector_endpoints(api):
    _, app = api
    async with client(app) as c:
        r = await c.get("/api/v1/connector-kinds")
        assert [k["id"] for k in r.json()["items"]] == ["memory"]
        r = await c.post("/api/v1/connectors", json={"id": "plc1", "kind": "memory",
                                                      "config": {"token": "s3cret", "initial": {"a": 3}}})
        assert r.status_code == 201 and r.json()["config"]["token"] == "***"
        assert (await c.post("/api/v1/connectors", json={"id": "x", "kind": "modbus"})).json()["code"] == "unknown_connector_kind"
        assert (await c.post("/api/v1/connectors", json={"id": "plc1", "kind": "memory"})).status_code == 409
        await wait_running(c, "plc1")
        r = await c.post("/api/v1/connectors/plc1/read", json={"addresses": ["a"]})
        assert r.json()["items"][0]["value"] == 3
        r = await c.post("/api/v1/connectors/plc1/write", json={"address": "b", "value": 4})
        assert r.json() == {"ok": True}
        r = await c.get("/api/v1/connectors/plc1/browse")
        assert r.status_code == 409 and r.json()["code"] == "capability_not_supported"
        r = await c.patch("/api/v1/connectors/plc1", json={"config": {"initial": {"a": 9}}})
        assert r.status_code == 200
        await wait_running(c, "plc1")
        assert (await c.post("/api/v1/connectors/plc1/read", json={"addresses": ["a"]})).json()["items"][0]["value"] == 9
        assert (await c.post("/api/v1/connectors/plc1/stop")).json()["state"] == "stopped"
        assert (await c.post("/api/v1/connectors/plc1/read", json={"addresses": ["a"]})).status_code == 503
        st = (await c.get("/api/v1/connectors/plc1/status")).json()
        assert {"values_in", "values_out", "errors", "since", "last_error"} <= set(st)


async def test_delete_connector_in_use_needs_cascade(api):
    _, app = api
    async with client(app) as c:
        await c.post("/api/v1/connectors", json={"id": "plc1", "kind": "memory"})
        await c.post("/api/v1/routes", json={"id": "r1", "source": "plc1:a", "target": "tag:A"})
        r = await c.delete("/api/v1/connectors/plc1")
        assert r.status_code == 409 and r.json()["code"] == "in_use" and r.json()["routes"] == ["r1"]
        assert (await c.delete("/api/v1/connectors/plc1", params={"cascade": "true"})).status_code == 204
        assert (await c.get("/api/v1/routes/r1")).status_code == 404


async def test_route_endpoints_and_stats(api):
    hub, app = api
    async with client(app) as c:
        await c.post("/api/v1/connectors", json={"id": "plc1", "kind": "memory"})
        await wait_running(c, "plc1")
        r = await c.post("/api/v1/routes", json={"id": "r1", "source": "plc1:a", "target": "tag:A", "qos": 1})
        assert r.status_code == 201 and r.json()["mode"] == "subscribe" and r.json()["qos"] == 1
        for i in range(10):
            await c.post("/api/v1/connectors/plc1/write", json={"address": "a", "value": i})
        for _ in range(100):
            if (await c.get("/api/v1/routes/r1")).json()["forwarded"] == 10:
                break
            await asyncio.sleep(0.01)
        assert (await c.get("/api/v1/routes/r1")).json()["forwarded"] == 10
        r = await c.post("/api/v1/routes", json={"id": "bad", "source": "plc1:a", "target": "plc1:b"})
        assert r.json()["code"] == "invalid_route"


# -- 6.3 stream and health ------------------------------------------------------------------

async def test_readyz_lists_failed_connector(api):
    _, app = api
    async with client(app, role=None) as c:
        assert (await c.get("/healthz")).status_code == 200
        assert (await c.get("/readyz")).status_code == 200
    async with client(app) as c:
        await c.post("/api/v1/connectors", json={"id": "bad", "kind": "memory", "config": {"fail": "permanent"}})
        for _ in range(100):
            if (await c.get("/api/v1/connectors/bad/status")).json()["state"] == "failed":
                break
            await asyncio.sleep(0.01)
        r = await c.get("/readyz")
    assert r.status_code == 503 and r.json()["failing"][0]["component"] == "connector:bad"


async def test_sse_stream_emits_tag_events():
    hub, app = await make(make_cfg())
    port = free_port()
    server = uvicorn.Server(uvicorn.Config(app, host="127.0.0.1", port=port, log_level="warning", lifespan="off"))
    task = asyncio.create_task(server.serve())
    while not server.started:
        await asyncio.sleep(0.01)
    await hub.tags.create({"name": "Line1/Speed", "datatype": "double"})
    await hub.tags.create({"name": "Other", "datatype": "double"})
    headers = {"Authorization": f"Bearer {TOKENS['viewer']}"}
    events = []
    try:
        async with httpx.AsyncClient(base_url=f"http://127.0.0.1:{port}", headers=headers) as c:
            async with c.stream("GET", "/api/v1/stream", params={"tags": "Line1/*"}) as resp:
                assert resp.headers["content-type"].startswith("text/event-stream")
                lines = resp.aiter_lines()
                assert (await anext(lines)).startswith(": connected")
                hub.tags.write("Other", __import__("opcua_ramp_hub.values", fromlist=["ValueRecord"]).ValueRecord(1.0))
                hub.tags.write("Line1/Speed", __import__("opcua_ramp_hub.values", fromlist=["ValueRecord"]).ValueRecord(2.0))
                async for line in lines:
                    if line.startswith("data:"):
                        events.append(json.loads(line[5:]))
                        break
    finally:
        server.should_exit = True
        await task
        await hub.stop()
    assert events[0]["name"] == "Line1/Speed" and events[0]["value"] == 2.0


# -- 6.4 persistence -------------------------------------------------------------------------

async def test_restart_keeps_api_created_connector(tmp_path):
    state = tmp_path / "state.json"
    cfg = make_cfg(persist=True, state_file=str(state))
    hub, app = await make(cfg)
    async with client(app) as c:
        await c.post("/api/v1/connectors", json={"id": "broker1", "kind": "memory", "config": {"token": "s"}})
        await c.post("/api/v1/tags", json={"name": "X", "datatype": "int32"})
    await hub.stop()
    assert json.loads(state.read_text())["connectors"][0]["id"] == "broker1"

    hub2, app2 = await make(make_cfg(persist=True, state_file=str(state)))
    async with client(app2) as c:
        r = await c.get("/api/v1/connectors/broker1")
        assert r.status_code == 200 and r.json()["origin"] == "api"
        assert (await c.get("/api/v1/tags/X")).json()["datatype"] == "int32"
    await hub2.stop()


async def test_config_objects_protected_without_persist():
    cfg = make_cfg(connectors=[{"id": "c1", "kind": "memory"}], tags=[{"name": "T", "datatype": "bool"}])
    hub, app = await make(cfg)
    async with client(app) as c:
        r = await c.delete("/api/v1/connectors/c1")
        assert r.status_code == 409 and r.json()["code"] == "declared_in_config"
        assert (await c.get("/api/v1/connectors/c1")).json()["origin"] == "config"
        assert (await c.delete("/api/v1/tags/T")).json()["code"] == "declared_in_config"
    await hub.stop()


async def test_config_object_deleted_with_persist_stays_deleted(tmp_path):
    state = tmp_path / "s.json"
    base = {"connectors": [{"id": "c1", "kind": "memory"}], "persist": True, "state_file": str(state)}
    hub, app = await make(make_cfg(**base))
    async with client(app) as c:
        assert (await c.delete("/api/v1/connectors/c1")).status_code == 204
    await hub.stop()
    hub2, app2 = await make(make_cfg(**base))
    async with client(app2) as c:
        assert (await c.get("/api/v1/connectors/c1")).status_code == 404
    await hub2.stop()


# -- 6.5 OpenAPI ------------------------------------------------------------------------------

async def test_openapi_is_valid_31_and_has_kind_schemas(api):
    _, app = api
    async with client(app, role=None) as c:
        doc = (await c.get("/api/v1/openapi.json")).json()
    assert doc["openapi"].startswith("3.1")
    validate(doc)
    assert "ConnectorConfig_memory" in doc["components"]["schemas"]
    paths = set(doc["paths"])
    for p in ("/api/v1/tags", "/api/v1/tags/values", "/api/v1/connectors/{cid}/read", "/api/v1/routes/{rid}",
              "/api/v1/stream", "/api/v1/connector-kinds", "/readyz", "/healthz"):
        assert p in paths, p


async def test_call_needs_capability_and_operator(api):
    _, app = api
    async with client(app) as c:
        await c.post("/api/v1/connectors", json={"id": "plc1", "kind": "memory"})
        await wait_running(c, "plc1")
        body = {"method": "m", "args": []}
        r = await c.post("/api/v1/connectors/plc1/call", json=body)
        assert r.status_code == 409 and r.json()["code"] == "capability_not_supported"
        assert (await c.get("/api/v1/connectors/plc1/history", params={"address": "a"})).status_code == 409
        assert (await c.get("/api/v1/connectors/plc1/events")).status_code == 409
    async with client(app, "viewer") as c:
        assert (await c.post("/api/v1/connectors/plc1/call", json=body)).status_code == 403
