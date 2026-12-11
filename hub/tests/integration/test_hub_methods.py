"""Methods implemented by the hub on the real server (spec server/hub-methods)."""

from __future__ import annotations

import asyncio
import time

import pytest
from asyncua import Client, ua
from asyncua.ua.uaerrors import UaStatusCodeError

from opcua_hub.local import HubMethod, LocalServer, MethodFailed
from opcua_hub.tags import TagRegistry

from .conftest import HUB_PASSWORD, HUB_USER, start_server, stop
from .test_local_projection import conn_for

pytestmark = pytest.mark.integration


async def eventually(fn, timeout=3.0):
    deadline = time.monotonic() + timeout
    while True:
        try:
            return await fn()
        except (AssertionError, UaStatusCodeError):
            if time.monotonic() > deadline:
                raise
            await asyncio.sleep(0.05)


@pytest.fixture
def server(tmp_path):
    info = start_server(tmp_path, hub={"method_timeout_ms": 1000})
    yield info
    stop(info.proc)


async def start_hub(info, methods):
    local = LocalServer(conn_for(info), TagRegistry())
    for m in methods:
        await local.add_method(m)
    local.start()
    await local.wait_ready()
    return local


async def start_cmd(values):
    if values[0] < 0:
        raise MethodFailed("BadOutOfRange")
    return [values[0] * 2, f"speed {values[0]}"]


async def never(values):
    await asyncio.sleep(30)
    return []


START = HubMethod("Line1/Mixer", "Start", start_cmd, inputs=[("speed", "double")],
                  outputs=[("doubled", "double"), ("text", "string")])
SLOW = HubMethod("Line1/Mixer", "Slow", never)


async def test_round_trip(server):
    local = await start_hub(server, [START, SLOW])
    client = Client(server.url, timeout=5)
    await client.connect()
    try:
        ns = await client.get_namespace_index("urn:opcua-server:hub")
        obj = client.get_node(ua.NodeId("folder:Line1/Mixer", ns))
        method = client.get_node(ua.NodeId("method:Line1/Mixer/Start", ns))
        args = await client.get_node(ua.NodeId("method:Line1/Mixer/Start#InputArguments", ns)).read_value()
        assert [a.Name for a in args] == ["speed"]
        assert (await method.read_browse_name()).Name == "Start"

        out = await eventually(lambda: obj.call_method(method, ua.Variant(120.0, ua.VariantType.Double)))
        assert out == [240.0, "speed 120.0"]

        with pytest.raises(UaStatusCodeError) as err:
            await obj.call_method(method, ua.Variant(-1.0, ua.VariantType.Double))
        assert err.value.code == ua.StatusCodes.BadOutOfRange

        with pytest.raises(UaStatusCodeError) as err:
            await obj.call_method(method)
        assert err.value.code == ua.StatusCodes.BadArgumentsMissing

        # no answer within hub.method_timeout_ms
        t0 = time.monotonic()
        with pytest.raises(UaStatusCodeError) as err:
            await obj.call_method(client.get_node(ua.NodeId("method:Line1/Mixer/Slow", ns)))
        assert err.value.code == ua.StatusCodes.BadTimeout
        assert time.monotonic() - t0 < 3
    finally:
        await client.disconnect()
        await local.stop()


async def test_hub_offline_and_resync(server):
    local = await start_hub(server, [START])
    client = Client(server.url, timeout=5)
    await client.connect()
    try:
        ns = await client.get_namespace_index("urn:opcua-server:hub")
        obj = client.get_node(ua.NodeId("folder:Line1/Mixer", ns))
        method = client.get_node(ua.NodeId("method:Line1/Mixer/Start", ns))
        await eventually(lambda: obj.call_method(method, ua.Variant(1.0, ua.VariantType.Double)))
        await local.stop()
        # the hub's nodes stay until it reconnects; calls fail fast meanwhile
        t0 = time.monotonic()
        with pytest.raises(UaStatusCodeError) as err:
            await obj.call_method(method, ua.Variant(1.0, ua.VariantType.Double))
        assert err.value.code == ua.StatusCodes.BadServerNotConnected
        assert time.monotonic() - t0 < 0.5

        # a new hub session resyncs: _Calls survives, the method is recreated and works again
        local = await start_hub(server, [START])
        out = await eventually(lambda: obj.call_method(method, ua.Variant(2.0, ua.VariantType.Double)))
        assert out[0] == 4.0
        await local.remove_method(START.key)
        with pytest.raises(UaStatusCodeError):
            await method.read_browse_name()
    finally:
        await client.disconnect()
        await local.stop()


async def test_complete_is_hub_only_and_checks_call_id(server):
    local = await start_hub(server, [])
    hub = Client(server.url, timeout=5)
    hub.set_user(HUB_USER)
    hub.set_password(HUB_PASSWORD)
    await hub.set_security_string(server.security_string())
    anon = Client(server.url, timeout=5)
    await hub.connect()
    await anon.connect()
    try:
        ns = await anon.get_namespace_index("urn:opcua-server:hub")
        args = (ua.Variant("c999", ua.VariantType.String), ua.Variant(ua.StatusCode(0), ua.VariantType.StatusCode),
                ua.Variant([], ua.VariantType.Variant))
        for c, code in ((anon, ua.StatusCodes.BadUserAccessDenied), (hub, ua.StatusCodes.BadInvalidArgument)):
            calls = c.get_node(ua.NodeId("_Calls", ns))
            with pytest.raises(UaStatusCodeError) as err:
                await calls.call_method(ua.NodeId("_Calls/Complete", ns), *args)
            assert err.value.code == code
    finally:
        await hub.disconnect()
        await anon.disconnect()
        await local.stop()
