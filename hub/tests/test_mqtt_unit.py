from __future__ import annotations

import json

import pytest

from opcua_ramp_hub.connectors.base import DeliveryError
from opcua_ramp_hub.connectors.mqtt import check_topic, decode, encode, wildcard_parts
from opcua_ramp_hub.values import ValueRecord, parse_ts


@pytest.mark.parametrize("topic,wild,ok", [
    ("plant/l1/speed", False, True),
    ("plant/+/speed", True, True),
    ("plant/#", True, True),
    ("plant/#", False, False),
    ("plant/+/speed", False, False),
    ("plant/a+/x", True, False),
    ("plant/#/x", True, False),
    ("", True, False),
])
def test_check_topic(topic, wild, ok):
    assert (check_topic(topic, wild) is None) is ok


def test_wildcard_parts():
    assert wildcard_parts("plant/+/speed", "plant/l1/speed") == ["l1"]
    assert wildcard_parts("plant/+/speed", "plant/l1/temp") is None
    assert wildcard_parts("plant/#", "plant/l1/a/b") == ["l1", "a", "b"]
    assert wildcard_parts("plant/#", "plant") == []
    assert wildcard_parts("+/x", "$SYS/x") is None
    assert wildcard_parts("plant/+", "plant/a/b") is None


def test_decode_formats():
    assert decode(b"7", "json").value == 7
    rec = decode(b'{"value": 7, "quality": "uncertain", "timestamp": "2026-12-11T10:00:00Z"}', "json")
    assert rec.value == 7 and rec.quality == "uncertain" and rec.source_ts == parse_ts("2026-12-11T10:00:00Z")
    assert decode(b'{"a": 1}', "json").value == {"a": 1}
    assert decode(b"abc", "raw").value == "abc"
    for bad in (b"abc", b'{"value": 1, "quality": "meh"}', b'{"value": 1, "timestamp": "x"}'):
        with pytest.raises(DeliveryError):
            decode(bad, "json")


def test_encode():
    rec = ValueRecord(1.5, source_ts=parse_ts("2026-12-11T10:00:00Z"))
    assert json.loads(encode(rec, "json")) == {"value": 1.5, "quality": "good", "timestamp": "2026-12-11T10:00:00.000Z"}
    assert encode(ValueRecord("on"), "raw") == b"on"
    assert encode(ValueRecord({"a": 1}), "raw") == b'{"a": 1}'
