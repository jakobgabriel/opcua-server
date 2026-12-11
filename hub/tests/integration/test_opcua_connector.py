"""The ``opcua`` connector and the built-in ``local`` connector against the real server."""

from __future__ import annotations

import asyncio
import subprocess

import httpx
import pytest

from opcua_ramp_hub.api.app import create_app
from opcua_ramp_hub.config import HubConfig, ServerConn
from opcua_ramp_hub.connectors.opcua import OpcUaConnector
from opcua_ramp_hub.connectors.registry import KindRegistry
from opcua_ramp_hub.hub import Hub

from .conftest import (
    HUB_PASSWORD,
    HUB_USER,
    OPERATOR_PASSWORD,
    OPERATOR_USER,
    SERVER_BIN,
    stop,
    wait_port,
)

pytestmark = pytest.mark.integration

SINE = "nsu=urn:opcua-ramp:demo;s=Sine"


def hub_for(info, historizing=True) -> Hub:
    cfg = HubConfig(allow_anonymous=True, historizing=historizing)
    cfg.server = ServerConn(
        endpoint=info.url, user=HUB_USER, password=HUB_PASSWORD,
        security_policy="Basic256Sha256", security_mode="SignAndEncrypt",
        client_cert=str(info.client_cert), client_key=str(info.client_key),
    )
    kinds = KindRegistry()
    kinds.register(OpcUaConnector)
    return Hub(cfg, kinds=kinds)


async def wait_state(c: httpx.AsyncClient, cid: str, *states: str, timeout: float = 15.0) -> dict:
    deadline = asyncio.get_running_loop().time() + timeout
    st: dict = {}
    while asyncio.get_running_loop().time() < deadline:
        st = (await c.get(f"/api/v1/connectors/{cid}/status")).json()
        if st["state"] in states:
            return st
        await asyncio.sleep(0.1)
    raise AssertionError(f"{cid} stayed {st.get('state')}: {st.get('last_error')}")


@pytest.fixture
async def api(opcua_server):
    hub = hub_for(opcua_server)
    app = create_app(hub, manage_lifecycle=False)
    await hub.start()
    await hub.local.wait_ready()
    async with httpx.AsyncClient(transport=httpx.ASGITransport(app=app), base_url="http://hub") as c:
        await wait_state(c, "local", "running")
        yield hub, c, opcua_server
    await hub.stop()


def secure_config(info, **kw) -> dict:
    cfg = {
        "endpoint_url": info.url,
        "security_policy": "Basic256Sha256",
        "security_mode": "SignAndEncrypt",
        "auth": {"type": "username", "username": OPERATOR_USER, "password": OPERATOR_PASSWORD},
        "client_certificate": str(info.client_cert),
        "client_private_key": str(info.client_key),
        "trusted_server_certs": [str(info.config_path.parent / "pki-server" / "server.der")],
    }
    cfg.update(kw)
    return cfg


async def test_local_reads_simulator(api):
    _, c, _ = api
    r = await c.post("/api/v1/connectors/local/read", json={"addresses": [SINE]})
    item = r.json()["items"][0]
    assert item["quality"] == "good" and -1.0 <= item["value"] <= 1.0
    r = await c.post("/api/v1/connectors/local/read", json={"addresses": ["nsu=urn:nope;s=X"]})
    assert r.json()["items"][0]["quality"] == "bad"
    r = await c.post("/api/v1/connectors/local/read", json={"addresses": ["not a nodeid"]})
    assert r.status_code == 422 and r.json()["code"] == "invalid_address"


async def test_local_is_builtin(api):
    _, c, _ = api
    assert (await c.delete("/api/v1/connectors/local")).json()["code"] == "builtin"


async def test_secure_connection_browse_and_write(api):
    hub, c, info = api
    r = await c.post("/api/v1/connectors", json={"id": "plc1", "kind": "opcua", "config": secure_config(info)})
    assert r.status_code == 201, r.text
    assert r.json()["config"]["auth"]["password"] == "***"
    await wait_state(c, "plc1", "running")

    items = (await c.get("/api/v1/connectors/plc1/browse")).json()["items"]
    names = {i["name"]: i for i in items}
    assert {"Server", "Demo", "Hub"} <= set(names)
    assert names["Demo"]["address"] == "nsu=urn:opcua-ramp:demo;s=Demo"
    demo = (await c.get("/api/v1/connectors/plc1/browse", params={"node": names["Demo"]["address"]})).json()
    sine = next(i for i in demo["items"] if i["name"] == "Sine")
    assert sine["node_class"] == "Variable" and sine["datatype"] == "Double" and sine["address"] == SINE

    # writing a hub tag node from outside reaches the tag through the projection
    await c.post("/api/v1/tags", json={"name": "Setpoint", "datatype": "int32"})
    await asyncio.sleep(0.3)
    r = await c.post("/api/v1/connectors/plc1/write",
                     json={"address": "nsu=urn:opcua-ramp:hub;s=Setpoint", "value": "42"})
    assert r.json() == {"ok": True}
    for _ in range(50):
        if hub.tags.get("Setpoint").current.value == 42:
            break
        await asyncio.sleep(0.1)
    assert hub.tags.get("Setpoint").current.value == 42
    r = await c.post("/api/v1/connectors/plc1/write", json={"address": "nsu=urn:opcua-ramp:hub;s=Setpoint",
                                                            "value": "abc"})
    assert r.status_code == 422 and r.json()["code"] == "type_mismatch"
    r = await c.post("/api/v1/connectors/plc1/write", json={"address": SINE, "value": 1})
    assert r.status_code == 502
    assert "BadUserAccessDenied" in r.json()["title"] or "BadNotWritable" in r.json()["title"]


async def test_untrusted_server_certificate_fails(api):
    _, c, info = api
    cfg = secure_config(info, trusted_server_certs=[])
    await c.post("/api/v1/connectors", json={"id": "plc2", "kind": "opcua", "config": cfg})
    st = await wait_state(c, "plc2", "failed")
    assert "untrusted" in st["last_error"]["message"]
    await c.post("/api/v1/connectors", json={"id": "plc3", "kind": "opcua",
                                                 "config": secure_config(info, trust_server_cert=True,
                                                                         trusted_server_certs=[])})
    await wait_state(c, "plc3", "running")


async def test_bad_password_fails(api):
    _, c, info = api
    cfg = secure_config(info, auth={"type": "username", "username": OPERATOR_USER, "password": "wrong"})
    await c.post("/api/v1/connectors", json={"id": "plc4", "kind": "opcua", "config": cfg})
    st = await wait_state(c, "plc4", "failed")
    assert "Bad" in st["last_error"]["message"]


async def test_config_check(api):
    _, c, info = api
    r = await c.post("/api/v1/connectors", json={"id": "x", "kind": "opcua", "config": {
        "endpoint_url": info.url, "security_policy": "Basic256Sha256", "security_mode": "None"}})
    assert r.status_code == 422
    assert {e["pointer"] for e in r.json()["errors"]} == {"/config/security_mode", "/config/client_certificate"}
    r = await c.post("/api/v1/connectors", json={"id": "x", "kind": "opcua", "config": {"endpoint_url": "http://x"}})
    assert r.json()["errors"][0]["pointer"] == "/config/endpoint_url"


async def test_subscription_survives_server_restart(api):
    hub, c, info = api
    r = await c.post("/api/v1/routes", json={"id": "sine", "source": f"local:{SINE}", "target": "tag:Sine",
                                            "sampling_interval_ms": 100})
    assert r.status_code == 201, r.text

    async def fresh_values(n: int) -> None:
        seen = set()
        for _ in range(100):
            try:
                seen.add(hub.tags.get("Sine").current.source_ts)
            except Exception:  # noqa: BLE001 - tag not created yet
                pass
            if len(seen) > n:
                return
            await asyncio.sleep(0.1)
        raise AssertionError(f"only {len(seen)} values arrived")

    await fresh_values(3)

    stop(info.proc)
    await wait_state(c, "local", "reconnecting", "starting")
    log = open(info.config_path.parent / "server2.log", "wb")  # noqa: SIM115
    info.proc = subprocess.Popen([SERVER_BIN, "--config", str(info.config_path)], stdout=log, stderr=log)
    await asyncio.to_thread(wait_port, info.port)
    await wait_state(c, "local", "running", timeout=30)
    before = hub.tags.get("Sine").current.source_ts
    await fresh_values(3)
    assert hub.tags.get("Sine").current.source_ts > before


async def test_deadband_is_pushed_down(api):
    hub, c, _ = api
    conn = hub.connectors.get("local").connector
    r = await c.post("/api/v1/routes", json={"id": "db", "source": f"local:{SINE}", "target": "tag:SineDb",
                                            "deadband": {"absolute": 0.5}, "sampling_interval_ms": 100})
    assert r.status_code == 201
    await asyncio.sleep(0.3)
    items = conn._sub._monitored_items.values()
    assert any(getattr(i.mfilter, "DeadbandValue", None) == 0.5 for i in items)
