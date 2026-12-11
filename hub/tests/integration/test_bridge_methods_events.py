"""Methods and events across bridges (tasks 8.2 - 8.5)."""

from __future__ import annotations

import asyncio
import json

import aiomqtt
import httpx
import pytest
from paho.mqtt.packettypes import PacketTypes
from paho.mqtt.properties import Properties

from opcua_hub.api.app import create_app
from opcua_hub.connectors.mqtt import MqttConnector
from opcua_hub.connectors.sparkplug import SparkplugConnector

from .conftest import Broker, start_server, stop
from .test_bridge_opcua_mqtt import SIMS, Sub, publish, until
from .test_opcua_connector import hub_for, wait_state

pytestmark = pytest.mark.integration

DEMO = "nsu=urn:opcua-server:demo;s=Demo"


@pytest.fixture
async def env(tmp_path):
    info = start_server(tmp_path, simulators=SIMS[:1], demo={"methods": True, "events": True})
    broker = Broker(tmp_path)
    broker.start()
    hub = hub_for(info)
    hub.kinds.register(MqttConnector)
    hub.kinds.register(SparkplugConnector)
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


O2M = {"id": "ua", "type": "opcua-to-mqtt",
       "source": {"connector": "local", "roots": [DEMO]},
       "target": {"connector": "mq", "prefix": "ua"},
       "options": {"methods": {"allow": ["Demo/Add"], "max_concurrent": 1},
                   "events": {"notifiers": ["i=2253"], "fields": ["Message", "Severity", "Time"]}}}


async def call_v5(url: str, topic: str, body: dict, response_topic: str, corr: bytes):
    port = int(url.rsplit(":", 1)[1])
    async with aiomqtt.Client("127.0.0.1", port, protocol=aiomqtt.ProtocolVersion.V5) as cl:
        await cl.subscribe(response_topic, qos=1)
        props = Properties(PacketTypes.PUBLISH)
        props.ResponseTopic = response_topic
        props.CorrelationData = corr
        await cl.publish(topic, json.dumps(body), qos=1, properties=props)
        async with asyncio.timeout(5):
            async for m in cl.messages:
                return json.loads(m.payload), bytes(m.properties.CorrelationData)


async def test_mqtt_methods_and_events(env):
    hub, c, broker, _ = env
    async with Sub(broker.url, "ua/#") as sub:
        r = await c.post("/api/v1/bridges", json=O2M)
        assert r.status_code == 201, r.text
        # the signature is published, retained
        await until(lambda: sub.last("ua/Demo/Add/$method") is not None, what="$method")
        sig = json.loads(sub.last("ua/Demo/Add/$method"))
        assert [a["name"] for a in sig["inputs"]] == ["a", "b"] and sig["outputs"][0]["name"] == "sum"
        assert sub.last("ua/Demo/Echo/$method") is None

        # MQTT 5: response topic and correlation data
        res, corr = await call_v5(broker.url, "ua/Demo/Add/$call", {"args": {"a": 2, "b": 3}}, "app/replies/1", b"x1")
        assert res["status"] == "Good" and res["outputs"] == {"sum": 5.0} and corr == b"x1"

        # MQTT 3.1.1: fixed result topic, id echoed
        await publish(broker.url, "ua/Demo/Add/$call", json.dumps({"id": 7, "args": [1, 2]}))
        await until(lambda: sub.last("ua/Demo/Add/$call/result") is not None, what="3.1.1 result")
        res = json.loads(sub.last("ua/Demo/Add/$call/result"))
        assert (res["id"], res["status"], res["output_list"]) == (7, "Good", [3.0])

        # not allow-listed: no call, BadNotSupported
        await publish(broker.url, "ua/Demo/Echo/$call", json.dumps({"id": 1, "args": ["x"]}))
        await until(lambda: sub.last("ua/Demo/Echo/$call/result") is not None)
        assert json.loads(sub.last("ua/Demo/Echo/$call/result"))["status"] == "BadNotSupported"

        # bad arguments are refused before the call
        await publish(broker.url, "ua/Demo/Add/$call", json.dumps({"id": 8, "args": {"a": "x", "b": 1}}))
        await until(lambda: json.loads(sub.last("ua/Demo/Add/$call/result"))["id"] == 8)
        assert json.loads(sub.last("ua/Demo/Add/$call/result"))["status"] == "BadTypeMismatch"

        # events: non-retained on <prefix>/Server/$events
        await until(lambda: sub.last("ua/Server/$events") is not None, timeout=12, what="event")
        ev = json.loads(sub.last("ua/Server/$events"))
        assert {"Message", "Severity", "Time"} <= set(ev)
        assert not any(r for t, _, r in sub.msgs if t == "ua/Server/$events")


async def test_concurrency_limit(env):
    hub, c, broker, _ = env
    r = await c.post("/api/v1/bridges", json={**O2M, "options": {"methods": {"allow": ["Demo/Add"],
                                                                             "max_concurrent": 1}}})
    assert r.status_code == 201
    b = hub.bridges.get("ua")
    await until(lambda: "Demo/Add" in b.methods)
    b._in_flight["Demo/Add"] = 1  # one call in flight
    assert (await b.call_method("Demo/Add", [1, 2]))["status"] == "BadTooManyOperations"
    b._in_flight["Demo/Add"] = 0
    assert (await b.call_method("Demo/Add", [1, 2]))["status"] == "Good"


async def test_event_queue_survives_broker_outage(env):
    hub, c, broker, _ = env
    r = await c.post("/api/v1/bridges", json={**O2M, "options": {"events": {"notifiers": ["i=2253"],
                                                                            "max_queue": 3}}})
    assert r.status_code == 201
    b = hub.bridges.get("ua")
    await until(lambda: b.events is not None)
    broker.stop()
    await until(lambda: hub.connectors.get("mq").state.value != "running")
    from opcua_hub.values import ValueRecord
    for i in range(5):
        b.events.put(("Server", ValueRecord({"n": i}).stamped()))
    await asyncio.sleep(0.3)
    assert b.events_dropped == 2 and len(b.events.queue) == 3
    assert (await c.get("/api/v1/bridges/ua")).json()["events_dropped"] == 2
    broker.start()
    async with Sub(broker.url, "ua/Server/$events") as sub:
        await until(lambda: len(b.events.queue) == 0, timeout=15, what="queue drained")
        await until(lambda: [n for _, p, _ in sub.msgs if (n := json.loads(p).get("n")) is not None] == [2, 3, 4],
                    what="order")


# -- Sparkplug command metrics and event metrics (8.3, 8.5) ------------------------------------------------------

async def test_sparkplug_methods_and_events(env):
    from opcua_hub.connectors.sparkplug import codec
    from opcua_hub.connectors.sparkplug.codec import OutMetric

    from .spb_sim import Recorder

    hub, c, broker, _ = env
    r = await c.post("/api/v1/connectors", json={"id": "spe", "kind": "sparkplug", "config": {
        "broker_url": broker.url, "role": "edge", "group_id": "HubG", "edge_node_id": "hub"}})
    assert r.status_code == 201
    await wait_state(c, "spe", "running", "degraded")
    async with Recorder(broker.url, "spBv1.0/HubG/#") as rec:
        r = await c.post("/api/v1/bridges", json={
            "id": "sp", "type": "opcua-to-sparkplug",
            "source": {"connector": "local", "roots": [DEMO], "include": ["Sine", "Add", "Echo"]},
            "target": {"connector": "spe"},
            "options": {"methods": {"allow": ["Demo/Add"]},
                        "events": {"notifiers": ["i=2253"], "fields": ["Message", "Severity", "Time"]}}})
        assert r.status_code == 201, r.text

        def birth(device):
            ms = [m.decode() for m in rec.of_type("DBIRTH") if m.parsed.device == device]
            return {x.name: x for x in ms[-1].metrics} if ms else {}
        await until(lambda: "Methods/Add/Execute" in birth("Demo"), timeout=8, what="method metrics")
        b = birth("Demo")
        assert {"Sine", "Methods/Add/In/a", "Methods/Add/In/b", "Methods/Add/CallId", "Methods/Add/Out/sum",
                "Methods/Add/Status", "Methods/Add/Busy"} <= set(b)
        assert b["Methods/Add/In/a"].datatype == "Double" and b["Methods/Add/CallId"].datatype == "Int64"
        assert "Methods/Echo/Execute" not in b
        types = {x.alias: x.datatype for x in b.values()}
        await until(lambda: "Events/Server" in birth("Events"), what="Events DBIRTH")
        ev_alias = birth("Events")["Events/Server"].alias

        port = int(broker.url.rsplit(":", 1)[1])

        async def dcmd(metrics):
            async with aiomqtt.Client("127.0.0.1", port) as cl:
                await cl.publish(codec.topic("DCMD", "HubG", "hub", "Demo"), codec.encode_payload(metrics), qos=1)

        rec.clear()
        await dcmd([OutMetric("Methods/Add/In/a", "Double", 2.0), OutMetric("Methods/Add/In/b", "Double", 3.0),
                    OutMetric("Methods/Add/CallId", "Int64", 11), OutMetric("Methods/Add/Execute", "Boolean", True)])

        def values():
            out = []
            for m in rec.of_type("DDATA"):
                if m.parsed.device == "Demo":
                    names = {x.alias: n for n, x in b.items()}
                    d = {names.get(x.alias): x.value for x in m.decode(known_types=types).metrics}
                    out.append(d)
            return out
        await until(lambda: any(d.get("Methods/Add/Status") == "Good" for d in values()), what="result DDATA")
        vals = values()
        assert any(d.get("Methods/Add/Busy") is True for d in vals)
        done = next(d for d in vals if d.get("Methods/Add/Status") == "Good")
        assert done["Methods/Add/Out/sum"] == 5.0 and done["Methods/Add/CallId"] == 11
        assert done["Methods/Add/Execute"] is False and done["Methods/Add/Busy"] is False

        # execute while busy
        bridge = hub.bridges.get("sp")
        bridge._methods["Demo/Add"].busy = True
        rec.clear()
        await dcmd([OutMetric("Methods/Add/CallId", "Int64", 12), OutMetric("Methods/Add/Execute", "Boolean", True)])
        await until(lambda: any(d.get("Methods/Add/Status") == "BadTooManyOperations" for d in values()))
        busy = next(d for d in values() if d.get("Methods/Add/Status") == "BadTooManyOperations")
        assert busy["Methods/Add/CallId"] == 12
        bridge._methods["Demo/Add"].busy = False

        # events: Events/Server in the Events device, JSON with the event time as timestamp

        def events():
            return [x for m in rec.of_type("DDATA") if m.parsed.device == "Events"
                    for x in m.decode(known_types={ev_alias: "String"}).metrics]
        await until(lambda: events(), timeout=12, what="event DDATA")
        ev = events()[0]
        doc = json.loads(ev.value)
        assert {"Message", "Severity", "Time"} <= set(doc) and ev.timestamp is not None


# -- 8.4 MQTT commands as hub methods -------------------------------------------------------------------

CMDS = {"id": "cmds", "type": "mqtt-to-opcua",
        "source": {"connector": "mq", "topics": ["line1/state/#"]},
        "target": {"root": "MQTT"},
        "options": {"commands": [
            {"name": "Line1/Mixer/Start", "inputs": [{"name": "speed", "datatype": "double"}],
             "outputs": [{"name": "accepted", "datatype": "bool"}, {"name": "rpm", "datatype": "int32"}],
             "request_topic": "line1/mixer/cmd/start", "response_topic": "line1/mixer/cmd/start/ack"},
            {"name": "Line1/Mixer/Stop", "request_topic": "line1/mixer/cmd/stop"},
            {"name": "Line1/Mixer/Slow", "request_topic": "line1/mixer/cmd/slow",
             "response_topic": "line1/mixer/cmd/slow/ack", "timeout_ms": 300},
        ]}}


async def test_mqtt_commands_as_opcua_methods(env):
    from asyncua import Client, ua

    hub, c, broker, info = env
    port = int(broker.url.rsplit(":", 1)[1])
    seen: list[tuple[str, dict]] = []

    async def responder():
        async with aiomqtt.Client("127.0.0.1", port) as m:
            await m.subscribe("line1/mixer/cmd/#")
            async for msg in m.messages:
                topic, doc = str(msg.topic), json.loads(msg.payload)
                seen.append((topic, doc))
                if topic == "line1/mixer/cmd/start":
                    speed = doc["args"]["speed"]
                    reply = ({"id": doc["id"], "status": "Good", "outputs": {"accepted": True, "rpm": int(speed) * 10}}
                             if speed >= 0 else {"id": doc["id"], "status": "BadOutOfRange"})
                    await m.publish("line1/mixer/cmd/start/ack", json.dumps({"id": 999, "status": "Good"}))
                    await m.publish("line1/mixer/cmd/start/ack", json.dumps(reply))

    task = asyncio.create_task(responder())
    client = Client(info.url, timeout=5)
    await client.connect()
    try:
        await asyncio.sleep(0.3)
        r = await c.post("/api/v1/bridges", json=CMDS)
        assert r.status_code == 201, r.text
        ns = await client.get_namespace_index("urn:opcua-server:hub")
        obj = client.get_node(ua.NodeId("folder:MQTT/Line1/Mixer", ns))

        async def call(name, *args):
            return await obj.call_method(ua.NodeId(f"method:MQTT/Line1/Mixer/{name}", ns), *args)

        for _ in range(50):
            try:
                out = await call("Start", ua.Variant(12.0, ua.VariantType.Double))
                break
            except ua.UaStatusCodeError as exc:
                if exc.code != ua.StatusCodes.BadNodeIdUnknown and exc.code != ua.StatusCodes.BadMethodInvalid:
                    raise
                await asyncio.sleep(0.1)
        assert out == [True, 120]
        start = [d for t, d in seen if t == "line1/mixer/cmd/start"]
        assert start[0] == {"id": start[0]["id"], "args": {"speed": 12.0}}
        args = await client.get_node(ua.NodeId("method:MQTT/Line1/Mixer/Start#InputArguments", ns)).read_value()
        assert [a.Name for a in args] == ["speed"]

        with pytest.raises(ua.UaStatusCodeError) as err:
            await call("Start", ua.Variant(-1.0, ua.VariantType.Double))
        assert err.value.code == ua.StatusCodes.BadOutOfRange

        # no response topic: Good once published
        assert await call("Stop") is None
        await until(lambda: any(t == "line1/mixer/cmd/stop" for t, _ in seen), what="stop request")

        # nobody answers: BadTimeout after the command's timeout
        with pytest.raises(ua.UaStatusCodeError) as err:
            await call("Slow")
        assert err.value.code == ua.StatusCodes.BadTimeout

        # stopping the bridge removes its methods
        r = await c.delete("/api/v1/bridges/cmds")
        assert r.status_code == 204, r.text
        await until(lambda: not hub.local.methods(), what="methods removed")
        with pytest.raises(ua.UaStatusCodeError):
            await call("Stop")
    finally:
        task.cancel()
        await client.disconnect()
