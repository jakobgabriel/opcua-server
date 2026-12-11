"""The ``sparkplug`` connector against Mosquitto, with scripted edge nodes and hosts."""

from __future__ import annotations

import asyncio

import pytest

from opcua_hub.connectors.registry import KindRegistry
from opcua_hub.connectors.runtime import ConnectorManager
from opcua_hub.connectors.sparkplug import EdgeMetric, SparkplugConnector, codec
from opcua_hub.connectors.sparkplug.codec import OutMetric
from opcua_hub.values import Quality, ValueRecord

from .spb_sim import EdgeSim, Recorder, SimMetric, drop

pytestmark = pytest.mark.integration


async def until(cond, timeout=5.0):
    for _ in range(int(timeout * 50)):
        try:
            if cond():
                return
        except Exception:  # noqa: BLE001
            pass
        await asyncio.sleep(0.02)
    raise AssertionError("condition not met")


@pytest.fixture
def manager():
    kinds = KindRegistry()
    kinds.register(SparkplugConnector)
    return ConnectorManager(kinds)


async def start(manager, cid, broker, **config):
    inst = await manager.create({"id": cid, "kind": "sparkplug",
                                 "config": {"broker_url": broker.url, **config}})
    await until(lambda: inst.state.value in ("running", "degraded"), 10)
    return inst


# -- host role ------------------------------------------------------------------------------

async def test_host_state_and_will(broker, manager):
    async with Recorder(broker.url, "spBv1.0/STATE/#") as rec:
        inst = await start(manager, "h", broker, role="host", host_id="scada1")
        m = await rec.wait_for(lambda m: m.json()["online"] is True)
        assert m.topic == "spBv1.0/STATE/scada1"
        rec.clear()
        # unexpected loss of the connection: the broker publishes the will
        drop(inst.connector.host.client)
        m = await rec.wait_for(lambda m: m.json()["online"] is False)
        assert m.topic == "spBv1.0/STATE/scada1"
        await manager.stop_all()

    # the retained STATE is offline after a clean stop too
    async with Recorder(broker.url, "spBv1.0/STATE/#") as rec:
        m = await rec.wait_for(lambda m: m.retain)
        assert m.json()["online"] is False


async def test_host_alias_resolution_and_subscription(broker, manager):
    inst = await start(manager, "h", broker, role="host", host_id="scada1")
    got = []
    await inst.subscribe("G1/E1:#", {}, lambda addr, r: got.append((addr, r.value)))
    edge = EdgeSim(broker.url, "G1", "E1")
    await edge.connect()
    await edge.nbirth([SimMetric("Temp", "Double", 20.0, alias=7)])
    await until(lambda: ("G1/E1:Temp", 20.0) in got)
    await edge.send("NDATA", [OutMetric(None, "Double", 21.5, alias=7, with_type=False)])
    await until(lambda: ("G1/E1:Temp", 21.5) in got)
    assert (await inst.read(["G1/E1:Temp"]))[0].value == 21.5
    assert edge.rebirth_requests() == []
    await edge.close()
    await manager.stop_all()


async def test_host_ndeath_bdseq(broker, manager):
    inst = await start(manager, "h", broker, role="host", host_id="scada1")
    host = inst.connector.host
    edge = EdgeSim(broker.url, "G1", "E1", bd_seq=5)
    await edge.connect()
    await edge.nbirth([SimMetric("Temp", "Double", 20.0, alias=1)])
    await until(lambda: host.nodes[("G1", "E1")].online)
    # NDEATH from an older session is ignored
    await edge.client.publish("spBv1.0/G1/NDEATH/E1",
                              codec.encode_payload([OutMetric("bdSeq", "Int64", 4)]), qos=1)
    await asyncio.sleep(0.3)
    assert host.nodes[("G1", "E1")].online
    assert (await inst.read(["G1/E1:Temp"]))[0].quality == Quality.GOOD
    # the will of the current session marks everything stale
    edge.kill()
    await until(lambda: not host.nodes[("G1", "E1")].online)
    rec = (await inst.read(["G1/E1:Temp"]))[0]
    assert rec.quality == Quality.UNCERTAIN and rec.status_detail == "stale" and rec.value == 20.0
    await manager.stop_all()


async def test_host_seq_gap_requests_one_rebirth(broker, manager):
    inst = await start(manager, "h", broker, role="host", host_id="scada1", reorder_timeout_ms=300)
    host = inst.connector.host
    edge = EdgeSim(broker.url, "G1", "E1")
    await edge.connect()
    await edge.nbirth([SimMetric("C", "Int32", 0, alias=1)])
    await until(lambda: ("G1", "E1") in host.nodes and host.nodes[("G1", "E1")].online)
    await edge.send("NDATA", [OutMetric(None, "Int32", 1, alias=1, with_type=False)], seq=1)
    await edge.send("NDATA", [OutMetric(None, "Int32", 4, alias=1, with_type=False)], seq=4)
    await asyncio.sleep(0.15)
    assert edge.rebirth_requests() == []  # still inside the reorder window
    await until(lambda: len(edge.rebirth_requests()) == 1, 3)
    assert (await inst.read(["G1/E1:C"]))[0].value == 4  # data kept flowing
    await edge.send("NDATA", [OutMetric(None, "Int32", 9, alias=1, with_type=False)], seq=9)
    await asyncio.sleep(0.6)
    assert len(edge.rebirth_requests()) == 1  # rate-limited
    await edge.close()
    await manager.stop_all()


async def test_host_reorders_late_messages(broker, manager):
    inst = await start(manager, "h", broker, role="host", host_id="scada1", reorder_timeout_ms=1000)
    host = inst.connector.host
    edge = EdgeSim(broker.url, "G1", "E1")
    await edge.connect()
    await edge.nbirth([SimMetric("C", "Int32", 0, alias=1)])
    await until(lambda: ("G1", "E1") in host.nodes and host.nodes[("G1", "E1")].online)
    seen = []
    await inst.subscribe("G1/E1:C", {}, lambda a, r: seen.append(r.value))
    await edge.send("NDATA", [OutMetric(None, "Int32", 2, alias=1, with_type=False)], seq=2)
    await edge.send("NDATA", [OutMetric(None, "Int32", 1, alias=1, with_type=False)], seq=1)
    await until(lambda: seen[-2:] == [1, 2])
    await asyncio.sleep(1.2)
    assert edge.rebirth_requests() == []
    await edge.close()
    await manager.stop_all()


async def test_host_data_before_birth_and_unknown_alias(broker, manager):
    await start(manager, "h", broker, role="host", host_id="scada1", rebirth_min_interval_ms=0)
    edge = EdgeSim(broker.url, "G2", "E9")
    await edge.connect()
    await edge.send("NDATA", [OutMetric("x", "Int32", 1)], seq=3)
    await until(lambda: len(edge.rebirth_requests()) == 1)
    await edge.nbirth([SimMetric("x", "Int32", 0, alias=1)])
    await asyncio.sleep(0.2)
    await edge.send("NDATA", [OutMetric(None, "Int32", 1, alias=99, with_type=False)])
    await until(lambda: len(edge.rebirth_requests()) == 2)
    await edge.close()
    await manager.stop_all()


async def test_host_device_death_and_command(broker, manager):
    inst = await start(manager, "h", broker, role="host", host_id="scada1")
    host = inst.connector.host
    edge = EdgeSim(broker.url, "G1", "E1")
    await edge.connect()
    await edge.nbirth([])
    await edge.dbirth("D1", [SimMetric("Setpoint", "Double", 50.0, alias=3)])
    await until(lambda: host.nodes[("G1", "E1")].devices["D1"].online)
    await inst.write("G1/E1/D1:Setpoint", ValueRecord(55.0))
    await until(lambda: any(m.topic == "spBv1.0/G1/DCMD/E1/D1" for m in edge.commands))
    cmd = next(m for m in edge.commands if m.topic == "spBv1.0/G1/DCMD/E1/D1").decode()
    assert [(m.name, m.alias, m.datatype, m.value) for m in cmd.metrics] == [("Setpoint", 3, "Double", 55.0)]
    await edge.send("DDEATH", [], "D1")
    await until(lambda: not host.nodes[("G1", "E1")].devices["D1"].online)
    with pytest.raises(Exception, match="offline"):
        await inst.write("G1/E1/D1:Setpoint", ValueRecord(1.0))
    items = await inst.browse("G1/E1/D1")
    assert [(i.name, i.datatype) for i in items] == [("Setpoint", "double")]
    await edge.close()
    await manager.stop_all()


# -- edge role ------------------------------------------------------------------------------

def edge_cfg(**kw):
    return {"role": "edge", "group_id": "Hub", "edge_node_id": "Edge1", **kw}


async def test_edge_birth_order_and_report_by_exception(broker, manager):
    async with Recorder(broker.url, "spBv1.0/Hub/#") as rec:
        inst = await start(manager, "e", broker, **edge_cfg())
        edge = inst.connector.edge
        await edge.define_device("Line1", [EdgeMetric("Temp", "Float", ValueRecord(20.5).stamped(),
                                                      properties={"engUnit": "°C"})])
        await edge.define_device("Line2", [EdgeMetric("Speed", "Int32", ValueRecord(3).stamped())])
        await edge.update("Line1", [("Temp", ValueRecord(21.0).stamped())])
        await rec.wait_for(lambda m: m.topic.endswith("DDATA/Edge1/Line1"))
        seq = [(m.parsed.message_type, m.parsed.device, m.decode().seq) for m in rec.messages]
        assert seq == [("NBIRTH", None, 0), ("DBIRTH", "Line1", 1), ("DBIRTH", "Line2", 2),
                       ("DDATA", "Line1", 3)]
        nb = rec.messages[0].decode()
        assert {m.name for m in nb.metrics} >= {"bdSeq", "Node Control/Rebirth"}
        db = rec.messages[1].decode().metrics[0]
        assert (db.name, db.datatype, db.properties["engUnit"]) == ("Temp", "Float", "°C")
        dd = rec.messages[3].decode(known_types={db.alias: "Float"}).metrics[0]
        assert (dd.name, dd.alias, dd.value) == (None, db.alias, 21.0)

        # rebirth on command: NBIRTH seq 0 and all DBIRTHs again
        rec.clear()
        await broker_publish(broker, "spBv1.0/Hub/NCMD/Edge1",
                             codec.encode_payload([OutMetric(codec.REBIRTH_METRIC, "Boolean", True)]))
        await rec.wait_for(lambda m: m.topic.endswith("DBIRTH/Edge1/Line2"))
        seq = [(m.parsed.message_type, m.decode().seq) for m in rec.messages
               if m.parsed.message_type != "NCMD"]
        assert seq == [("NBIRTH", 0), ("DBIRTH", 1), ("DBIRTH", 2)]
    await manager.stop_all()


async def broker_publish(broker, topic, payload):
    import aiomqtt
    async with aiomqtt.Client("127.0.0.1", broker.port, identifier="pub-helper") as c:
        await c.publish(topic, payload, qos=1)


async def test_edge_ndeath_will_and_bdseq(broker, manager):
    async with Recorder(broker.url, "spBv1.0/Hub/#") as rec:
        inst = await start(manager, "e", broker, **edge_cfg())
        nb = (await rec.wait_for(lambda m: "NBIRTH" in m.topic)).decode()
        bd = next(m.value for m in nb.metrics if m.name == "bdSeq")
        drop(inst.connector.edge.client)
        death = (await rec.wait_for(lambda m: "NDEATH" in m.topic)).decode()
        assert death.metrics[0].value == bd
        # the runtime reconnects with the next bdSeq
        rec.clear()
        nb2 = (await rec.wait_for(lambda m: "NBIRTH" in m.topic, 10)).decode()
        assert next(m.value for m in nb2.metrics if m.name == "bdSeq") == (bd + 1) % 256
    await manager.stop_all()


async def test_edge_aliases_persist(broker, manager):
    inst = await start(manager, "e", broker, **edge_cfg())
    await inst.connector.edge.define_device("D", [EdgeMetric("a", "Int32"), EdgeMetric("b", "Int32")])
    first = {n: m.alias for n, m in inst.connector.edge.devices["D"].items()}
    store = dict(manager.stores["e"])
    bd_before = store["bdSeq"]
    await manager.stop_all()

    m2 = ConnectorManager(manager.kinds)
    m2.stores["e"] = store
    inst2 = await start(m2, "e", broker, **edge_cfg())
    await inst2.connector.edge.define_device("D", [EdgeMetric("b", "Int32"), EdgeMetric("c", "Int32"),
                                                   EdgeMetric("a", "Int32")])
    again = {n: m.alias for n, m in inst2.connector.edge.devices["D"].items()}
    assert again["a"] == first["a"] and again["b"] == first["b"]
    assert again["c"] not in first.values()
    assert m2.stores["e"]["bdSeq"] == (bd_before + 1) % 256
    await m2.stop_all()


async def test_edge_waits_for_primary_host(broker, manager):
    import aiomqtt
    async with aiomqtt.Client("127.0.0.1", broker.port, identifier="scada-sim") as scada, \
            Recorder(broker.url, "spBv1.0/Hub/#") as rec:
        await scada.publish("spBv1.0/STATE/scada1", codec.state_payload(False), qos=1, retain=True)
        inst = await start(manager, "e", broker, **edge_cfg(primary_host_id="scada1"))
        await asyncio.sleep(0.8)
        assert rec.of_type("NBIRTH") == []
        assert inst.state.value == "degraded"
        await scada.publish("spBv1.0/STATE/scada1", codec.state_payload(True), qos=1, retain=True)
        await rec.wait_for(lambda m: "NBIRTH" in m.topic)
        await until(lambda: inst.state.value == "running")
        # primary goes away: NDEATH, then wait again
        rec.clear()
        await scada.publish("spBv1.0/STATE/scada1", codec.state_payload(False), qos=1, retain=True)
        await rec.wait_for(lambda m: "NDEATH" in m.topic)
        await asyncio.sleep(0.5)
        assert rec.of_type("NBIRTH") == []
        await scada.publish("spBv1.0/STATE/scada1", codec.state_payload(True), qos=1, retain=True)
        await rec.wait_for(lambda m: "NBIRTH" in m.topic)
        await scada.publish("spBv1.0/STATE/scada1", b"", qos=1, retain=True)
    await manager.stop_all()


async def test_edge_commands_reach_subscribers(broker, manager):
    inst = await start(manager, "e", broker, **edge_cfg())
    edge = inst.connector.edge
    await edge.define_device("Line1", [EdgeMetric("Setpoint", "Double", ValueRecord(1.0), writable=True)])
    got = []
    await inst.subscribe("Hub/Edge1/Line1:#", {}, lambda a, r: got.append((a, r.value)))
    alias = edge.devices["Line1"]["Setpoint"].alias
    await broker_publish(broker, "spBv1.0/Hub/DCMD/Edge1/Line1",
                         codec.encode_payload([OutMetric(None, "Double", 60.0, alias=alias, with_type=False)]))
    await until(lambda: got == [("Hub/Edge1/Line1:Setpoint", 60.0)])
    await manager.stop_all()


async def test_both_roles_use_two_sessions(broker, manager):
    inst = await start(manager, "b", broker, role="both", host_id="hubhost", group_id="Hub", edge_node_id="E")
    c = inst.connector
    assert c.host.client is not c.edge.client
    # the hub's own host sees the hub's own edge node
    await c.edge.define_device("D", [EdgeMetric("x", "Int32", ValueRecord(5).stamped())])
    await until(lambda: ("Hub", "E") in c.host.nodes and "D" in c.host.nodes[("Hub", "E")].devices)
    await inst.write("Hub/E/D:x", ValueRecord(6))  # own edge: publishes DDATA
    await until(lambda: c.host.nodes[("Hub", "E")].devices["D"].metrics["x"].record.value == 6)
    await manager.stop_all()
