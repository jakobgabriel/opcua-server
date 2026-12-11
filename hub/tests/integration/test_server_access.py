"""Server-side node management restriction (tag-registry spec: only the hub manages nodes)."""

from __future__ import annotations

import pytest
from asyncua import Client, ua
from asyncua.ua.uaerrors import BadUserAccessDenied

from .conftest import HUB_PASSWORD, HUB_USER, OPERATOR_PASSWORD, OPERATOR_USER, start_server, stop

pytestmark = pytest.mark.integration
HUB_NS = "urn:opcua-server:hub"


async def connect(info, user=None, password=None) -> Client:
    c = Client(info.url, timeout=5)
    c.application_uri = "urn:opcua-server:hub"
    if user:
        c.set_user(user)
        c.set_password(password)
        await c.set_security_string(info.security_string())
    await c.connect()
    return c


def var_item(ns: int, name: str, user_access: int | None = None) -> ua.AddNodesItem:
    attrs = ua.VariableAttributes()
    attrs.DisplayName = ua.LocalizedText(name)
    attrs.Value = ua.Variant(1.0, ua.VariantType.Double)
    attrs.DataType = ua.NodeId(ua.ObjectIds.Double)
    attrs.ValueRank = -1
    attrs.AccessLevel = ua.AccessLevel.CurrentRead.mask | ua.AccessLevel.CurrentWrite.mask
    attrs.SpecifiedAttributes = (
        ua.NodeAttributesMask.DisplayName | ua.NodeAttributesMask.Value | ua.NodeAttributesMask.DataType
        | ua.NodeAttributesMask.ValueRank | ua.NodeAttributesMask.AccessLevel
    )
    if user_access is not None:
        attrs.UserAccessLevel = user_access
        attrs.SpecifiedAttributes |= ua.NodeAttributesMask.UserAccessLevel
    item = ua.AddNodesItem()
    item.RequestedNewNodeId = ua.NodeId(name, ns)
    item.BrowseName = ua.QualifiedName(name, ns)
    item.NodeClass = ua.NodeClass.Variable
    item.ParentNodeId = ua.NodeId(ua.ObjectIds.ObjectsFolder)
    item.ReferenceTypeId = ua.NodeId(ua.ObjectIds.Organizes)
    item.TypeDefinition = ua.NodeId(ua.ObjectIds.BaseDataVariableType)
    item.NodeAttributes = attrs
    return item


async def add(client: Client, item: ua.AddNodesItem) -> ua.StatusCode:
    res = await client.uaclient.add_nodes([item])
    return res[0].StatusCode


async def delete(client: Client, item: ua.DeleteNodesItem) -> ua.StatusCode:
    params = ua.DeleteNodesParameters()
    params.NodesToDelete = [item]
    res = await client.uaclient.delete_nodes(params)
    return res[0]


async def test_anonymous_and_ordinary_users_cannot_add_nodes(opcua_server):
    for user, pw in ((None, None), (OPERATOR_USER, OPERATOR_PASSWORD)):
        c = await connect(opcua_server, user, pw)
        try:
            ns = await c.get_namespace_index(HUB_NS)
            status = await add(c, var_item(ns, f"x-{user}"))
            assert status.value == ua.StatusCodes.BadUserAccessDenied
        finally:
            await c.disconnect()


async def test_hub_user_adds_and_deletes_in_hub_namespace_only(opcua_server):
    c = await connect(opcua_server, HUB_USER, HUB_PASSWORD)
    try:
        ns = await c.get_namespace_index(HUB_NS)
        demo_ns = await c.get_namespace_index("urn:opcua-server:demo")
        assert (await add(c, var_item(ns, "Speed"))).is_good()
        assert (await add(c, var_item(demo_ns, "Intruder"))).value == ua.StatusCodes.BadUserAccessDenied

        item = ua.DeleteNodesItem()
        item.NodeId = ua.NodeId("Sine", demo_ns)
        item.DeleteTargetReferences = True
        res = await delete(c, item)
        assert res.value == ua.StatusCodes.BadUserAccessDenied

        item.NodeId = ua.NodeId("Speed", ns)
        res = await delete(c, item)
        assert res.is_good()
    finally:
        await c.disconnect()


async def test_read_only_user_access_level(opcua_server):
    hub = await connect(opcua_server, HUB_USER, HUB_PASSWORD)
    anon = await connect(opcua_server)
    try:
        ns = await hub.get_namespace_index(HUB_NS)
        ro = ua.AccessLevel.CurrentRead.mask
        assert (await add(hub, var_item(ns, "ReadOnly", user_access=ro))).is_good()
        assert (await add(hub, var_item(ns, "Writable"))).is_good()

        # The hub can still update a read-only tag ...
        await hub.get_node(ua.NodeId("ReadOnly", ns)).write_value(ua.Variant(5.0, ua.VariantType.Double))
        # ... other sessions cannot.
        with pytest.raises(BadUserAccessDenied):
            await anon.get_node(ua.NodeId("ReadOnly", ns)).write_value(ua.Variant(6.0, ua.VariantType.Double))
        assert await anon.get_node(ua.NodeId("ReadOnly", ns)).read_value() == 5.0
        await anon.get_node(ua.NodeId("Writable", ns)).write_value(ua.Variant(7.0, ua.VariantType.Double))
    finally:
        await anon.disconnect()
        await hub.disconnect()


async def test_escape_hatch_restores_library_default(tmp_path):
    info = start_server(tmp_path, auth={"anonymous": True, "allow_node_management_all": True})
    try:
        c = await connect(info)
        try:
            ns = await c.get_namespace_index("urn:opcua-server:demo")
            assert (await add(c, var_item(ns, "Anything"))).is_good()
        finally:
            await c.disconnect()
    finally:
        stop(info.proc)
