"""The ``mqtt`` connector against Mosquitto."""

from __future__ import annotations

import asyncio
import json
import subprocess

import aiomqtt
import httpx
import pytest

from opcua_ramp_hub.api.app import create_app
from opcua_ramp_hub.config import HubConfig
from opcua_ramp_hub.connectors.mqtt import MqttConnector
from opcua_ramp_hub.connectors.registry import KindRegistry
from opcua_ramp_hub.hub import Hub
from opcua_ramp_hub.values import parse_ts

from .conftest import Broker

pytestmark = pytest.mark.integration


@pytest.fixture
async def api(broker):
    kinds = KindRegistry()
    kinds.register(MqttConnector)
    hub = Hub(HubConfig(allow_anonymous=True), kinds=kinds, connect_local=False)
    app = create_app(hub, manage_lifecycle=False)
    await hub.start()
    async with httpx.AsyncClient(transport=httpx.ASGITransport(app=app), base_url="http://hub") as c:
        r = await c.post("/api/v1/connectors", json={"id": "broker1", "kind": "mqtt",
                                                     "config": {"broker_url": broker.url}})
        assert r.status_code == 201, r.text
        await wait_state(c, "broker1", "running")
        yield hub, c, broker
    await hub.stop()


async def wait_state(c, cid, *states, timeout=15.0):
    st = {}
    for _ in range(int(timeout * 10)):
        st = (await c.get(f"/api/v1/connectors/{cid}/status")).json()
        if st["state"] in states:
            return st
        await asyncio.sleep(0.1)
    raise AssertionError(f"{cid} stayed {st.get('state')}: {st.get('last_error')}")


async def until(cond, timeout=5.0):
    for _ in range(int(timeout * 20)):
        try:
            if cond():
                return
        except Exception:  # noqa: BLE001
            pass
        await asyncio.sleep(0.05)
    raise AssertionError("condition not met")


async def publish(url: str, topic: str, payload, retain=False):
    port = int(url.rsplit(":", 1)[1])
    async with aiomqtt.Client("127.0.0.1", port) as cl:
        await cl.publish(topic, payload if isinstance(payload, (str, bytes)) else json.dumps(payload),
                         qos=1, retain=retain)


async def first_message(url: str, topic: str, timeout=5.0) -> aiomqtt.Message:
    port = int(url.rsplit(":", 1)[1])
    async with aiomqtt.Client("127.0.0.1", port) as cl:
        await cl.subscribe(topic, qos=1)
        async with asyncio.timeout(timeout):
            async for msg in cl.messages:
                return msg
    raise AssertionError("no message")


async def test_wildcard_fan_in(api):
    hub, c, broker = api
    r = await c.post("/api/v1/routes", json={"id": "speeds", "source": "broker1:plant/+/speed", "target": "tag:Speed"})
    assert r.status_code == 201, r.text
    await asyncio.sleep(0.2)
    await publish(broker.url, "plant/l1/speed", 1.5)
    await publish(broker.url, "plant/l2/speed", 2)
    await until(lambda: hub.tags.get("Speed/l1").current.value == 1.5 and hub.tags.get("Speed/l2").current.value == 2)
    assert hub.tags.get("Speed/l1").current.origin == "broker1:plant/l1/speed"


async def test_wildcard_target_refused(api):
    _, c, _ = api
    await c.post("/api/v1/tags", json={"name": "X", "datatype": "double"})
    r = await c.post("/api/v1/routes", json={"id": "bad", "source": "tag:X", "target": "broker1:plant/#"})
    assert r.status_code == 422 and r.json()["code"] == "invalid_address"


async def test_envelope_and_bad_payload(api):
    hub, c, broker = api
    await c.post("/api/v1/tags", json={"name": "Count", "datatype": "int32"})
    await c.post("/api/v1/routes", json={"id": "count", "source": "broker1:plant/count", "target": "tag:Count"})
    await asyncio.sleep(0.2)
    await publish(broker.url, "plant/count", {"value": 7, "quality": "good", "timestamp": "2026-12-11T10:00:00Z"})
    await until(lambda: hub.tags.get("Count").current.value == 7)
    assert hub.tags.get("Count").current.source_ts == parse_ts("2026-12-11T10:00:00Z")
    await publish(broker.url, "plant/count", "abc")
    await until(lambda: hub.routes.get("count").dropped == 1)
    route = (await c.get("/api/v1/routes/count")).json()
    assert "not JSON" in route["last_error"]["message"]
    assert hub.tags.get("Count").current.value == 7


async def test_raw_format(api):
    hub, c, broker = api
    await c.post("/api/v1/routes", json={"id": "txt", "source": "broker1:plant/msg", "target": "tag:Msg",
                                        "format": "raw"})
    await asyncio.sleep(0.2)
    await publish(broker.url, "plant/msg", "hello")
    await until(lambda: hub.tags.get("Msg").current.value == "hello")


async def test_retained_publish(api):
    hub, c, broker = api
    await c.post("/api/v1/tags", json={"name": "Line1/Speed", "datatype": "double"})
    r = await c.post("/api/v1/routes", json={"id": "out", "source": "tag:Line1/Speed",
                                            "target": "broker1:plant/l1/speed", "retain": True, "qos": 1})
    assert r.status_code == 201, r.text
    await c.put("/api/v1/tags/Line1/Speed/value", json={"value": 12.5})
    await until(lambda: hub.routes.get("out").forwarded == 1)
    msg = await first_message(broker.url, "plant/l1/speed")
    assert msg.retain and json.loads(msg.payload)["value"] == 12.5


async def test_broker_restart_queues_and_resubscribes(api):
    hub, c, broker = api
    await c.post("/api/v1/tags", json={"name": "Out", "datatype": "int32"})
    await c.post("/api/v1/routes", json={"id": "out", "source": "tag:Out", "target": "broker1:plant/out",
                                        "retain": True})
    await c.post("/api/v1/routes", json={"id": "in", "source": "broker1:plant/in", "target": "tag:In"})
    await asyncio.sleep(0.2)

    broker.stop()
    await wait_state(c, "broker1", "reconnecting")
    await c.put("/api/v1/tags/Out/value", json={"value": 1})
    await c.put("/api/v1/tags/Out/value", json={"value": 2})
    await until(lambda: hub.connectors.get("broker1").status()["queued"] == 2)

    broker.start()
    await wait_state(c, "broker1", "running", timeout=30)
    msg = await first_message(broker.url, "plant/out")
    assert json.loads(msg.payload)["value"] == 2
    assert hub.connectors.get("broker1").status()["queued"] == 0

    await publish(broker.url, "plant/in", 5)
    await until(lambda: hub.tags.get("In").current.value == 5)


async def test_offline_queue_drops_oldest(api):
    hub, c, broker = api
    await c.patch("/api/v1/connectors/broker1", json={"config": {"max_queue": 2}})
    await wait_state(c, "broker1", "running")
    broker.stop()
    await wait_state(c, "broker1", "reconnecting")
    for i in range(5):
        await c.post("/api/v1/connectors/broker1/write", json={"address": "q/x", "value": i})
    st = hub.connectors.get("broker1").status()
    assert st["queued"] == 2 and st["dropped"] == 3
    broker.start()


def make_tls(tmp) -> dict:
    def run(*args):
        subprocess.run(["openssl", *args], check=True, capture_output=True, cwd=tmp)

    run("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=test-ca",
        "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign,cRLSign",
        "-keyout", "ca.key", "-out", "ca.crt")
    run("req", "-newkey", "rsa:2048", "-nodes", "-subj", "/CN=127.0.0.1", "-keyout", "server.key", "-out", "server.csr")
    (tmp / "ext.cnf").write_text("subjectAltName=IP:127.0.0.1\nkeyUsage=critical,digitalSignature,keyEncipherment\n"
                                 "extendedKeyUsage=serverAuth\nauthorityKeyIdentifier=keyid\n")
    run("x509", "-req", "-in", "server.csr", "-CA", "ca.crt", "-CAkey", "ca.key", "-CAcreateserial", "-days", "2",
        "-extfile", "ext.cnf", "-out", "server.crt")
    return {"ca": tmp / "ca.crt", "cert": tmp / "server.crt", "key": tmp / "server.key"}


async def test_tls_connection(tmp_path):
    tls = make_tls(tmp_path)
    b = Broker(tmp_path, tls=tls)
    b.start()
    kinds = KindRegistry()
    kinds.register(MqttConnector)
    hub = Hub(HubConfig(allow_anonymous=True), kinds=kinds, connect_local=False)
    app = create_app(hub, manage_lifecycle=False)
    await hub.start()
    try:
        async with httpx.AsyncClient(transport=httpx.ASGITransport(app=app), base_url="http://hub") as c:
            await c.post("/api/v1/connectors", json={"id": "good", "kind": "mqtt", "config": {
                "broker_url": b.url, "tls": {"ca_file": str(tls["ca"])}}})
            await wait_state(c, "good", "running")
            await c.post("/api/v1/connectors", json={"id": "nocafile", "kind": "mqtt", "config": {
                "broker_url": b.url}})
            st = await wait_state(c, "nocafile", "failed", "reconnecting")
            assert "certificate" in st["last_error"]["message"].lower()
    finally:
        await hub.stop()
        b.stop()
