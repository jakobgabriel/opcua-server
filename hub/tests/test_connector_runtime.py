from __future__ import annotations

import asyncio
from importlib.metadata import EntryPoint

import pytest

from opcua_ramp_hub.connectors import registry as registry_mod
from opcua_ramp_hub.connectors.registry import KindRegistry
from opcua_ramp_hub.connectors.runtime import ConnectorManager, State
from opcua_ramp_hub.errors import HubError
from opcua_ramp_hub.events import EventBus
from opcua_ramp_hub.values import Quality, ValueRecord, parse_ts

from .memory_kind import MemoryConnector


async def wait_state(inst, state, timeout=3.0):
    deadline = asyncio.get_running_loop().time() + timeout
    while inst.state != state:
        if asyncio.get_running_loop().time() > deadline:
            raise AssertionError(f"state {inst.state} != {state}")
        await asyncio.sleep(0.01)


@pytest.fixture
def kinds():
    k = KindRegistry()
    k.register(MemoryConnector)
    MemoryConnector.starts = 0
    return k


@pytest.fixture
async def mgr(kinds):
    m = ConnectorManager(kinds, EventBus())
    yield m
    await m.stop_all()


FAST = {"reconnect": {"initial_ms": 10, "max_ms": 20, "jitter": 0}}


# -- 3.1 values ---------------------------------------------------------------

def test_value_record_defaults_source_ts_to_server_ts():
    rec = ValueRecord(1).stamped()
    assert rec.quality is Quality.GOOD
    assert rec.source_ts == rec.server_ts
    j = rec.to_json()
    assert j["source_ts"].endswith("Z") and j["quality"] == "good"


def test_value_record_keeps_source_ts_and_coerces_quality():
    ts = parse_ts("2026-12-11T10:00:00Z")
    rec = ValueRecord(7, quality="bad", source_ts=ts, status_detail="BadCommunicationError").stamped()
    assert rec.quality is Quality.BAD
    assert rec.to_json()["source_ts"] == "2026-12-11T10:00:00.000Z"
    assert rec.to_json()["status_detail"] == "BadCommunicationError"


def test_parse_ts_epoch_ms_and_seconds():
    assert parse_ts(1_765_447_200_000) == parse_ts(1_765_447_200)


# -- 3.2 registry ---------------------------------------------------------------

def test_entry_point_kind_is_discovered(monkeypatch):
    ep = EntryPoint(name="memory", value="tests.memory_kind:MemoryConnector", group=registry_mod.ENTRY_POINT_GROUP)
    monkeypatch.setattr(registry_mod, "entry_points", lambda group: [ep] if group == ep.group else [])
    k = KindRegistry()
    k.load_entry_points()
    desc = k.describe(k.get("memory"))
    assert desc["capabilities"] == ["read", "subscribe", "write"]
    assert "reconnect" in desc["config_schema"]["properties"]


def test_unknown_kind(kinds):
    with pytest.raises(HubError) as exc:
        kinds.get("modbus")
    assert exc.value.code == "unknown_connector_kind" and exc.value.status == 422


# -- 3.3 validation and secrets -------------------------------------------------

async def test_invalid_config_reports_pointer(mgr):
    with pytest.raises(HubError) as exc:
        await mgr.create({"id": "m1", "kind": "memory", "config": {"fail_times": -1}})
    assert exc.value.code == "invalid_config"
    assert exc.value.errors[0]["pointer"] == "/config/fail_times"


async def test_invalid_id(mgr):
    with pytest.raises(HubError) as exc:
        await mgr.create({"id": "Bad Id", "kind": "memory"})
    assert exc.value.code == "invalid_config"


async def test_duplicate_id(mgr):
    await mgr.create({"id": "m1", "kind": "memory"}, start=False)
    with pytest.raises(HubError) as exc:
        await mgr.create({"id": "m1", "kind": "memory"})
    assert exc.value.code == "already_exists" and exc.value.status == 409


async def test_secret_masked_and_kept(mgr):
    await mgr.create({"id": "m1", "kind": "memory", "config": {"token": "s3cret"}}, start=False)
    assert mgr.get("m1").to_json()["config"]["token"] == "***"
    await mgr.replace("m1", {"enabled": False, "config": {"token": "***", "initial": {}}})
    assert mgr.get("m1").config["token"] == "s3cret"


# -- 3.4 lifecycle --------------------------------------------------------------

async def test_enabled_connector_starts_and_stop_releases(mgr):
    inst = await mgr.create({"id": "m1", "kind": "memory", "config": {"initial": {"a": 1}}})
    await wait_state(inst, State.RUNNING)
    assert (await inst.read(["a"]))[0].value == 1
    await mgr.set_enabled("m1", False)
    assert inst.state == State.STOPPED and inst.connector is None


async def test_transient_failure_reconnects(mgr):
    inst = await mgr.create({"id": "m1", "kind": "memory", "config": {"fail": "transient", "fail_times": 2, **FAST}})
    await wait_state(inst, State.RUNNING)
    assert MemoryConnector.starts == 3
    assert inst.last_error["message"] == "configured to fail"


async def test_permanent_failure_does_not_retry(mgr):
    inst = await mgr.create({"id": "m1", "kind": "memory", "config": {"fail": "permanent", **FAST}})
    await wait_state(inst, State.FAILED)
    await asyncio.sleep(0.1)
    assert MemoryConnector.starts == 1


async def test_lost_connection_reconnects_and_restores_subscriptions(mgr):
    inst = await mgr.create({"id": "m1", "kind": "memory", "config": FAST})
    await wait_state(inst, State.RUNNING)
    got = []
    await inst.subscribe("x", {}, lambda a, r: got.append(r.value))
    inst.connector.lose_connection()
    await wait_state(inst, State.RECONNECTING)
    await wait_state(inst, State.RUNNING)
    await inst.write("x", ValueRecord(5))
    assert got == [5]
    st = inst.status()
    assert st["values_in"] == 1 and st["values_out"] == 1


async def test_config_update_restarts_and_keeps_subscriptions(mgr):
    inst = await mgr.create({"id": "m1", "kind": "memory", "config": FAST})
    await wait_state(inst, State.RUNNING)
    got = []
    await inst.subscribe("x", {}, lambda a, r: got.append(r.value))
    await mgr.patch("m1", {"config": {"initial": {"y": 2}}})
    await wait_state(inst, State.RUNNING)
    await inst.write("x", ValueRecord(9))
    assert got == [9]
    assert (await inst.read(["y"]))[0].value == 2


async def test_capability_check(mgr):
    inst = await mgr.create({"id": "m1", "kind": "memory"})
    await wait_state(inst, State.RUNNING)
    with pytest.raises(HubError) as exc:
        await inst.browse(None)
    assert exc.value.code == "capability_not_supported" and exc.value.status == 409


async def test_state_changes_are_published(kinds):
    bus = EventBus()
    q = bus.subscribe()
    m = ConnectorManager(kinds, bus)
    inst = await m.create({"id": "m1", "kind": "memory"})
    await wait_state(inst, State.RUNNING)
    states = []
    while not q.empty():
        states.append(q.get_nowait()["data"]["state"])
    assert states == ["starting", "running"]
    await m.stop_all()


def test_builtin_kinds_load_from_entry_points():
    from opcua_ramp_hub.connectors.registry import KindRegistry

    reg = KindRegistry()
    reg.load_entry_points()
    assert {"opcua", "mqtt", "rest"} <= {k.kind for k in reg.all()}
    for kind in ("opcua", "mqtt", "rest"):
        desc = reg.describe(reg.get(kind))
        assert desc["config_schema"]["type"] == "object" and desc["address_syntax"]
