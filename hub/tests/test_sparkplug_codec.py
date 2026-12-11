"""Sparkplug B encoding: every datatype, arrays, DataSet, Template, topics, quality, config."""

from __future__ import annotations

import pytest

from opcua_hub.connectors.sparkplug import Address, SparkplugConnector, address_match, codec
from opcua_hub.connectors.sparkplug.codec import OutMetric
from opcua_hub.values import Quality

ROUND_TRIP = [
    ("Int8", -5), ("Int8", 127), ("Int16", -300), ("Int32", -70000), ("Int32", 2_000_000_000),
    ("Int64", -(2**40)), ("UInt8", 255), ("UInt16", 65535), ("UInt32", 4_000_000_000),
    ("UInt64", 2**63 + 5), ("Float", 1.5), ("Double", -2.25), ("Boolean", True), ("Boolean", False),
    ("String", "héllo"), ("Text", "long text"), ("DateTime", "2026-01-02T03:04:05.678Z"),
    ("UUID", "12345678-1234-5678-1234-567812345678"), ("Bytes", "AAEC/w=="),
    ("Int8Array", [-1, 0, 1]), ("Int16Array", [-300, 300]), ("Int32Array", [-1, 2**31 - 1]),
    ("Int64Array", [-(2**40), 7]), ("UInt8Array", [0, 255]), ("UInt16Array", [1, 65535]),
    ("UInt32Array", [4_000_000_000]), ("UInt64Array", [2**64 - 1]), ("FloatArray", [0.5, -1.5]),
    ("DoubleArray", [1e300, -0.125]), ("BooleanArray", [True, False, True, True, False, False, False, False, True]),
    ("StringArray", ["a", "", "c"]),
    ("DateTimeArray", ["2026-01-02T03:04:05.000Z", "2026-01-02T03:04:06.000Z"]),
]


@pytest.mark.parametrize("sp_type,value", ROUND_TRIP)
def test_round_trip(sp_type, value):
    raw = codec.encode_payload([OutMetric("m", sp_type, value, alias=3)], seq=7)
    p = codec.decode_payload(raw)
    assert p.seq == 7
    (m,) = p.metrics
    assert (m.name, m.alias, m.datatype) == ("m", 3, sp_type)
    assert m.value == value


def test_null_is_uncertain():
    p = codec.decode_payload(codec.encode_payload([OutMetric("m", "Double", None)]))
    rec = p.metrics[0].record()
    assert rec.value is None and rec.quality == Quality.UNCERTAIN


def test_dataset_round_trip():
    ds = {"columns": ["a", "b"], "types": ["Int32", "String"], "rows": [[-1, "x"], [2, "y"]]}
    p = codec.decode_payload(codec.encode_payload([OutMetric("ds", "DataSet", ds)]))
    assert p.metrics[0].value == ds


def test_template_becomes_json():
    """Spec: a Template metric with members a: Int32 and b: String is delivered as json {a, b}."""
    pl = codec.pb.Payload()
    m = pl.metrics.add()
    m.name = "T"
    m.datatype = codec.type_code("Template")
    a = m.template_value.metrics.add()
    a.name, a.datatype, a.int_value = "a", codec.type_code("Int32"), 2**32 - 4
    b = m.template_value.metrics.add()
    b.name, b.datatype, b.string_value = "b", codec.type_code("String"), "hi"
    p = codec.decode_payload(pl.SerializeToString())
    assert p.metrics[0].value == {"a": -4, "b": "hi"}
    assert codec.tag_datatype("Template") == "json"


def test_data_by_alias_uses_birth_type():
    raw = codec.encode_payload([OutMetric(None, "Int16", -2, alias=9, with_type=False)])
    p = codec.decode_payload(raw, known_types={9: "Int16"})
    assert p.metrics[0].value == -2 and p.metrics[0].name is None


def test_signed_ints_from_other_encoders():
    # Int8 -1 wrapped at 8 bits (some encoders) and at 32 bits (Tahu)
    for raw in (255, 2**32 - 1):
        pl = codec.pb.Payload()
        m = pl.metrics.add()
        m.name, m.datatype, m.int_value = "x", codec.type_code("Int8"), raw
        assert codec.decode_payload(pl.SerializeToString()).metrics[0].value == -1


@pytest.mark.parametrize("q,expected", [(192, Quality.GOOD), (500, Quality.UNCERTAIN), (0, Quality.BAD),
                                        (None, Quality.GOOD)])
def test_quality_property(q, expected):
    props = {} if q is None else {"Quality": q}
    raw = codec.encode_payload([OutMetric("m", "Double", 1.0, properties=props)])
    assert codec.decode_payload(raw).metrics[0].record().quality == expected


def test_properties_round_trip():
    props = {"engUnit": "rpm", "engLow": 0, "engHigh": 1500.5, "readOnly": True, "nested": {"k": "v"}}
    raw = codec.encode_payload([OutMetric("m", "Double", 1.0, properties=props)])
    assert codec.decode_payload(raw).metrics[0].properties == props


def test_mapping_table_is_lossless():
    assert codec.tag_datatype("Int8") == "int8" and codec.tag_datatype("UInt64") == "uint64"
    assert codec.tag_datatype("Text") == "string" and codec.tag_datatype("UUID") == "guid"
    assert codec.tag_datatype("DateTimeArray") == "datetime[]"
    assert codec.tag_datatype("File") is None
    for sp, tag in codec.SPARKPLUG_TO_TAG.items():
        if sp in ("Text", "Template", "DataSet"):
            continue
        assert codec.sparkplug_type(tag) == (sp, False)
    assert codec.sparkplug_type("json") == ("String", True)


@pytest.mark.parametrize("topic,expected", [
    ("spBv1.0/G1/DDATA/E1/D1", codec.Topic("DDATA", "G1", "E1", "D1")),
    ("spBv1.0/G1/NBIRTH/E1", codec.Topic("NBIRTH", "G1", "E1")),
    ("spBv1.0/STATE/scada", codec.Topic("STATE", host_id="scada")),
    ("spBv1.0/G1/DDATA/E1", None),
    ("spBv1.0/G1/NDATA/E1/D1", None),
    ("spBv1.0/G1/FOO/E1", None),
    ("other/G1/NBIRTH/E1", None),
])
def test_topics(topic, expected):
    assert codec.parse_topic(topic) == expected
    if expected:
        assert str(expected) == topic


def test_addresses():
    a = Address.parse("G1/E1/D1:Motor/Speed")
    assert (a.group, a.node, a.device, a.metric) == ("G1", "E1", "D1", "Motor/Speed")
    assert Address.parse("G1/E1:Temp").device is None
    assert address_match(Address.parse("+/E1/+:Motor/#"), a)
    assert not address_match(Address.parse("G1/E1:Motor/#"), a)  # node-level pattern
    conn = SparkplugConnector.__new__(SparkplugConnector)
    assert conn.wildcard_parts("G1/+/D1:#", "G1/E1/D1:Motor/Speed") == ["E1", "Motor", "Speed"]


@pytest.mark.parametrize("cfg,pointer", [
    ({"role": "edge", "group_id": "G"}, "/edge_node_id"),
    ({"role": "host"}, "/host_id"),
    ({"role": "both", "host_id": "h", "group_id": "G", "edge_node_id": "E/1"}, "/edge_node_id"),
])
def test_invalid_config(cfg, pointer):
    errs = SparkplugConnector.check_config({"broker_url": "mqtt://b", **cfg})
    assert pointer in [e["pointer"] for e in errs]


def test_doc_mapping_table_matches_code():
    """docs/sparkplug.md carries the table generated from the code (task 5.5)."""
    from pathlib import Path
    doc = (Path(__file__).resolve().parents[2] / "docs" / "sparkplug.md").read_text()
    for sp, tag in codec.mapping_table():
        assert f"| {sp} | {tag} |" in doc, sp
