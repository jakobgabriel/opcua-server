"""Bridge framework: configs, name mapping, runtime and write-back (bridges/common)."""

from __future__ import annotations

import asyncio
from typing import Any, ClassVar

import pytest

from opcua_hub.bridges.base import Bridge, BridgeState, Item
from opcua_hub.bridges.manager import BridgeManager
from opcua_hub.bridges.naming import NameMapper, expand, selected
from opcua_hub.connectors.registry import KindRegistry
from opcua_hub.errors import HubError
from opcua_hub.hub import Hub
from opcua_hub.values import Quality, ValueRecord

from .memory_kind import MemoryConnector
from .test_api import client, make_cfg

# -- name mapping (task 1.2) ---------------------------------------------------------------------

def test_mqtt_name_keeps_spaces_and_replaces_wildcards():
    m = NameMapper("mqtt")
    assert m.assign("a", expand("{prefix}/{path}", {"prefix": "plant", "path": "Line 1/Temp#1"})).name \
        == "plant/Line 1/Temp_1"


def test_sparkplug_control_metric_as_tag():
    m = NameMapper("tag")
    mapped = m.assign("G/E/Node Control/Rebirth", ["Sparkplug", "G", "E", "Node Control", "Rebirth"])
    assert mapped.name == "Sparkplug/G/E/Node_Control/Rebirth"
    assert mapped.display == ["Sparkplug", "G", "E", "Node Control", "Rebirth"]


def test_empty_placeholder_drops_segment():
    assert expand("{root}/{group}/{node}/{device}/{metric}",
                  {"root": "S", "group": "G", "node": "E", "device": None, "metric": "M/x"}) == ["S", "G", "E", "M", "x"]


def test_collision_suffix_is_deterministic_and_survives_restart():
    store: dict[str, str] = {}
    m = NameMapper("tag", store)
    names = m.assign_all({"a/b c": ["b c"], "a/b_c": ["b_c"], "a/b#c": ["b#c"]})
    assert {k: v.name for k, v in names.items()} == {"a/b c": "b_c", "a/b#c": "b_c_2", "a/b_c": "b_c_3"}
    assert m.collisions == [("a/b#c", "b_c_2"), ("a/b_c", "b_c_3")]
    # after a restart the items show up in another order: each keeps its name
    m2 = NameMapper("tag", dict(store))
    assert m2.assign("a/b_c", ["b_c"]).name == "b_c_3"
    assert m2.assign("a/b#c", ["b#c"]).name == "b_c_2"
    assert m2.assign("a/b c", ["b c"]).name == "b_c"


def test_release_frees_name():
    m = NameMapper("tag")
    m.assign("x", ["a"])
    m.assign("y", ["a"])
    m.release("x")
    assert m.assign("z", ["a"]).name == "a"


def test_include_exclude():
    assert selected("Demo/Sine", None, ["*Random*"])
    assert not selected("Demo/Random", None, ["*Random*"])
    assert not selected("Other/Sine", ["Demo/*"], None)


# -- hub with a dummy bridge type ---------------------------------------------------------------

class DummyBridge(Bridge):
    """Items are whatever ``found`` holds; values and writes are recorded."""

    type: ClassVar[str] = "opcua-to-mqtt"  # reuses that type's schema
    source_kinds: ClassVar[tuple[str, ...]] = ("memory",)
    target_kinds: ClassVar[tuple[str, ...]] = ("memory",)
    owns_tags: ClassVar[bool] = True
    scans: ClassVar[bool] = True
    found: ClassVar[dict[str, Any]] = {}
    fail_writes: ClassVar[bool] = False
    instances: ClassVar[list[DummyBridge]] = []

    def __init__(self, *a: Any, **kw: Any):
        super().__init__(*a, **kw)
        self.sent: list[tuple[str, Any]] = []
        self.delivered: list[tuple[str, Any]] = []
        DummyBridge.instances.append(self)

    async def scan(self):
        return dict(self.found)

    async def add_item(self, key, spec):
        mapped = self.mapper.assign(key, ["Dummy", *key.split("/")])
        tag = await self.ensure_tag(mapped.name, {"datatype": "double",
                                                  "access": "readwrite" if self.write_allowed(key) else "read"})
        return Item(key, tag.name)

    async def remove_item(self, item):
        if self.hub.tags.find(item.target):
            await self.hub.tags.delete(item.target)

    async def mark_missing(self, item):
        self.mark_tag(item.target, Quality.BAD, "BadNodeIdUnknown")

    async def forward(self, item, rec):
        self.sent.append((item.key, rec.value))
        self.write_tag(item.target, rec)

    async def deliver_write(self, item, rec):
        if self.fail_writes:
            raise HubError("target_offline", "target is down", 503)
        self.delivered.append((item.key, rec.value))


def kinds() -> KindRegistry:
    k = KindRegistry()
    k.register(MemoryConnector)
    return k


SPEC = {"id": "b1", "type": "opcua-to-mqtt",
        "source": {"connector": "m1", "roots": ["i=85"]}, "target": {"connector": "m1"}}


@pytest.fixture
async def hub(monkeypatch):
    monkeypatch.setattr(BridgeManager, "__init__", _patched_init)
    DummyBridge.found = {}
    DummyBridge.fail_writes = False
    DummyBridge.instances = []
    h = Hub(make_cfg(), kinds=kinds(), connect_local=False)
    await h.start()
    await h.connectors.create({"id": "m1", "kind": "memory", "config": {}})
    yield h
    await h.stop()


_orig_init = BridgeManager.__init__


def _patched_init(self, hub):
    _orig_init(self, hub)
    self.types = {**self.types, "opcua-to-mqtt": DummyBridge}


async def until(cond, timeout=3.0):
    for _ in range(int(timeout / 0.01)):
        if cond():
            return
        await asyncio.sleep(0.01)
    raise AssertionError("condition not met")


async def test_items_added_limited_and_removed_after_grace(hub):
    DummyBridge.found = {"a": 1, "b": 2, "c": 3}
    b = await hub.create_bridge({**SPEC, "options": {"max_items": 2, "remove_grace_s": 0.2}})
    await until(lambda: len(b.items) == 2)
    assert set(b.items) == {"a", "b"} and b.items_skipped == 1
    await until(lambda: b.state == BridgeState.DEGRADED)
    assert b.warnings[0]["code"] == "max_items"
    assert hub.tags.get("Dummy/a").origin == "bridge:b1"

    DummyBridge.found = {"b": 2, "c": 3}
    b.request_resync()
    await until(lambda: hub.tags.get("Dummy/a").current.quality == Quality.BAD)
    await until(lambda: "a" not in b.items and hub.tags.find("Dummy/a") is None)
    await until(lambda: "c" in b.items)  # room again
    assert b.items_skipped == 0


async def test_item_back_within_grace_is_kept(hub):
    DummyBridge.found = {"a": 1}
    b = await hub.create_bridge({**SPEC, "options": {"remove_grace_s": 30}})
    await until(lambda: "a" in b.items)
    DummyBridge.found = {}
    b.request_resync()
    await until(lambda: b.items["a"].missing_since is not None)
    DummyBridge.found = {"a": 1}
    b.request_resync()
    await until(lambda: b.items["a"].missing_since is None)
    assert hub.tags.find("Dummy/a") is not None


async def test_pipeline_deadband_and_min_interval(hub):
    DummyBridge.found = {"a": 1}
    b = await hub.create_bridge({**SPEC, "options": {"deadband": {"absolute": 1.0}, "min_interval_ms": 100}})
    await until(lambda: "a" in b.items)
    item = b.items["a"]
    b.feed(item, ValueRecord(10.0).stamped())
    await until(lambda: b.sent == [("a", 10.0)])
    b.feed(item, ValueRecord(10.5).stamped())  # inside the deadband
    await asyncio.sleep(0.05)
    for v in (12.0, 13.0, 14.0):  # within min_interval: only the latest goes out, later
        b.feed(item, ValueRecord(v).stamped())
    await asyncio.sleep(0.02)
    assert b.sent == [("a", 10.0)]
    await until(lambda: b.sent == [("a", 10.0), ("a", 14.0)])
    assert b.forwarded == 2


async def test_write_back_allowed_rejected_and_failed(hub):
    DummyBridge.found = {"set/a": 1, "ro/b": 2}
    b = await hub.create_bridge({**SPEC, "options": {"write_back": {"enabled": True, "allow": ["set/*"]}}})
    await until(lambda: len(b.items) == 2)
    b.feed(b.items["set/a"], ValueRecord(1.0).stamped())
    b.feed(b.items["ro/b"], ValueRecord(2.0).stamped())
    await until(lambda: len(b.sent) == 2)
    assert hub.tags.get("Dummy/set/a").access == "readwrite"
    assert hub.tags.get("Dummy/ro/b").access == "read"

    # an OPC UA client write arrives as a tag value with another origin
    hub.tags.write("Dummy/set/a", ValueRecord(5.0, origin="opcua-client"))
    await until(lambda: b.delivered == [("set/a", 5.0)])
    assert b.writes_forwarded == 1

    hub.tags.write("Dummy/ro/b", ValueRecord(9.0, origin="opcua-client"))
    await until(lambda: hub.tags.get("Dummy/ro/b").current.value == 2.0)
    assert b.writes_rejected == 1

    DummyBridge.fail_writes = True
    hub.tags.write("Dummy/set/a", ValueRecord(7.0, origin="opcua-client"))
    await until(lambda: hub.tags.get("Dummy/set/a").current.value == 1.0)  # restored
    assert b.warnings[-1]["code"] == "write_failed"


async def test_managed_tags_and_cascade(hub):
    DummyBridge.found = {"a": 1}
    b = await hub.create_bridge(SPEC)
    await until(lambda: "a" in b.items)
    with pytest.raises(HubError) as ei:
        await hub.delete_tag("Dummy/a")
    assert ei.value.code == "managed_by_bridge" and ei.value.status == 409
    with pytest.raises(HubError) as ei:
        await hub.delete_connector("m1")
    assert ei.value.code == "in_use"
    await hub.delete_bridge("b1")
    assert hub.tags.find("Dummy/a") is None


# -- API (task 1.5) ---------------------------------------------------------------------------------

async def test_api_crud_items_and_resync(hub):
    from opcua_hub.api.app import create_app
    app = create_app(hub, manage_lifecycle=False)
    DummyBridge.found = {"x/1": 1, "x/2": 2, "y/1": 3}
    async with client(app) as c:
        r = await c.post("/api/v1/bridges", json=SPEC)
        assert r.status_code == 201, r.text
        assert r.json()["id"] == "b1"
        await until(lambda: len(DummyBridge.instances[-1].items) == 3)
        r = await c.get("/api/v1/bridges/b1")
        assert r.json()["state"] in ("running", "starting") and r.json()["items"] == 3
        r = await c.get("/api/v1/bridges")
        assert [b["id"] for b in r.json()["items"]] == ["b1"]
        r = await c.get("/api/v1/bridges/b1/items", params={"limit": 2})
        page = r.json()
        assert [i["source"] for i in page["items"]] == ["x/1", "x/2"] and page["next_cursor"]
        r = await c.get("/api/v1/bridges/b1/items", params={"prefix": "y/"})
        assert [i["source"] for i in r.json()["items"]] == ["y/1"]
        assert (await c.post("/api/v1/bridges/b1/resync")).status_code == 202
        assert (await c.post("/api/v1/bridges", json=SPEC)).status_code == 409
        r = await c.delete("/api/v1/tags/Dummy/x/1")
        assert r.status_code == 409 and r.json()["code"] == "managed_by_bridge"
        r = await c.put("/api/v1/bridges/b1", json={**SPEC, "options": {"max_items": 1}})
        assert r.status_code == 200
        await until(lambda: len(DummyBridge.instances[-1].items) == 1)
        assert (await c.delete("/api/v1/bridges/b1")).status_code == 204
        assert (await c.get("/api/v1/bridges/b1")).status_code == 404
        assert hub.tags.find("Dummy/x/1") is None


async def test_api_invalid_bridges(hub):
    from opcua_hub.api.app import create_app
    app = create_app(hub, manage_lifecycle=False)
    async with client(app) as c:
        r = await c.post("/api/v1/bridges", json={**SPEC, "source": {"connector": "nope", "roots": ["i=85"]}})
        assert r.status_code == 422 and r.json()["code"] == "invalid_bridge"
        assert r.json()["errors"][0]["pointer"] == "/source/connector"
        r = await c.post("/api/v1/bridges", json={**SPEC, "options": {"bogus": 1}})
        assert r.status_code == 422 and r.json()["code"] == "invalid_bridge"
        r = await c.post("/api/v1/bridges", json={**SPEC, "type": "teleport"})
        assert r.status_code == 422
        r = await c.post("/api/v1/bridges", json=SPEC, headers={"Authorization": "Bearer v-tok"})
        assert r.status_code == 403


# -- configs of the four bridge types (task 1.1) ------------------------------------------------------

CONNECTORS = [
    {"id": "plc1", "kind": "opcua", "enabled": False, "config": {"endpoint_url": "opc.tcp://127.0.0.1:1"}},
    {"id": "mq", "kind": "mqtt", "enabled": False, "config": {"broker_url": "mqtt://127.0.0.1:1"}},
    {"id": "sph", "kind": "sparkplug", "enabled": False,
     "config": {"broker_url": "mqtt://127.0.0.1:1", "role": "host", "host_id": "hub"}},
    {"id": "spe", "kind": "sparkplug", "enabled": False,
     "config": {"broker_url": "mqtt://127.0.0.1:1", "role": "edge", "group_id": "G", "edge_node_id": "hub"}},
]

VALID = [
    {"id": "o2m", "type": "opcua-to-mqtt", "enabled": False,
     "source": {"connector": "plc1", "roots": ["ns=1;s=Demo"], "exclude": ["*Random*"]},
     "target": {"connector": "mq", "prefix": "acme/plant1"},
     "options": {"deadband": {"percent": 1}, "write_back": {"enabled": True, "allow": ["Demo/Setpoint"]}}},
    {"id": "m2o", "type": "mqtt-to-opcua", "enabled": False,
     "source": {"connector": "mq", "topics": ["acme/#", {"filter": "x/+/y", "extract": "/data/v"}],
                "types": {"*/count": "uint32"}},
     "target": {"root": "UNS"}, "options": {"stale_after_s": 30}},
    {"id": "m2o-map", "type": "mqtt-to-opcua", "enabled": False,
     "source": {"connector": "mq", "topics": ["acme/l1/setpoint"]},
     "target": {"connector": "plc1", "map": {"acme/l1/setpoint": "ns=3;s=Line1.Setpoint"}}},
    {"id": "s2o", "type": "sparkplug-to-opcua", "enabled": False,
     "source": {"connector": "sph", "include": ["Plant1/*"]}, "options": {"include_control": True}},
    {"id": "o2s", "type": "opcua-to-sparkplug", "enabled": False,
     "source": {"connector": "plc1", "roots": ["ns=1;s=Line1", "ns=1;s=Line2"]},
     "target": {"connector": "spe", "devices": [{"device_id": "L1", "include": ["Line1/*"]}]},
     "options": {"batch_ms": 50}},
]

INVALID = [
    ("o2m wrong target kind", {**VALID[0], "target": {"connector": "sph"}}, "/target/connector"),
    ("o2m unknown placeholder", {**VALID[0], "target": {"connector": "mq", "name_template": "{nope}/{path}"}},
     "/target/name_template"),
    ("o2m bad root", {**VALID[0], "source": {"connector": "plc1", "roots": ["not a node id"]}}, "/source/roots/0"),
    ("m2o bad filter", {**VALID[1], "source": {"connector": "mq", "topics": ["a/#/b"]}}, "/source/topics/0"),
    ("m2o map without connector", {**VALID[1], "target": {"map": {"a": "ns=1;s=x"}}}, "/target/connector"),
    ("m2o bad type", {**VALID[1], "source": {"connector": "mq", "topics": ["a"], "types": {"a": "float128"}}}, None),
    ("s2o edge role", {**VALID[3], "source": {"connector": "spe"}}, "/source/connector"),
    ("o2s host role", {**VALID[4], "target": {"connector": "sph"}}, "/target/connector"),
    ("o2s bad devices", {**VALID[4], "target": {"connector": "spe", "devices": "per_moon"}}, None),
    ("missing source", {"id": "x", "type": "opcua-to-mqtt"}, None),
    ("bad id", {**VALID[0], "id": "Bad Id"}, None),
]


@pytest.fixture
async def real_hub():
    k = KindRegistry()
    k.load_entry_points()
    h = Hub(make_cfg(), kinds=k, connect_local=False)
    await h.start()
    for spec in CONNECTORS:
        await h.connectors.create(spec)
    yield h
    await h.stop()


@pytest.mark.parametrize("spec", VALID, ids=[s["id"] for s in VALID])
async def test_valid_bridge_configs(real_hub, spec):
    b = await real_hub.create_bridge(spec)
    assert b.state == BridgeState.STOPPED and b.to_json()["type"] == spec["type"]


@pytest.mark.parametrize(("name", "spec", "pointer"), INVALID, ids=[i[0] for i in INVALID])
async def test_invalid_bridge_configs(real_hub, name, spec, pointer):
    with pytest.raises(HubError) as ei:
        await real_hub.create_bridge(spec)
    assert ei.value.code == "invalid_bridge" and ei.value.status == 422
    if pointer:
        assert any(e["pointer"] == pointer for e in ei.value.errors), ei.value.errors


# -- mqtt-to-opcua payload decoding and types (task 4.2) ------------------------------------------------

from opcua_hub.bridges.mqtt_to_opcua import (  # noqa: E402
    MqttToOpcUa,
    Undecodable,
    decode_payload,
    encode_like,
)
from opcua_hub.tags import coerce, infer_datatype  # noqa: E402


@pytest.mark.parametrize(("payload", "fmt", "extract", "value", "style"), [
    (b"21.5", "auto", None, 21.5, "json"),
    (b"Mixer 1", "auto", None, "Mixer 1", "raw"),
    (b"21.5", "raw", None, "21.5", "raw"),
    (b'{"value": 3, "quality": "uncertain"}', "auto", None, 3, "envelope"),
    (b'{"data": {"v": [1, 2]}}', "json", "/data/v/1", 2, "json"),
    (b'{"a": 1}', "auto", None, {"a": 1}, "json"),
])
def test_decode_payload(payload, fmt, extract, value, style):
    rec, st = decode_payload(payload, fmt, extract)
    assert (rec.value, st) == (value, style)


def test_decode_payload_errors():
    with pytest.raises(Undecodable):
        decode_payload(b"not json", "json", None)
    with pytest.raises(Undecodable):
        decode_payload(b'{"a": 1}', "json", "/b")
    with pytest.raises(Undecodable):
        decode_payload(b"\xff\xfe", "auto", None)
    rec, _ = decode_payload(b'{"value": 1, "quality": "good", "timestamp": "2026-01-02T03:04:05Z"}', "json", None)
    assert rec.source_ts.year == 2026


def test_inference_and_types_map():
    assert [infer_datatype(v) for v in (True, 3, 21.5, "x", {"a": 1}, [1])] == \
        ["bool", "int64", "double", "string", "json", "json"]
    b = MqttToOpcUa.__new__(MqttToOpcUa)
    b.spec = {"source": {"types": {"*/count": "uint32"}}}
    assert b.datatype_for("l1/count", "17") == "uint32" and coerce("17", "uint32") == 17
    assert b.datatype_for("l1/speed", 21.5) == "double"
    with pytest.raises(HubError):
        coerce("n/a", "double")


def test_write_back_payload_follows_item_style():
    assert encode_like(True, "json") == b"true"
    assert encode_like("on", "raw") == b"on"
    assert b'"value": 5' in encode_like(5, "envelope")


# -- docs/bridges.md examples validate (task 1.6) -----------------------------------------------------------

def test_docs_examples_validate():
    import json
    import re
    from pathlib import Path

    from opcua_hub.bridges.manager import bridge_schema
    from opcua_hub.schema_util import validate

    text = (Path(__file__).resolve().parents[2] / "docs" / "bridges.md").read_text(encoding="utf-8")
    examples = re.findall(r"<!-- example: ([\w-]+) -->\s*```json\n(.*?)```", text, re.S)
    assert {n for n, _ in examples} >= {"opcua-to-mqtt", "mqtt-to-opcua", "mqtt-to-opcua-map",
                                        "sparkplug-to-opcua", "opcua-to-sparkplug"}
    for name, body in examples:
        assert validate(json.loads(body), bridge_schema()) == [], name


def test_example_bridge_configs_validate():
    """examples/bridges/*.json (task 9.2): one per direction, each valid; ci/e2e_hub.py starts them."""
    import json
    from pathlib import Path

    from opcua_hub.bridges.manager import bridge_schema
    from opcua_hub.schema_util import validate

    files = sorted((Path(__file__).resolve().parents[2] / "examples" / "bridges").glob("*.json"))
    specs = [json.loads(f.read_text(encoding="utf-8")) for f in files]
    assert {s["type"] for s in specs} == {"opcua-to-mqtt", "mqtt-to-opcua", "sparkplug-to-opcua", "opcua-to-sparkplug"}
    for f, spec in zip(files, specs, strict=True):
        assert validate(spec, bridge_schema()) == [], f.name
