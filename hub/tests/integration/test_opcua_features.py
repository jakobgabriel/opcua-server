"""Methods, events, history and node details through the opcua connector (add-opcua-feature-parity)."""

from __future__ import annotations

import asyncio
import json

import httpx
import pytest
import uvicorn

from opcua_hub.api.app import create_app

from .conftest import free_port, start_server, stop
from .test_opcua_connector import hub_for, wait_state

pytestmark = pytest.mark.integration

DEMO = "nsu=urn:opcua-server:demo;s="
EVENT_MSG = "Periodic demo event from OPC UA Server"


@pytest.fixture
async def api(tmp_path):
    info = start_server(tmp_path, demo={"methods": True, "events": True})
    hub = hub_for(info)
    app = create_app(hub, manage_lifecycle=False)
    await hub.start()
    await hub.local.wait_ready()
    async with httpx.AsyncClient(transport=httpx.ASGITransport(app=app), base_url="http://hub") as c:
        await wait_state(c, "local", "running")
        yield hub, c, app
    await hub.stop()
    stop(info.proc)


async def test_call_add_by_name_and_echo_by_position(api):
    _, c, _ = api
    r = await c.post("/api/v1/connectors/local/call", json={"method": DEMO + "Add", "args": {"a": 2, "b": "3.5"}})
    assert r.status_code == 200, r.text
    assert r.json() == {"outputs": {"sum": 5.5}, "output_list": [5.5], "status": "Good"}
    r = await c.post("/api/v1/connectors/local/call",
                     json={"method": DEMO + "Echo", "object": DEMO + "Demo", "args": ["hello"]})
    assert r.json()["output_list"] == ["hello"]


async def test_call_errors(api):
    _, c, _ = api
    r = await c.post("/api/v1/connectors/local/call", json={"method": DEMO + "Add", "args": {"a": "x", "b": 1}})
    assert r.status_code == 422 and r.json()["code"] == "type_mismatch"
    assert r.json()["errors"][0]["pointer"] == "/args/a"
    r = await c.post("/api/v1/connectors/local/call", json={"method": DEMO + "Add", "args": [1]})
    assert r.status_code == 422 and r.json()["code"] == "invalid_arguments"
    r = await c.post("/api/v1/connectors/local/call", json={"method": DEMO + "Add", "args": {"a": 1, "c": 2}})
    pointers = {e["pointer"] for e in r.json()["errors"]}
    assert r.json()["code"] == "invalid_arguments" and pointers == {"/args/c", "/args/b"}
    r = await c.post("/api/v1/connectors/local/call", json={"method": DEMO + "Sine", "object": DEMO + "Demo",
                                                            "args": []})
    assert r.status_code == 502 and r.json()["code"] == "method_failed"


async def test_describe_method_and_variable(api):
    _, c, _ = api
    r = await c.get("/api/v1/connectors/local/node", params={"address": DEMO + "Add"})
    d = r.json()
    assert d["node_class"] == "Method" and d["executable"] is True
    assert [(a["name"], a["datatype"]) for a in d["input_arguments"]] == [("a", "Double"), ("b", "Double")]
    assert d["output_arguments"][0]["name"] == "sum"
    d = (await c.get("/api/v1/connectors/local/node", params={"address": DEMO + "Sine"})).json()
    assert d["datatype"] == "Double" and "read" in d["user_access"] and "write" not in d["user_access"]
    r = await c.get("/api/v1/connectors/local/node", params={"address": DEMO + "Nope"})
    assert r.status_code == 404


async def test_history_through_connector(api):
    hub, c, _ = api
    await c.post("/api/v1/tags", json={"name": "Line1/Speed", "datatype": "double"})
    for v in (1.0, 2.0, 3.0):
        await c.put("/api/v1/tags/Line1/Speed/value", json={"value": v})
        await asyncio.sleep(0.15)
    r = await c.get("/api/v1/connectors/local/history",
                    params={"address": "nsu=urn:opcua-server:hub;s=Line1/Speed"})
    assert [i["value"] for i in r.json()["items"]] == [1.0, 2.0, 3.0]
    r = await c.get("/api/v1/connectors/local/history", params={"address": DEMO + "Sine"})
    assert r.status_code == 409 and r.json()["code"] == "history_unavailable"


async def test_events_routed_into_json_tag(api):
    hub, c, _ = api
    r = await c.post("/api/v1/routes", json={"id": "ev", "source": "local:events:i=2253", "target": "tag:Events/Server"})
    assert r.status_code == 201, r.text
    r = await c.post("/api/v1/routes", json={"id": "ev-hi", "source": "local:events:i=2253",
                                            "target": "tag:Events/Critical", "min_severity": 500})
    assert r.status_code == 201
    for _ in range(140):
        if "Events/Server" in hub.tags:
            break
        await asyncio.sleep(0.05)
    tag = hub.tags.get("Events/Server")
    assert tag.datatype == "json"
    ev = tag.current.value
    assert ev["Message"] == EVENT_MSG and ev["Severity"] == 200 and ev["SourceName"]
    assert tag.current.source_ts is not None
    assert "Events/Critical" not in hub.tags
    r = await c.post("/api/v1/routes", json={"id": "bad", "source": "tag:Events/Server",
                                            "target": "local:events:i=2253"})
    assert r.status_code == 422 and r.json()["code"] == "invalid_address"


async def test_event_stream_endpoint(api):
    hub, _, app = api
    port = free_port()
    server = uvicorn.Server(uvicorn.Config(app, host="127.0.0.1", port=port, log_level="warning", lifespan="off"))
    task = asyncio.create_task(server.serve())
    while not server.started:
        await asyncio.sleep(0.01)
    try:
        async with httpx.AsyncClient(base_url=f"http://127.0.0.1:{port}", timeout=15) as c:
            async with c.stream("GET", "/api/v1/connectors/local/events", params={"node": "i=2253"}) as resp:
                assert resp.status_code == 200
                event = None
                async for line in resp.aiter_lines():
                    if line.startswith("event:"):
                        event = line.split(":", 1)[1].strip()
                    if line.startswith("data:"):
                        data = json.loads(line[5:])
                        break
        assert event == "opcua-event" and data["Message"] == EVENT_MSG
    finally:
        server.should_exit = True
        await task
