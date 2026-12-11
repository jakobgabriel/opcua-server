"""opcua-to-mqtt and mqtt-to-opcua against the real server and Mosquitto (tasks 2.x, 3.x, 4.x)."""

from __future__ import annotations

import asyncio
import contextlib
import json
import time

import aiomqtt
import httpx
import pytest
from asyncua import Client, ua

from opcua_hub.api.app import create_app
from opcua_hub.connectors.mqtt import MqttConnector
from opcua_hub.connectors.opcua import OpcUaConnector
from opcua_hub.connectors.opcua_select import select

from .conftest import Broker, start_server, stop
from .spb_sim import drop
from .test_opcua_connector import hub_for, wait_state

pytestmark = pytest.mark.integration

DEMO = "nsu=urn:opcua-server:demo;s=Demo"
HUB_NS = "urn:opcua-server:hub"
SIMS = [{"name": n, "type": t, "interval_ms": 100, "min": 0, "max": 10, "period_ms": 2000}
        for n, t in (("Sine", "sine"), ("Ramp", "ramp"), ("Counter", "counter"), ("Random", "random"))]


@pytest.fixture
async def env(tmp_path):
    info = start_server(tmp_path, simulators=SIMS)
    broker = Broker(tmp_path)
    broker.start()
    hub = hub_for(info)
    hub.kinds.register(MqttConnector)
    app = create_app(hub, manage_lifecycle=False)
    await hub.start()
    await hub.local.wait_ready()
    async with httpx.AsyncClient(transport=httpx.ASGITransport(app=app), base_url="http://hub") as c:
        await wait_state(c, "local", "running")
        r = await c.post("/api/v1/connectors", json={"id": "mq", "kind": "mqtt",
                                                     "config": {"broker_url": broker.url}})
        assert r.status_code == 201, r.text
        await wait_state(c, "mq", "running")
        yield hub, c, broker, info
    await hub.stop()
    broker.stop()
    stop(info.proc)


class Sub:
    """Records every message on a filter (retained ones included)."""

    def __init__(self, url: str, flt: str, v5: bool = True):
        self.port = int(url.rsplit(":", 1)[1])
        self.flt, self.v5 = flt, v5
        self.msgs: list[tuple[str, bytes, bool]] = []
        self._task: asyncio.Task | None = None
        self._ready = asyncio.Event()

    async def __aenter__(self):
        self._task = asyncio.create_task(self._run())
        await asyncio.wait_for(self._ready.wait(), 5)
        return self

    async def __aexit__(self, *exc):
        self._task.cancel()
        with contextlib.suppress(BaseException):
            await self._task

    async def _run(self):
        async with aiomqtt.Client("127.0.0.1", self.port) as client:
            await client.subscribe(self.flt, qos=1)
            self._ready.set()
            async for m in client.messages:
                self.msgs.append((str(m.topic), bytes(m.payload), m.retain))

    def last(self, topic: str) -> bytes | None:
        for t, p, _ in reversed(self.msgs):
            if t == topic:
                return p
        return None

    def topics(self) -> set[str]:
        return {t for t, _, _ in self.msgs}


async def until(cond, timeout=5.0, what=""):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        with contextlib.suppress(Exception):
            if cond():
                return
        await asyncio.sleep(0.05)
    raise AssertionError(f"condition not met: {what}")


async def publish(url: str, topic: str, payload: bytes | str, retain: bool = False):
    port = int(url.rsplit(":", 1)[1])
    async with aiomqtt.Client("127.0.0.1", port) as client:
        await client.publish(topic, payload, qos=1, retain=retain)


# -- 2.1 selector ----------------------------------------------------------------------------------

async def test_selector_lists_demo_variables_with_metadata(env):
    hub, c, _, _ = env
    await hub.tags.create({"name": "Plant/Temp", "datatype": "float", "unit": "°C",
                           "eu_range": {"low": -20, "high": 120}, "description": "Oven temperature"})
    await hub.local.flush()
    conn = hub.connectors.get("local").connector
    assert isinstance(conn, OpcUaConnector)
    nodes = await select(conn, [DEMO], max_depth=3, exclude=["*Random*"], per_node=2)  # forces BrowseNext
    by = {n.rel: n for n in nodes}
    assert {"Sine", "Ramp", "Counter"} <= set(by) and "Random" not in by
    assert by["Sine"].datatype == "double" and by["Sine"].path == ["Demo", "Sine"]
    assert by["Sine"].access == ["read", "history"] or "write" not in by["Sine"].access

    nodes = await select(conn, [f"nsu={HUB_NS};s=folder:Plant"])
    (temp,) = nodes
    assert temp.path == ["Plant", "Temp"] and temp.datatype == "float" and temp.unit == "°C"
    assert temp.eu_range == {"low": -20.0, "high": 120.0} and temp.description == "Oven temperature"
    assert "write" in temp.access


# -- 3.1 / 3.2 / 2.2 opcua-to-mqtt ---------------------------------------------------------------------------

O2M = {"id": "o2m", "type": "opcua-to-mqtt",
       "source": {"connector": "local", "roots": [DEMO, f"nsu={HUB_NS};s=folder:Plant"], "exclude": ["*Random*"]},
       "target": {"connector": "mq", "prefix": "acme/plant1/line1"},
       "options": {"write_back": {"enabled": True, "allow": ["Plant/Setpoint", "Demo/Sine"]}}}


async def test_opcua_to_mqtt_topics_meta_status_and_set(env):
    hub, c, broker, _ = env
    await hub.tags.create({"name": "Plant/Setpoint", "datatype": "double", "unit": "°C", "value": 1.5})
    await hub.tags.create({"name": "Plant/Other", "datatype": "double", "value": 2.0})
    await hub.local.flush()
    p = "acme/plant1/line1"
    async with Sub(broker.url, f"{p}/#") as sub:
        r = await c.post("/api/v1/bridges", json=O2M)
        assert r.status_code == 201, r.text
        await until(lambda: {f"{p}/Demo/Sine", f"{p}/Demo/Ramp", f"{p}/Demo/Counter",
                             f"{p}/Plant/Setpoint"} <= sub.topics(), what="topics")
        assert not any("Random" in t for t in sub.topics())
        doc = json.loads(sub.last(f"{p}/Demo/Sine"))
        assert set(doc) == {"value", "quality", "timestamp"} and doc["quality"] == "good"
        assert sub.last(f"{p}/$status") == b"online"
        await until(lambda: sub.last(f"{p}/Plant/Setpoint/$meta") is not None)
        meta = json.loads(sub.last(f"{p}/Plant/Setpoint/$meta"))
        assert meta["unit"] == "°C" and meta["datatype"] == "Double"

        # /set on an allow-listed item writes the node and reports Good
        await publish(broker.url, f"{p}/Plant/Setpoint/set", "42")
        await until(lambda: sub.last(f"{p}/Plant/Setpoint/set/result") is not None, what="set result")
        assert json.loads(sub.last(f"{p}/Plant/Setpoint/set/result")) == {"ok": True, "status": "Good"}
        await until(lambda: hub.tags.get("Plant/Setpoint").current.value == 42.0)
        await until(lambda: json.loads(sub.last(f"{p}/Plant/Setpoint"))["value"] == 42.0)

        # a refused write reports the StatusCode
        await publish(broker.url, f"{p}/Demo/Sine/set", '{"value": 3}')
        await until(lambda: sub.last(f"{p}/Demo/Sine/set/result") is not None)
        res = json.loads(sub.last(f"{p}/Demo/Sine/set/result"))
        assert res["ok"] is False and res["status"] in ("BadNotWritable", "BadUserAccessDenied")

        # a topic that is not allow-listed is ignored
        await publish(broker.url, f"{p}/Plant/Other/set", "9")
        await asyncio.sleep(0.5)
        assert sub.last(f"{p}/Plant/Other/set/result") is None
        assert hub.tags.get("Plant/Other").current.value == 2.0

        # 2.2: a node added through the tag API appears in the running bridge
        await hub.tags.create({"name": "Plant/New", "datatype": "int32", "value": 5})
        await until(lambda: f"{p}/Plant/New" in sub.topics(), timeout=8, what="new node")
        st = (await c.get("/api/v1/bridges/o2m")).json()
        assert st["state"] == "running" and st["forwarded"] > 0

        # $meta and values are retained: a late subscriber gets them at once
        async with Sub(broker.url, f"{p}/Demo/#") as late:
            await until(lambda: f"{p}/Demo/Sine/$meta" in late.topics() and f"{p}/Demo/Sine" in late.topics())
            assert all(r for t, _, r in late.msgs if t == f"{p}/Demo/Sine/$meta")

        # the hub dies: the broker publishes the will
        b = hub.bridges.get("o2m")
        drop(b._status_client)
        await until(lambda: sub.last(f"{p}/$status") == b"offline", what="offline will")


async def test_opcua_to_mqtt_bad_status_and_raw(env):
    hub, c, broker, _ = env
    await hub.tags.create({"name": "Plant/Q", "datatype": "double", "value": 1.0})
    await hub.local.flush()
    spec = {"id": "raw", "type": "opcua-to-mqtt",
            "source": {"connector": "local", "roots": [f"nsu={HUB_NS};s=folder:Plant"]},
            "target": {"connector": "mq", "prefix": "r", "format": "raw", "retain": False},
            "options": {"metadata": False}}
    spec2 = {**spec, "id": "js", "target": {"connector": "mq", "prefix": "j"}}
    async with Sub(broker.url, "#") as sub:
        assert (await c.post("/api/v1/bridges", json=spec)).status_code == 201
        assert (await c.post("/api/v1/bridges", json=spec2)).status_code == 201
        await until(lambda: sub.last("r/Plant/Q") == b"1.0" and sub.last("j/Plant/Q") is not None)
        assert sub.last("r/Plant/Q/$meta") is None
        from opcua_hub.values import Quality, ValueRecord
        hub.tags.write("Plant/Q", ValueRecord(1.0, Quality.BAD, status_detail="BadNoCommunication"))
        await until(lambda: json.loads(sub.last("j/Plant/Q"))["quality"] == "bad")
        assert json.loads(sub.last("j/Plant/Q"))["status"] == "BadNoCommunication"


# -- 4.x mqtt-to-opcua --------------------------------------------------------------------------------------

M2O = {"id": "m2o", "type": "mqtt-to-opcua",
       "source": {"connector": "mq", "topics": ["acme/plant1/#"], "types": {"*/count": "uint32"}},
       "target": {"root": "UNS"},
       "options": {"stale_after_s": 1, "write_back": {"enabled": True, "allow": ["*/cmd/*"]}}}


async def test_mqtt_to_opcua_discovery_types_stale_and_write_back(env):
    hub, c, broker, info = env
    await publish(broker.url, "acme/plant1/l1/speed", "21.5", retain=True)  # retained: found at start
    r = await c.post("/api/v1/bridges", json=M2O)
    assert r.status_code == 201, r.text
    b = hub.bridges.get("m2o")
    await until(lambda: "acme/plant1/l1/speed" in b.items, what="retained discovery")
    await publish(broker.url, "acme/plant1/l2/speed", '{"value": 3, "quality": "good"}')
    await publish(broker.url, "acme/plant1/l1/count", '"17"')
    await publish(broker.url, "acme/plant1/l1/cmd/start", "false")
    await publish(broker.url, "acme/plant1/l1/speed/$meta", '{"x": 1}')  # reserved: ignored
    await publish(broker.url, "acme/plant1/l1/name", "Mixer 1")  # auto: raw string
    await until(lambda: len(b.items) == 5, what="5 items")
    assert "acme/plant1/l1/speed/$meta" not in b.items

    client = Client(info.url, timeout=5)
    await client.connect()
    try:
        ns = await client.get_namespace_index(HUB_NS)
        speed = client.get_node(ua.NodeId("UNS/acme/plant1/l1/speed", ns))
        assert await speed.read_value() == 21.5
        assert (await speed.read_data_type()) == ua.NodeId(ua.ObjectIds.Double)
        count = client.get_node(ua.NodeId("UNS/acme/plant1/l1/count", ns))
        await until(lambda: hub.tags.get("UNS/acme/plant1/l1/count").current.value == 17)
        assert (await count.read_data_type()) == ua.NodeId(ua.ObjectIds.UInt32)
        assert hub.tags.get("UNS/acme/plant1/l1/name").datatype == "string"

        # incompatible later value: dropped, node keeps its value
        dropped = b.dropped
        await publish(broker.url, "acme/plant1/l1/speed", '"n/a"')
        await until(lambda: b.dropped == dropped + 1, what="dropped")
        assert hub.tags.get("UNS/acme/plant1/l1/speed").current.value == 21.5

        # stale after 1 s of silence, Good again with the next message
        await until(lambda: hub.tags.get("UNS/acme/plant1/l1/speed").current.status_detail
                    == "UncertainLastUsableValue", timeout=4, what="stale")
        await hub.local.flush()
        dv = await speed.read_data_value(raise_on_bad_status=False)
        assert dv.StatusCode.value == ua.StatusCodes.UncertainLastUsableValue
        await publish(broker.url, "acme/plant1/l1/speed", "22")
        await until(lambda: hub.tags.get("UNS/acme/plant1/l1/speed").current.value == 22.0)

        # write-back: allowed node publishes, non-allowed one is read-only for clients
        async with Sub(broker.url, "acme/plant1/l1/cmd/#") as sub:
            cmd = client.get_node(ua.NodeId("UNS/acme/plant1/l1/cmd/start", ns))
            await cmd.write_value(ua.DataValue(ua.Variant(True, ua.VariantType.Boolean)))
            await until(lambda: sub.last("acme/plant1/l1/cmd/start") == b"true", what="published command")
        with pytest.raises(ua.uaerrors.BadUserAccessDenied):
            await speed.write_value(ua.DataValue(ua.Variant(1.0, ua.VariantType.Double)))

        # broker down: the write is restored and recorded
        broker.stop()
        await until(lambda: hub.connectors.get("mq").state.value != "running", what="mq down")
        await cmd.write_value(ua.DataValue(ua.Variant(False, ua.VariantType.Boolean)))
        await until(lambda: any(w["code"] == "write_failed" for w in b.warnings), timeout=8, what="write_failed")
        await until(lambda: hub.tags.get("UNS/acme/plant1/l1/cmd/start").current.value is True)
    finally:
        await client.disconnect()


async def test_mqtt_to_opcua_map_mode_writes_remote_node(env):
    hub, c, broker, _ = env
    # the hub's own server plays the remote PLC: an opcua connector with an existing node
    if True:
        await hub.tags.create({"name": "Line1/Setpoint", "datatype": "double", "value": 0.0})
        await hub.local.flush()
        r = await c.post("/api/v1/bridges", json={
            "id": "map", "type": "mqtt-to-opcua",
            "source": {"connector": "mq", "topics": ["acme/plant1/l1/setpoint"]},
            "target": {"connector": "local", "map": {"acme/plant1/l1/setpoint": f"nsu={HUB_NS};s=Line1/Setpoint"}}})
        assert r.status_code == 201, r.text
        await until(lambda: hub.bridges.get("map").state.value == "running")
        await publish(broker.url, "acme/plant1/l1/setpoint", "12.5")
        await until(lambda: hub.tags.get("Line1/Setpoint").current.value == 12.5, what="remote write")


async def test_mqtt_to_opcua_items_kept_while_silent(env):
    hub, c, broker, _ = env
    r = await c.post("/api/v1/bridges", json={**M2O, "id": "keep", "options": {"rescan_interval_s": 0.2,
                                                                                "remove_grace_s": 0.2}})
    assert r.status_code == 201
    await publish(broker.url, "acme/plant1/x", "1")
    b = hub.bridges.get("keep")
    await until(lambda: "acme/plant1/x" in b.items)
    await asyncio.sleep(1.0)
    assert "acme/plant1/x" in b.items

    r = await c.post("/api/v1/bridges", json={**M2O, "id": "exp", "target": {"root": "EXP"},
                                              "options": {"expire_silent": True, "rescan_interval_s": 0.2,
                                                          "remove_grace_s": 0.2}})
    assert r.status_code == 201, r.text
    await publish(broker.url, "acme/plant1/y", "1")
    e = hub.bridges.get("exp")
    await until(lambda: "acme/plant1/y" in e.items)
    await until(lambda: "acme/plant1/y" not in e.items and hub.tags.find("EXP/acme/plant1/y") is None,
                timeout=5, what="expired")
