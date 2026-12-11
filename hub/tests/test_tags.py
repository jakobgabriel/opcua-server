from __future__ import annotations

import pytest

from opcua_ramp_hub.errors import HubError
from opcua_ramp_hub.tags import TagRegistry, coerce, paginate
from opcua_ramp_hub.values import ValueRecord


async def test_create_tag_starts_uncertain_null():
    reg = TagRegistry()
    tag = await reg.create({"name": "Line1/Speed", "datatype": "double", "unit": "m/min"})
    j = tag.to_json()
    assert j["value"] is None and j["quality"] == "uncertain" and j["unit"] == "m/min"


@pytest.mark.parametrize("name", ["Line1//Speed", "/a", "a/", "a b", "ä", "x" * 256, ""])
async def test_bad_names(name):
    with pytest.raises(HubError) as exc:
        await TagRegistry().create({"name": name, "datatype": "double"})
    assert exc.value.code == "invalid_name"


async def test_unknown_datatype():
    with pytest.raises(HubError) as exc:
        await TagRegistry().create({"name": "a", "datatype": "decimal"})
    assert exc.value.code == "invalid_datatype"


async def test_numeric_string_coerced_and_mismatch_keeps_value():
    reg = TagRegistry()
    await reg.create({"name": "d", "datatype": "double"})
    await reg.create({"name": "i", "datatype": "int32"})
    assert reg.write("d", ValueRecord("12.5")).current.value == 12.5
    reg.write("i", ValueRecord(3))
    with pytest.raises(HubError) as exc:
        reg.write("i", ValueRecord("abc"))
    assert exc.value.code == "type_mismatch" and exc.value.status == 422
    assert reg.get("i").current.value == 3


@pytest.mark.parametrize(
    ("dt", "value", "expected"),
    [
        ("int32", 4.0, 4),
        ("int16", "7", 7),
        ("uint8", 255, 255),
        ("float", 3, 3.0),
        ("bool", "true", True),
        ("bool", 0, False),
        ("string", 5, "5"),
        ("int16[]", [1, "2", 3.0], [1, 2, 3]),
        ("guid", "12345678-1234-5678-1234-567812345678", "12345678-1234-5678-1234-567812345678"),
        ("datetime", 1765447200000, "2025-12-11T10:00:00.000Z"),
        ("json", {"a": [1]}, {"a": [1]}),
        ("bytes", "AAE=", "AAE="),
    ],
)
def test_coercions(dt, value, expected):
    assert coerce(value, dt) == expected


@pytest.mark.parametrize(
    ("dt", "value"),
    [("int32", 4.5), ("uint8", 256), ("int8", -129), ("int32", True), ("bool", 2), ("double", "x"),
     ("int16[]", 5), ("guid", "nope"), ("bytes", "@@"), ("string", {"a": 1})],
)
def test_rejections(dt, value):
    with pytest.raises(HubError):
        coerce(value, dt)


def test_paginate_three_pages():
    keys = sorted(f"t{i:03d}" for i in range(250))
    p1, c1 = paginate(keys, 100, None, None)
    p2, c2 = paginate(keys, 100, c1, None)
    p3, c3 = paginate(keys, 100, c2, None)
    assert len(p1) == 100 and c1 and len(p2) == 100 and c2 and len(p3) == 50 and c3 is None
    assert p3[-1] == "t249"
