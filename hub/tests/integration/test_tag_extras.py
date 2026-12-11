"""EURange properties and history inserts on projected tags (used by the Sparkplug bridge)."""

from __future__ import annotations

from datetime import UTC, datetime, timedelta

import pytest
from asyncua import ua

from opcua_hub.values import ValueRecord

from .test_local_projection import eventually, hub  # noqa: F401 - fixture

pytestmark = pytest.mark.integration


async def test_eu_range_property(hub):  # noqa: F811
    tags, local, client, ns = hub
    await tags.create({"name": "Ranged", "datatype": "double", "unit": "rpm",
                       "eu_range": {"low": 0, "high": 3000}})

    async def check():
        node = client.get_node(ua.NodeId("Ranged", ns))
        props = {(await p.read_browse_name()).Name: p for p in await node.get_properties()}
        assert {"EngineeringUnits", "EURange"} <= set(props)
        rng = await props["EURange"].read_value()
        assert (rng.Low, rng.High) == (0.0, 3000.0)
    await eventually(check, 5)


async def test_history_insert(hub):  # noqa: F811
    tags, local, client, ns = hub
    tag = await tags.create({"name": "Hist", "datatype": "double", "value": 1.0})
    await local.flush()
    past = datetime.now(UTC) - timedelta(minutes=5)
    await local.history_insert(tag, [ValueRecord(42.0, source_ts=past)])
    recs = await local.history(tag, None, None, 100)
    assert any(r.value == 42.0 and abs((r.source_ts - past).total_seconds()) < 1 for r in recs)
    assert tag.current.value == 1.0


async def test_history_write_is_hub_only(hub):  # noqa: F811
    tags, local, client, ns = hub
    await tags.create({"name": "Hist2", "datatype": "double", "value": 1.0})
    await local.flush()
    node = client.get_node(ua.NodeId("Hist2", ns))
    level = await node.read_attribute(ua.AttributeIds.UserAccessLevel)
    assert not level.Value.Value & ua.AccessLevel.HistoryWrite.mask
