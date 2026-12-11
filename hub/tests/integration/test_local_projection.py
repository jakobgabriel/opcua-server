"""Tag registry projected onto the real server (tag-registry spec)."""

from __future__ import annotations

import asyncio
import time

import pytest
from asyncua import Client, ua
from asyncua.ua.uaerrors import BadUserAccessDenied

from opcua_ramp_hub.config import ServerConn
from opcua_ramp_hub.local import LocalServer
from opcua_ramp_hub.tags import TagRegistry
from opcua_ramp_hub.values import ValueRecord

from .conftest import HUB_PASSWORD, HUB_USER

pytestmark = pytest.mark.integration


def conn_for(info) -> ServerConn:
    return ServerConn(
        endpoint=info.url, user=HUB_USER, password=HUB_PASSWORD,
        security_policy="Basic256Sha256", security_mode="SignAndEncrypt",
        client_cert=str(info.client_cert), client_key=str(info.client_key),
    )


@pytest.fixture
async def hub(opcua_server):
    tags = TagRegistry()
    await tags.create({"name": "Pre/Existing", "datatype": "int32", "value": 7})
    local = LocalServer(conn_for(opcua_server), tags, historizing=True)
    local.start()
    await local.wait_ready()
    client = Client(opcua_server.url, timeout=5)
    await client.connect()
    ns = await client.get_namespace_index("urn:opcua-ramp:hub")
    yield tags, local, client, ns
    await client.disconnect()
    await local.stop()


async def eventually(fn, timeout=2.0):
    deadline = time.monotonic() + timeout
    while True:
        try:
            return await fn()
        except AssertionError:
            if time.monotonic() > deadline:
                raise
            await asyncio.sleep(0.02)


async def test_existing_tag_synced_on_connect(hub):
    tags, local, client, ns = hub
    node = client.get_node(ua.NodeId("Pre/Existing", ns))

    async def check():
        assert await node.read_value() == 7

    await eventually(check)
    assert await node.read_data_type() == ua.NodeId(ua.ObjectIds.Int32)


async def test_tag_node_with_folders_units_and_value(hub):
    tags, local, client, ns = hub
    await tags.create({"name": "Line1/Speed", "datatype": "double", "unit": "m/min",
                       "display_path": ["Line 1", "Speed"]})
    folder = client.get_node(ua.NodeId("folder:Line1", ns))
    assert (await folder.read_browse_name()).Name == "Line 1"
    hub_root = client.get_node(ua.NodeId("folder:", ns))
    objects = client.nodes.objects
    assert hub_root.nodeid in [c.nodeid for c in await objects.get_children()]

    node = client.get_node(ua.NodeId("Line1/Speed", ns))
    assert await node.read_data_type() == ua.NodeId(ua.ObjectIds.Double)
    eu = await node.get_child("0:EngineeringUnits")
    assert (await eu.read_value()).DisplayName.Text == "m/min"

    # REST write is visible within 100 ms and reaches subscriptions
    received = []

    class H:
        def datachange_notification(self, n, val, data):
            received.append(val)

    sub = await client.create_subscription(20, H())
    await sub.subscribe_data_change(node)
    t0 = time.monotonic()
    tags.write("Line1/Speed", ValueRecord(42.0, origin="api"))

    async def check():
        dv = await node.read_data_value()
        assert dv.Value.Value == 42.0 and dv.StatusCode.is_good()

    await eventually(check)
    assert time.monotonic() - t0 < 0.1 + 0.05  # 100 ms budget plus read round trip

    async def got():
        assert 42.0 in received

    await eventually(got)


async def test_quality_maps_to_status(hub):
    tags, local, client, ns = hub
    await tags.create({"name": "Q", "datatype": "double"})
    tags.write("Q", ValueRecord(1.0, quality="bad", status_detail="BadNoCommunication"))
    node = client.get_node(ua.NodeId("Q", ns))

    async def check():
        dv = await node.read_data_value(raise_on_bad_status=False)
        assert dv.StatusCode.value == ua.StatusCodes.BadNoCommunication

    await eventually(check)


async def test_delete_removes_node_and_empty_folders(hub):
    tags, local, client, ns = hub
    await tags.create({"name": "A/B/C", "datatype": "bool"})
    await tags.create({"name": "A/Keep", "datatype": "bool"})
    await tags.delete("A/B/C")
    for nid in ("A/B/C", "folder:A/B"):
        with pytest.raises(ua.UaError):
            await client.get_node(ua.NodeId(nid, ns)).read_browse_name()
    assert (await client.get_node(ua.NodeId("folder:A", ns)).read_browse_name()).Name == "A"


async def test_opcua_client_write_updates_tag_without_echo(hub):
    tags, local, client, ns = hub
    await tags.create({"name": "Line1/Start", "datatype": "bool", "value": False})
    seen = []
    tags.on_value(lambda t, r: seen.append((t.name, r.value, r.origin)))
    await asyncio.sleep(0.2)
    seen.clear()
    await client.get_node(ua.NodeId("Line1/Start", ns)).write_value(ua.Variant(True, ua.VariantType.Boolean))

    async def check():
        assert tags.get("Line1/Start").current.value is True

    await eventually(check)
    assert seen == [("Line1/Start", True, "opcua-client")]

    # a hub-side write does not come back as a client write
    seen.clear()
    tags.write("Line1/Start", ValueRecord(False, origin="api"))
    await asyncio.sleep(0.3)
    assert seen == [("Line1/Start", False, "api")]


async def test_read_only_tag_rejects_client_writes(hub):
    tags, local, client, ns = hub
    await tags.create({"name": "RO", "datatype": "double", "access": "read", "value": 1.0})
    with pytest.raises(BadUserAccessDenied):
        await client.get_node(ua.NodeId("RO", ns)).write_value(ua.Variant(2.0, ua.VariantType.Double))
    assert tags.get("RO").current.value == 1.0
    tags.write("RO", ValueRecord(3.0))

    async def check():
        assert await client.get_node(ua.NodeId("RO", ns)).read_value() == 3.0

    await eventually(check)


async def test_history(hub):
    tags, local, client, ns = hub
    await tags.create({"name": "H", "datatype": "double"})
    for v in (1.0, 2.0, 3.0):
        tags.write("H", ValueRecord(v))
        await local.flush()
    hist = await local.history(tags.get("H"), None, None, 100)
    assert [r.value for r in hist] == [1.0, 2.0, 3.0]


async def test_tag_without_value_stays_without_value(hub, caplog):
    tags, local, client, ns = hub
    await tags.create({"name": "Empty", "datatype": "double"})
    await asyncio.sleep(0.5)  # node creation, initial notification, a few flushes
    assert tags.get("Empty").current.value is None
    assert tags.get("Empty").current.quality == "uncertain"
    assert "flush failed" not in caplog.text
    # a real client write is still taken
    await client.get_node(ua.NodeId("Empty", ns)).write_value(ua.DataValue(ua.Variant(2.5, ua.VariantType.Double)))

    async def check():
        assert tags.get("Empty").current.value == 2.5

    await eventually(check)
