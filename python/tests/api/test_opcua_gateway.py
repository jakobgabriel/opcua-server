from __future__ import annotations

import datetime as dt

from opcua_server.api.opcua_client import OpcuaGateway, _access_level_names, _isoformat
from opcua_server.api.settings import ApiSettings


def test_access_level_names():
    assert _access_level_names(0) == []
    assert _access_level_names(1) == ["CurrentRead"]
    assert _access_level_names(3) == ["CurrentRead", "CurrentWrite"]
    assert _access_level_names(0x05) == ["CurrentRead", "HistoryRead"]


def test_isoformat():
    assert _isoformat(None) is None
    d = dt.datetime(2026, 6, 24, 12, 0, 0)
    assert _isoformat(d).startswith("2026-06-24T12:00:00")
    assert _isoformat("already-a-string") == "already-a-string"


def test_demo_alias_resolution():
    gw = OpcuaGateway(ApiSettings())
    gw._demo_ns = 2
    assert gw._resolve_node_id("ns=demo;s=Sine") == "ns=2;s=Sine"
    # untouched when not the demo alias
    assert gw._resolve_node_id("ns=1;i=2001") == "ns=1;i=2001"


def test_demo_alias_noop_without_namespace():
    gw = OpcuaGateway(ApiSettings())
    gw._demo_ns = None
    assert gw._resolve_node_id("ns=demo;s=Sine") == "ns=demo;s=Sine"


def test_variant_typed_and_untyped():
    from asyncua import ua

    gw = OpcuaGateway(ApiSettings())
    v = gw._variant(42.0, "Double")
    assert v.VariantType == ua.VariantType.Double
    # untyped falls back to asyncua's python-type guess (non-None VariantType)
    assert gw._variant("hello", None).Value == "hello"


def test_require_client_raises_when_disconnected():
    import pytest

    from opcua_server.api.errors import GatewayNotConnected

    gw = OpcuaGateway(ApiSettings())
    with pytest.raises(GatewayNotConnected):
        gw._require_client()
