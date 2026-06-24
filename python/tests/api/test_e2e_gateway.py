"""End-to-end gateway test against a real in-process OPC UA server.

Proves the dual-control property: a value written through the gateway is visible to
an independent OPC UA client. Opt-in (binds a TCP port):

    pytest -m e2e
"""
from __future__ import annotations

import asyncio

import pytest

pytestmark = pytest.mark.e2e

URL = "opc.tcp://127.0.0.1:48401/freeopcua/server/"


async def _run_server(ready: asyncio.Event, stop: asyncio.Event):
    from asyncua import Server, ua
    from asyncua.common.methods import uamethod

    server = Server()
    await server.init()
    server.set_endpoint(URL)
    idx = await server.register_namespace("urn:opcua-ramp:demo")
    obj = await server.nodes.objects.add_object(
        ua.NodeId("Demo", idx), ua.QualifiedName("Demo", idx)
    )
    setp = await obj.add_variable(
        ua.NodeId("Setpoint", idx), ua.QualifiedName("Setpoint", idx), 0.0
    )
    await setp.set_writable()
    await obj.add_variable(ua.NodeId("Sine", idx), ua.QualifiedName("Sine", idx), 0.5)

    @uamethod
    def add(parent, a, b):
        return a + b

    await obj.add_method(
        ua.NodeId("Add", idx),
        ua.QualifiedName("Add", idx),
        add,
        [ua.VariantType.Double, ua.VariantType.Double],
        [ua.VariantType.Double],
    )
    async with server:
        ready.set()
        await stop.wait()


async def test_gateway_dual_control():
    from asyncua import Client

    from opcua_server.api.models import MethodArg
    from opcua_server.api.opcua_client import OpcuaGateway
    from opcua_server.api.settings import ApiSettings

    ready, stop = asyncio.Event(), asyncio.Event()
    srv = asyncio.create_task(_run_server(ready, stop))
    try:
        await ready.wait()
        await asyncio.sleep(0.3)

        gw = OpcuaGateway(ApiSettings(opcua_url=URL, demo_ns_uri="urn:opcua-ramp:demo"))
        await gw.start()
        try:
            await asyncio.sleep(0.3)
            assert gw.connected

            # browse via the friendly alias
            names = {n.browse_name for n in (await gw.browse("ns=demo;s=Demo")).nodes}
            assert "2:Setpoint" in names and "2:Sine" in names

            # read
            assert (await gw.read("ns=2;s=Sine")).value == 0.5

            # write via gateway, read back, and confirm an independent client agrees
            assert (await gw.write("ns=2;s=Setpoint", 42.5, None)).value == 42.5
            async with Client(url=URL) as c:
                assert await c.get_node("ns=2;s=Setpoint").read_value() == 42.5

            # method call
            out = await gw.call_method(
                "ns=2;s=Demo",
                "ns=2;s=Add",
                [MethodArg(value=2.0, data_type="Double"), MethodArg(value=3.0, data_type="Double")],
            )
            assert out == [5.0]
        finally:
            await gw.stop()
    finally:
        stop.set()
        await srv
