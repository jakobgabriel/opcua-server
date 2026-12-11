"""sparkplug-to-opcua and opcua-to-sparkplug against the real server and Mosquitto (tasks 6.x, 7.x)."""

from __future__ import annotations

import asyncio
from datetime import UTC, datetime, timedelta

import aiomqtt
import httpx
import pytest
from asyncua import Client, ua

from opcua_hub.api.app import create_app
from opcua_hub.connectors.mqtt import MqttConnector
from opcua_hub.connectors.sparkplug import SparkplugConnector, codec
from opcua_hub.connectors.sparkplug.codec import OutMetric
from opcua_hub.values import Quality, ValueRecord

from .conftest import Broker, start_server, stop
from .spb_sim import EdgeSim, Recorder, SimMetric
from .test_bridge_opcua_mqtt import HUB_NS, SIMS, until
from .test_opcua_connector import hub_for, wait_state

pytestmark = pytest.mark.integration


@pytest.fixture
async def env(tmp_path):
    info = start_server(tmp_path, simulators=SIMS)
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
        for spec in ({"id": "sph", "kind": "sparkplug",
                      "config": {"broker_url": broker.url, "role": "host", "host_id": "hub",
                                 "rebirth_min_interval_ms": 100}},
                     {"id": "spe", "kind": "sparkplug",
                      "config": {"broker_url": broker.url, "role": "edge", "group_id": "HubG",
                                 "edge_node_id": "hub"}}):
            r = await c.post("/api/v1/connectors", json=spec)
            assert r.status_code == 201, r.text
            await wait_state(c, spec["id"], "running", "degraded")
        client = Client(info.url, timeout=5)
        await client.connect()
        ns = await client.get_namespace_index(HUB_NS)
        yield hub, c, broker, info, client, ns
        await client.disconnect()
    await hub.stop()
    broker.stop()
    stop(info.proc)


# -- 6.x sparkplug-to-opcua ---------------------------------------------------------------------------

S2O = {"id": "s2o", "type": "sparkplug-to-opcua",
       "source": {"connector": "sph", "include": ["G1/*"]},
       "options": {"include_control": True, "remove_grace_s": 0.5,
                   "write_back": {"enabled": True, "allow": ["*/Setpoint"]}}}

ROOT = "Sparkplug/G1/E1"


async def test_sparkplug_to_opcua(env):
    hub, c, broker, _, client, ns = env
    r = await c.post("/api/v1/bridges", json=S2O)
    assert r.status_code == 201, r.text
    b = hub.bridges.get("s2o")
    await until(lambda: b.state.value == "running")

    e1 = EdgeSim(broker.url, "G1", "E1")
    e2 = EdgeSim(broker.url, "G2", "E2")
    await e1.connect()
    await e2.connect()
    try:
        await e1.nbirth([SimMetric("Temp", "Double", 20.0, 1, {"engUnit": "°C", "engLow": 0.0, "engHigh": 100.0,
                                                                 "description": "Oven", "vendor": "acme"}),
                         SimMetric("Mode", "String", "auto", 2)])
        await e1.dbirth("D1", [SimMetric("Motor/Speed", "Float", 1.0, 5, {"engUnit": "rpm"}),
                               SimMetric("Setpoint", "Double", 50.0, 6),
                               SimMetric("Locked", "Int32", 3, 7, {"readOnly": True})])
        await e2.nbirth([SimMetric("Other", "Int32", 1, 1)])

        # 6.1 nodes, datatypes, units, status nodes
        await until(lambda: hub.tags.find(f"{ROOT}/D1/Motor/Speed") is not None, what="device metric")
        await until(lambda: len(b.items) == 6, what="6 items")  # 2 node + 1 control + 3 device
        assert hub.tags.find("Sparkplug/G2/E2/Other") is None
        await hub.local.flush()
        speed = client.get_node(ua.NodeId(f"{ROOT}/D1/Motor/Speed", ns))
        assert await speed.read_data_type() == ua.NodeId(ua.ObjectIds.Float)
        assert await speed.read_value() == pytest.approx(1.0)
        t = hub.tags.get(f"{ROOT}/Temp")
        assert (t.unit, t.eu_range, t.description, t.access) == ("°C", {"low": 0.0, "high": 100.0}, "Oven", "read")
        assert b.items["G1/E1/Temp"].to_json()["$meta"]["properties"] == {"vendor": "acme"}
        assert hub.tags.get(f"{ROOT}/D1/Setpoint").access == "readwrite"
        assert hub.tags.get(f"{ROOT}/D1/Locked").access == "read"
        assert hub.tags.get(f"{ROOT}/Node_Control/Rebirth").display_path[-2:] == ["Node Control", "Rebirth"]
        await until(lambda: hub.tags.get(f"{ROOT}/D1/_Online").current.value is True)
        assert hub.tags.get(f"{ROOT}/_LastBirth").current.value.startswith(str(datetime.now(UTC).year))

        # 6.2 DATA by alias with the metric timestamp; historical values go to history only
        ts = datetime(2026, 1, 2, 3, 4, 5, tzinfo=UTC)
        await e1.send("DDATA", [OutMetric(None, "Float", 7.5, alias=5, timestamp=ts, with_type=False)], "D1")
        await until(lambda: hub.tags.get(f"{ROOT}/D1/Motor/Speed").current.value == 7.5, what="DDATA")
        assert hub.tags.get(f"{ROOT}/D1/Motor/Speed").current.source_ts == ts
        old = datetime.now(UTC) - timedelta(minutes=10)
        await e1.send("NDATA", [OutMetric(None, "Double", 99.0, alias=1, timestamp=old, with_type=False,
                                          historical=True)])
        temp_tag = hub.tags.get(f"{ROOT}/Temp")

        async def in_history():
            recs = await hub.local.history(temp_tag, None, None, 100)
            return any(r.value == 99.0 for r in recs)
        for _ in range(50):
            if await in_history():
                break
            await asyncio.sleep(0.05)
        assert await in_history()
        assert hub.tags.get(f"{ROOT}/Temp").current.value == 20.0

        # 6.3 OPC UA write -> DCMD with name, alias and datatype
        sp = client.get_node(ua.NodeId(f"{ROOT}/D1/Setpoint", ns))
        await sp.write_value(ua.DataValue(ua.Variant(55.0, ua.VariantType.Double)))

        def dcmd():
            for m in e1.commands:
                if m.topic == "spBv1.0/G1/DCMD/E1/D1":
                    return m.decode(known_names={"Setpoint": "Double"}).metrics[0]
            return None
        await until(lambda: dcmd() is not None, what="DCMD")
        assert (dcmd().name, dcmd().alias, dcmd().datatype, dcmd().value) == ("Setpoint", 6, "Double", 55.0)
        await until(lambda: b.writes_forwarded == 1)

        # rebirth through the control node
        rb = client.get_node(ua.NodeId(f"{ROOT}/Node_Control/Rebirth", ns))
        await rb.write_value(ua.DataValue(ua.Variant(True, ua.VariantType.Boolean)))
        await until(lambda: len(e1.rebirth_requests()) == 1, what="rebirth NCMD")

        # 8.4 Rebirth() hub methods on the edge node and device objects
        for n, path in ((2, ROOT), (3, f"{ROOT}/D1")):
            obj = client.get_node(ua.NodeId(f"folder:{path}", ns))
            for _ in range(50):
                try:
                    assert await obj.call_method(ua.NodeId(f"method:{path}/Rebirth", ns)) is None
                    break
                except ua.UaStatusCodeError:
                    await asyncio.sleep(0.1)
            await until(lambda n=n: len(e1.rebirth_requests()) == n, what=f"Rebirth() NCMD {n}")

        # DDEATH: device nodes go stale, _Online false
        await e1.send("DDEATH", [], "D1")
        await until(lambda: hub.tags.get(f"{ROOT}/D1/_Online").current.value is False, what="_Online")
        assert hub.tags.get(f"{ROOT}/D1/Setpoint").current.status_detail == "UncertainLastUsableValue"
        assert hub.tags.get(f"{ROOT}/Temp").current.quality == Quality.GOOD

        # NDEATH via the will: everything below E1 is stale; writes fail and restore
        e1.kill()
        await until(lambda: hub.tags.get(f"{ROOT}/Temp").current.status_detail == "UncertainLastUsableValue",
                    what="NDEATH")
        await hub.local.flush()
        dv = await speed.read_data_value(raise_on_bad_status=False)
        assert dv.StatusCode.value == ua.StatusCodes.UncertainLastUsableValue
        n_cmds = len(e1.commands)
        await sp.write_value(ua.DataValue(ua.Variant(66.0, ua.VariantType.Double)))
        await until(lambda: any(w["code"] == "write_failed" for w in b.warnings), what="write_failed")
        await until(lambda: hub.tags.get(f"{ROOT}/D1/Setpoint").current.value == 50.0, what="restored")
        assert len(e1.commands) == n_cmds

        # re-BIRTH without Mode: status restored, Mode removed after the grace period
        e1b = EdgeSim(broker.url, "G1", "E1", bd_seq=1)
        await e1b.connect()
        try:
            await e1b.nbirth([SimMetric("Temp", "Double", 21.0, 1, {"engUnit": "°C"})])
            await until(lambda: hub.tags.get(f"{ROOT}/Temp").current.value == 21.0)
            assert hub.tags.get(f"{ROOT}/Temp").current.quality == Quality.GOOD
            assert hub.tags.get(f"{ROOT}/Temp").eu_range is None  # properties follow the new BIRTH
            await until(lambda: hub.tags.find(f"{ROOT}/Mode") is None, what="Mode removed")
            assert hub.tags.find(f"{ROOT}/D1/Setpoint") is not None  # devices are untouched by an NBIRTH
        finally:
            await e1b.close()
    finally:
        await e1.close(death=False)
        await e2.close()


# -- 7.x opcua-to-sparkplug ----------------------------------------------------------------------------------

def folder(name: str) -> str:
    return f"nsu={HUB_NS};s=folder:{name}"


O2S = {"id": "o2s", "type": "opcua-to-sparkplug",
       "source": {"connector": "local", "roots": [folder("Line1"), folder("Line2")]},
       "target": {"connector": "spe", "devices": "per_root"},
       "options": {"batch_ms": 100, "write_back": {"enabled": True, "allow": ["Line1/Setpoint"]}}}


def births(rec: Recorder, device: str) -> list:
    return [m.decode() for m in rec.of_type("DBIRTH") if m.parsed.device == device]


async def send_cmd(url: str, device: str, name: str, datatype: str, value, alias=None):
    port = int(url.rsplit(":", 1)[1])
    async with aiomqtt.Client("127.0.0.1", port) as cl:
        await cl.publish(codec.topic("DCMD", "HubG", "hub", device),
                         codec.encode_payload([OutMetric(name, datatype, value, alias=alias)]), qos=1)


async def test_opcua_to_sparkplug(env):
    hub, c, broker, _, client, ns = env
    await hub.tags.create({"name": "Line1/Temp", "datatype": "float", "unit": "°C",
                           "eu_range": {"low": 0, "high": 200}, "value": 20.0})
    await hub.tags.create({"name": "Line1/Setpoint", "datatype": "double", "value": 50.0})
    await hub.tags.create({"name": "Line1/Speed", "datatype": "int32", "value": 1})
    await hub.tags.create({"name": "Line2/Count", "datatype": "uint32", "value": 7})
    await hub.local.flush()
    async with Recorder(broker.url, "spBv1.0/HubG/#") as rec:
        r = await c.post("/api/v1/bridges", json=O2S)
        assert r.status_code == 201, r.text
        b = hub.bridges.get("o2s")
        # 7.1 DBIRTH per root with typed metrics, properties and aliases
        await until(lambda: births(rec, "Line1") and births(rec, "Line2"), what="DBIRTHs")
        m = {x.name: x for x in births(rec, "Line1")[-1].metrics}
        assert set(m) == {"Temp", "Setpoint", "Speed"}
        assert m["Temp"].datatype == "Float" and m["Temp"].properties["engUnit"] == "°C"
        assert (m["Temp"].properties["engLow"], m["Temp"].properties["engHigh"]) == (0.0, 200.0)
        assert m["Temp"].properties.get("readOnly") is True and "readOnly" not in m["Setpoint"].properties
        assert m["Temp"].value == pytest.approx(20.0)
        aliases = {n: x.alias for n, x in m.items()}
        assert all(a is not None for a in aliases.values())
        assert births(rec, "Line2")[-1].metrics[0].datatype == "UInt32"

        # 7.2 report by exception, batched
        rec.clear()
        for name, v in (("Line1/Temp", 21.0), ("Line1/Setpoint", 51.0), ("Line1/Speed", 2)):
            hub.tags.write(name, ValueRecord(v))
        await until(lambda: rec.of_type("DDATA"), what="DDATA")
        await asyncio.sleep(0.3)
        ddata = [x for x in rec.of_type("DDATA") if x.parsed.device == "Line1"]
        assert len(ddata) == 1
        types = {a: x.datatype for a, x in zip(aliases.values(), m.values(), strict=True)}
        got = ddata[0].decode(known_types=types).metrics
        assert {x.alias: x.value for x in got} == {aliases["Temp"]: pytest.approx(21.0),
                                                   aliases["Setpoint"]: 51.0, aliases["Speed"]: 2}
        assert all(x.name is None for x in got)

        # quality mapping
        rec.clear()
        hub.tags.write("Line1/Speed", ValueRecord(2, Quality.BAD))
        await until(lambda: [x for x in rec.of_type("DDATA") if x.parsed.device == "Line1"], what="bad DDATA")
        (bad,) = rec.of_type("DDATA")[0].decode(known_types=types).metrics
        assert bad.properties["Quality"] == 0
        rec.clear()
        hub.tags.write("Line1/Speed", ValueRecord(3))
        await until(lambda: [x for x in rec.of_type("DDATA") if x.parsed.device == "Line1"], what="good DDATA")
        (good,) = rec.of_type("DDATA")[0].decode(known_types=types).metrics
        assert good.properties["Quality"] == 192

        # structure change: a new variable -> new DBIRTH including it
        rec.clear()
        await hub.tags.create({"name": "Line1/New", "datatype": "bool", "value": True})
        await until(lambda: births(rec, "Line1"), timeout=8, what="DBIRTH after structure change")
        assert "New" in {x.name for x in births(rec, "Line1")[-1].metrics}

        # 7.3 DCMD -> OPC UA write for allow-listed items, rejected otherwise
        rec.clear()
        await send_cmd(broker.url, "Line1", "Setpoint", "Double", 60.0)
        await until(lambda: hub.tags.get("Line1/Setpoint").current.value == 60.0, what="DCMD write")
        await until(lambda: rec.of_type("DDATA"), what="DDATA after DCMD")
        assert b.writes_forwarded == 1
        await send_cmd(broker.url, "Line1", "Temp", "Float", 99.0)
        await until(lambda: b.writes_rejected == 1, what="rejected")
        assert hub.tags.get("Line1/Temp").current.value == pytest.approx(21.0)

        # aliases are stable when the bridge is defined again
        rec.clear()
        assert (await c.delete("/api/v1/bridges/o2s")).status_code == 204
        await until(lambda: [x for x in rec.of_type("DDEATH") if x.parsed.device == "Line1"], what="DDEATH")
        assert (await c.post("/api/v1/bridges", json=O2S)).status_code == 201
        await until(lambda: births(rec, "Line1"), what="DBIRTH again")
        again = {x.name: x.alias for x in births(rec, "Line1")[-1].metrics}
        assert {k: again[k] for k in aliases} == aliases


async def test_opcua_to_sparkplug_source_loss(env):
    hub, c, broker, info, _, _ = env
    r = await c.post("/api/v1/connectors", json={"id": "plc", "kind": "opcua",
                                                 "config": {"endpoint_url": info.url}})
    assert r.status_code == 201
    await wait_state(c, "plc", "running")
    async with Recorder(broker.url, "spBv1.0/HubG/#") as rec:
        r = await c.post("/api/v1/bridges", json={
            "id": "demo", "type": "opcua-to-sparkplug",
            "source": {"connector": "plc", "roots": ["nsu=urn:opcua-server:demo;s=Demo"], "exclude": ["*Random*"]},
            "target": {"connector": "spe"}})
        assert r.status_code == 201, r.text
        await until(lambda: births(rec, "Demo"), what="DBIRTH Demo")
        assert {"Sine", "Ramp", "Counter"} <= {x.name for x in births(rec, "Demo")[-1].metrics}
        await until(lambda: [x for x in rec.of_type("DDATA") if x.parsed.device == "Demo"], what="DDATA")
        rec.clear()
        r = await c.patch("/api/v1/connectors/plc", json={"enabled": False})
        assert r.status_code == 200, r.text
        await until(lambda: [x for x in rec.of_type("DDEATH") if x.parsed.device == "Demo"], what="DDEATH")
        rec.clear()
        r = await c.patch("/api/v1/connectors/plc", json={"enabled": True})
        await until(lambda: births(rec, "Demo"), timeout=10, what="DBIRTH after recovery")
