from __future__ import annotations

import asyncio

import pytest

from opcua_ramp_hub.connectors.registry import KindRegistry
from opcua_ramp_hub.connectors.runtime import ConnectorManager, State
from opcua_ramp_hub.errors import HubError
from opcua_ramp_hub.routing import RouteManager
from opcua_ramp_hub.tags import TagRegistry
from opcua_ramp_hub.values import Capability, ValueRecord

from .memory_kind import MemoryConnector


class WildMemory(MemoryConnector):
    """Memory kind with MQTT-like '+' wildcards, for tag_template tests."""

    kind = "wild"

    def matches(self, pattern, address):
        return self.wildcard_parts(pattern, address) is not None or pattern == address

    def has_wildcards(self, address):
        return "+" in address

    def wildcard_parts(self, pattern, address):
        p, a = pattern.split("/"), address.split("/")
        if "+" not in p or len(p) != len(a):
            return None
        out = []
        for x, y in zip(p, a, strict=True):
            if x == "+":
                out.append(y)
            elif x != y:
                return None
        return out

    async def write(self, address, value, options):
        self.store[address] = value
        for pattern, sink in list(self.sinks.values()):
            if self.matches(pattern, address):
                sink(address, value)


class ReadOnlyKind(MemoryConnector):
    kind = "ro"
    capabilities = frozenset({Capability.READ})


@pytest.fixture
async def env():
    kinds = KindRegistry()
    for k in (MemoryConnector, WildMemory, ReadOnlyKind):
        k.starts = 0
        kinds.register(k)
    conns = ConnectorManager(kinds)
    tags = TagRegistry()
    routes = RouteManager(tags, conns)
    for cid, kind in (("m1", "memory"), ("w1", "wild"), ("r1", "ro")):
        inst = await conns.create({"id": cid, "kind": kind})
        while inst.state != State.RUNNING:
            await asyncio.sleep(0.005)
    yield tags, conns, routes
    await routes.stop_all()
    await conns.stop_all()


async def settle(cond, timeout=2.0):
    loop = asyncio.get_running_loop()
    end = loop.time() + timeout
    while not cond():
        if loop.time() > end:
            raise AssertionError("condition not met")
        await asyncio.sleep(0.01)


# -- 5.1 validation ------------------------------------------------------------

@pytest.mark.parametrize(
    ("spec", "code"),
    [
        ({"id": "r", "source": "m1:a", "target": "m1:b"}, "invalid_route"),
        ({"id": "r", "source": "tag:A", "target": "tag:A"}, "invalid_route"),
        ({"id": "r", "source": "nope:a", "target": "tag:X"}, "invalid_route"),
        ({"id": "r", "source": "tag:A", "target": "r1:x"}, "capability_not_supported"),
        ({"id": "r", "source": "m1:a b", "target": "tag:X"}, "invalid_address"),
        ({"id": "r", "source": "r1:a", "target": "tag:X", "mode": "subscribe"}, "capability_not_supported"),
        ({"id": "r", "source": "m1:a", "target": "tag:X", "create_tag": False}, "invalid_route"),
        ({"id": "r", "source": "m1:a", "target": "tag:X", "deadband": {"foo": 1}}, "invalid_route"),
        ({"id": "R!", "source": "m1:a", "target": "tag:X"}, "invalid_route"),
    ],
)
async def test_route_validation(env, spec, code):
    tags, conns, routes = env
    await tags.create({"name": "A", "datatype": "double"})
    with pytest.raises(HubError) as exc:
        await routes.create(spec)
    assert exc.value.code == code


async def test_connector_to_connector_error_suggests_tag(env):
    _, _, routes = env
    with pytest.raises(HubError) as exc:
        await routes.create({"id": "r", "source": "m1:a", "target": "w1:b"})
    assert "tag" in exc.value.message


async def test_poll_mode_selected_for_read_only_kind(env):
    tags, conns, routes = env
    r = await routes.create({"id": "r", "source": "r1:a", "target": "tag:P", "poll_interval_ms": 50})
    assert r.mode == "poll"
    conns.get("r1").connector.store["a"] = ValueRecord(5).stamped()
    await settle(lambda: "P" in tags and tags.get("P").current.value == 5)


# -- 5.2 transforms --------------------------------------------------------------

async def test_connector_to_tag_with_extract_and_scale(env):
    tags, conns, routes = env
    await routes.create({"id": "r", "source": "m1:temp", "target": "tag:Line1/Temp",
                         "extract": "/data/temp", "scale": {"factor": 0.1, "offset": 0}})
    await conns.get("m1").write("temp", ValueRecord({"data": {"temp": 215}}))
    await settle(lambda: "Line1/Temp" in tags)
    assert tags.get("Line1/Temp").current.value == pytest.approx(21.5)
    assert tags.get("Line1/Temp").datatype == "double"


async def test_deadband(env):
    tags, conns, routes = env
    seen = []
    tags.on_value(lambda t, r: seen.append(r.value))
    route = await routes.create({"id": "r", "source": "m1:v", "target": "tag:V", "deadband": {"absolute": 0.5}})
    for v in (10.0, 10.2, 10.6):
        await conns.get("m1").write("v", ValueRecord(v))
        await asyncio.sleep(0.02)
    await settle(lambda: route.forwarded + route.dropped == 3)
    assert seen == [10.0, 10.6]


async def test_missing_pointer_dropped_then_next_forwarded(env):
    tags, conns, routes = env
    route = await routes.create({"id": "r", "source": "m1:x", "target": "tag:X", "extract": "/a"})
    await conns.get("m1").write("x", ValueRecord({"b": 1}))
    await conns.get("m1").write("x", ValueRecord({"a": 2}))
    await settle(lambda: route.forwarded == 1)
    assert route.dropped == 1 and "/a" in route.last_error["message"]
    assert tags.get("X").current.value == 2


async def test_min_interval_forwards_latest(env):
    tags, conns, routes = env
    seen = []
    tags.on_value(lambda t, r: seen.append(r.value))
    route = await routes.create({"id": "r", "source": "m1:x", "target": "tag:X", "min_interval_ms": 100})
    for v in (1, 2, 3):
        await conns.get("m1").write("x", ValueRecord(v))
        await asyncio.sleep(0.01)
    await settle(lambda: seen[-1:] == [3], timeout=1)
    assert seen == [1, 3] and route.dropped == 1


async def test_bad_quality_propagates(env):
    tags, conns, routes = env
    await routes.create({"id": "r", "source": "m1:x", "target": "tag:X"})
    await conns.get("m1").write("x", ValueRecord(1.0, quality="bad"))
    await settle(lambda: "X" in tags)
    assert tags.get("X").current.quality.value == "bad"


async def test_target_failure_isolated(env):
    tags, conns, routes = env
    await tags.create({"name": "I", "datatype": "int32"})
    route = await routes.create({"id": "r", "source": "m1:x", "target": "tag:I"})
    await conns.get("m1").write("x", ValueRecord("not a number"))
    await conns.get("m1").write("x", ValueRecord(4))
    await settle(lambda: route.forwarded == 1)
    assert route.dropped == 1 and tags.get("I").current.value == 4


# -- 5.3 origin, echo, lazy tags --------------------------------------------------

async def test_bidirectional_binding_without_echo(env):
    tags, conns, routes = env
    m1 = conns.get("m1")
    await routes.create({"id": "in", "source": "m1:cmd/start", "target": "tag:Start"})
    await settle(lambda: True)
    await m1.write("cmd/start", ValueRecord(True))
    await settle(lambda: "Start" in tags)
    out = await routes.create({"id": "out", "source": "tag:Start", "target": "m1:cmd/start"})
    writes = []
    orig_write = m1.connector.write

    async def spy(addr, val, opts):
        writes.append(val.value)
        await orig_write(addr, val, opts)

    m1.connector.write = spy
    await m1.write("cmd/start", ValueRecord(False))  # simulated inbound message
    writes.clear()
    await asyncio.sleep(0.1)
    assert tags.get("Start").current.value is False
    assert writes == []  # not published back

    tags.write("Start", ValueRecord(True, origin="api"))
    await settle(lambda: out.forwarded == 1)
    assert writes == [True]


async def test_wildcard_fan_in_with_template(env):
    tags, conns, routes = env
    await routes.create({"id": "r", "source": "w1:plant/+/speed", "target": "tag:Speed"})
    w1 = conns.get("w1")
    await w1.write("plant/l1/speed", ValueRecord(1))
    await w1.write("plant/l2.x/speed", ValueRecord(2))
    await settle(lambda: "Speed/l1" in tags and "Speed/l2_x" in tags)
    assert tags.get("Speed/l1").origin == "route:r"


async def test_tag_to_connector_on_api_write(env):
    tags, conns, routes = env
    await tags.create({"name": "Out", "datatype": "double"})
    await routes.create({"id": "r", "source": "tag:Out", "target": "m1:out"})
    tags.write("Out", ValueRecord(7.5))
    await settle(lambda: "out" in conns.get("m1").connector.store)
    assert conns.get("m1").connector.store["out"].value == 7.5
