"""Sparkplug B 3.0 encoding: topics, datatypes, metric values, properties and quality.

The datatype table is the single source for both directions (spec
``connectors/sparkplug``, "Datatype mapping"); ``docs/sparkplug.md`` is generated from it.
"""

from __future__ import annotations

import base64
import json
import struct
import uuid
from dataclasses import dataclass, field
from datetime import UTC, datetime
from typing import Any

from ...values import Quality, ValueRecord, format_ts, parse_ts
from . import sparkplug_b_pb2 as pb

NAMESPACE = "spBv1.0"
MESSAGE_TYPES = ("NBIRTH", "NDEATH", "DBIRTH", "DDEATH", "NDATA", "DDATA", "NCMD", "DCMD")
REBIRTH_METRIC = "Node Control/Rebirth"
BDSEQ_METRIC = "bdSeq"

# -- datatypes ------------------------------------------------------------------------

#: Sparkplug datatype name -> tag datatype. Arrays map to arrays of the element type.
SPARKPLUG_TO_TAG: dict[str, str] = {
    "Int8": "int8", "Int16": "int16", "Int32": "int32", "Int64": "int64",
    "UInt8": "uint8", "UInt16": "uint16", "UInt32": "uint32", "UInt64": "uint64",
    "Float": "float", "Double": "double", "Boolean": "bool",
    "String": "string", "Text": "string", "DateTime": "datetime", "UUID": "guid",
    "Bytes": "bytes", "DataSet": "json", "Template": "json",
    "Int8Array": "int8[]", "Int16Array": "int16[]", "Int32Array": "int32[]", "Int64Array": "int64[]",
    "UInt8Array": "uint8[]", "UInt16Array": "uint16[]", "UInt32Array": "uint32[]",
    "UInt64Array": "uint64[]", "FloatArray": "float[]", "DoubleArray": "double[]",
    "BooleanArray": "bool[]", "StringArray": "string[]", "DateTimeArray": "datetime[]",
}

#: Tag datatype -> Sparkplug datatype name (inverse; ``string`` -> ``String``).
TAG_TO_SPARKPLUG: dict[str, str] = {}
for _sp, _tag in SPARKPLUG_TO_TAG.items():
    if _tag not in TAG_TO_SPARKPLUG and _sp not in ("Text", "Template"):
        TAG_TO_SPARKPLUG[_tag] = _sp

UNSUPPORTED = ("File", "PropertySet", "PropertySetList", "Unknown")

INT_BITS = {"Int8": 8, "Int16": 16, "Int32": 32, "Int64": 64,
            "UInt8": 8, "UInt16": 16, "UInt32": 32, "UInt64": 64}
ARRAY_FORMATS = {"Int8Array": "b", "Int16Array": "h", "Int32Array": "i", "Int64Array": "q",
                 "UInt8Array": "B", "UInt16Array": "H", "UInt32Array": "I", "UInt64Array": "Q",
                 "FloatArray": "f", "DoubleArray": "d", "DateTimeArray": "q"}


def type_name(code: int) -> str:
    try:
        return pb.DataType.Name(code)
    except ValueError:
        return "Unknown"


def type_code(name: str) -> int:
    return pb.DataType.Value(name)


def tag_datatype(sp_type: str) -> str | None:
    """The tag datatype for a Sparkplug datatype, or ``None`` when unsupported (File, ...)."""
    return SPARKPLUG_TO_TAG.get(sp_type)


def sparkplug_type(tag_dt: str) -> tuple[str, bool]:
    """The Sparkplug datatype for a tag datatype, and whether it is a lossy JSON fallback."""
    if tag_dt in TAG_TO_SPARKPLUG and tag_dt != "json":
        return TAG_TO_SPARKPLUG[tag_dt], False
    return "String", True


def mapping_table() -> list[tuple[str, str]]:
    """(Sparkplug datatype, tag datatype) rows in enum order, for the docs."""
    rows = []
    for code in sorted(pb.DataType.values()):
        name = pb.DataType.Name(code)
        rows.append((name, SPARKPLUG_TO_TAG.get(name, "ignored (warning)")))
    return rows


# -- metric values ---------------------------------------------------------------------

def _ms(d: datetime) -> int:
    return int(d.timestamp() * 1000)


def from_ms(ms: int | None) -> datetime | None:
    if not ms:
        return None
    return datetime.fromtimestamp(ms / 1000, UTC)


def _signed(v: int, bits: int) -> int:
    """Signed ints travel in unsigned fields; accept both 2^bits and 2^32/2^64 wrapping."""
    if bits == 64:
        return v - 2 ** 64 if v >= 2 ** 63 else v
    if v >= 2 ** 31:  # sign-extended into the 32-bit field (Tahu)
        return v - 2 ** 32
    if v >= 2 ** (bits - 1):  # wrapped at the type's own width
        return v - 2 ** bits
    return v


def _unsigned(v: int, bits: int) -> int:
    if v < 0:
        return v + (2 ** 64 if bits == 64 else 2 ** 32)
    return v


def _decode_array(sp_type: str, raw: bytes) -> list[Any]:
    if sp_type == "BooleanArray":
        if len(raw) < 4:
            return []
        (count,) = struct.unpack_from("<I", raw)
        bits = raw[4:]
        return [bool(bits[i // 8] & (0x80 >> (i % 8))) for i in range(count)]
    if sp_type == "StringArray":
        parts = raw.split(b"\x00")
        if parts and parts[-1] == b"":
            parts.pop()
        return [p.decode("utf-8") for p in parts]
    fmt = ARRAY_FORMATS[sp_type]
    size = struct.calcsize(fmt)
    vals = list(struct.unpack(f"<{len(raw) // size}{fmt}", raw[: len(raw) - len(raw) % size]))
    if sp_type == "DateTimeArray":
        return [format_ts(from_ms(v)) for v in vals]
    return vals


def _encode_array(sp_type: str, values: list[Any]) -> bytes:
    if sp_type == "BooleanArray":
        out = bytearray(struct.pack("<I", len(values)))
        out.extend(b"\x00" * ((len(values) + 7) // 8))
        for i, v in enumerate(values):
            if v:
                out[4 + i // 8] |= 0x80 >> (i % 8)
        return bytes(out)
    if sp_type == "StringArray":
        return b"".join(str(v).encode("utf-8") + b"\x00" for v in values)
    if sp_type == "DateTimeArray":
        values = [_ms(parse_ts(v)) for v in values]
    return struct.pack(f"<{len(values)}{ARRAY_FORMATS[sp_type]}", *values)


def _dataset_to_json(ds: pb.Payload.DataSet) -> dict[str, Any]:
    types = [type_name(t) for t in ds.types]
    rows = []
    for row in ds.rows:
        out = []
        for t, el in zip(types, row.elements, strict=False):
            which = el.WhichOneof("value")
            v = getattr(el, which) if which else None
            if t in INT_BITS and isinstance(v, int) and not t.startswith("U"):
                v = _signed(v, INT_BITS[t])
            elif t == "DateTime" and isinstance(v, int):
                v = format_ts(from_ms(v))
            out.append(v)
        rows.append(out)
    return {"columns": list(ds.columns), "types": types, "rows": rows}


def _json_to_dataset(doc: Any, ds: pb.Payload.DataSet) -> None:
    if not isinstance(doc, dict) or not isinstance(doc.get("columns"), list):
        raise ValueError("a DataSet value is {columns, types, rows}")
    cols = doc["columns"]
    types = doc.get("types") or ["String"] * len(cols)
    ds.num_of_columns = len(cols)
    ds.columns.extend(str(c) for c in cols)
    ds.types.extend(type_code(t) for t in types)
    for r in doc.get("rows") or []:
        row = ds.rows.add()
        for t, v in zip(types, r, strict=False):
            el = row.elements.add()
            if t in INT_BITS:
                field_name = "long_value" if INT_BITS[t] == 64 else "int_value"
                setattr(el, field_name, _unsigned(int(v), INT_BITS[t]))
            elif t == "Float":
                el.float_value = float(v)
            elif t == "Double":
                el.double_value = float(v)
            elif t == "Boolean":
                el.boolean_value = bool(v)
            elif t == "DateTime":
                el.long_value = _ms(parse_ts(v))
            else:
                el.string_value = str(v)


def _template_to_json(t: pb.Payload.Template) -> dict[str, Any]:
    out: dict[str, Any] = {}
    for m in t.metrics:
        out[m.name] = None if m.is_null else decode_value(m)
    return out


def decode_value(m: pb.Payload.Metric, sp_type: str | None = None) -> Any:
    """The value of a metric as a tag value (JSON-compatible)."""
    sp_type = sp_type or type_name(m.datatype)
    if m.is_null:
        return None
    which = m.WhichOneof("value")
    if which is None:
        return None
    raw = getattr(m, which)
    if sp_type in INT_BITS:
        return raw if sp_type.startswith("U") else _signed(int(raw), INT_BITS[sp_type])
    if sp_type == "DateTime":
        return format_ts(from_ms(int(raw)))
    if sp_type == "UUID":
        try:
            return str(uuid.UUID(str(raw)))
        except ValueError:
            return str(raw)
    if sp_type == "Bytes":
        return base64.b64encode(raw).decode()
    if sp_type in ARRAY_FORMATS or sp_type in ("BooleanArray", "StringArray"):
        return _decode_array(sp_type, raw)
    if sp_type == "DataSet":
        return _dataset_to_json(raw)
    if sp_type == "Template":
        return _template_to_json(raw)
    if sp_type == "Float":
        return float(struct.unpack("<f", struct.pack("<f", raw))[0])
    return raw


def _infer_type(v: Any) -> str:
    if isinstance(v, bool):
        return "Boolean"
    if isinstance(v, int):
        return "Int64"
    if isinstance(v, float):
        return "Double"
    if isinstance(v, dict):
        return "Template"
    return "String"


def encode_value(m: pb.Payload.Metric, sp_type: str, value: Any) -> None:
    """Set the value field of ``m`` for Sparkplug datatype ``sp_type``."""
    m.datatype = type_code(sp_type)
    if value is None:
        m.is_null = True
        return
    if sp_type in INT_BITS:
        bits = INT_BITS[sp_type]
        v = _unsigned(int(value), bits)
        if bits == 64:
            m.long_value = v
        else:
            m.int_value = v
    elif sp_type == "Float":
        m.float_value = float(value)
    elif sp_type == "Double":
        m.double_value = float(value)
    elif sp_type == "Boolean":
        m.boolean_value = bool(value)
    elif sp_type in ("String", "Text"):
        m.string_value = value if isinstance(value, str) else json.dumps(value)
    elif sp_type == "DateTime":
        d = parse_ts(value)
        if d is None:
            raise ValueError(f"{value!r} is not a timestamp")
        m.long_value = _ms(d)
    elif sp_type == "UUID":
        m.string_value = str(uuid.UUID(str(value)))
    elif sp_type == "Bytes":
        m.bytes_value = base64.b64decode(value) if isinstance(value, str) else bytes(value)
    elif sp_type in ARRAY_FORMATS or sp_type in ("BooleanArray", "StringArray"):
        if not isinstance(value, list):
            raise ValueError(f"{sp_type} needs a list")
        m.bytes_value = _encode_array(sp_type, value)
    elif sp_type == "DataSet":
        _json_to_dataset(value, m.dataset_value)
    elif sp_type == "Template":
        if not isinstance(value, dict):
            raise ValueError("a Template value is an object of member values")
        for k, v in value.items():
            sub = m.template_value.metrics.add()
            sub.name = str(k)
            encode_value(sub, _infer_type(v), v)
    else:
        raise ValueError(f"cannot encode Sparkplug datatype {sp_type}")


# -- properties -------------------------------------------------------------------------

def decode_properties(ps: pb.Payload.PropertySet) -> dict[str, Any]:
    out: dict[str, Any] = {}
    for k, pv in zip(ps.keys, ps.values, strict=False):
        if pv.is_null:
            out[k] = None
            continue
        which = pv.WhichOneof("value")
        v = getattr(pv, which) if which else None
        t = type_name(pv.type)
        if which == "propertyset_value":
            v = decode_properties(v)
        elif which == "propertysets_value":
            v = [decode_properties(p) for p in v.propertyset]
        elif t in INT_BITS and isinstance(v, int) and not t.startswith("U"):
            v = _signed(v, INT_BITS[t])
        elif t == "DateTime" and isinstance(v, int):
            v = format_ts(from_ms(v))
        out[k] = v
    return out


def encode_properties(ps: pb.Payload.PropertySet, props: dict[str, Any]) -> None:
    for k, v in props.items():
        ps.keys.append(k)
        pv = ps.values.add()
        if v is None:
            pv.type = type_code("String")
            pv.is_null = True
        elif isinstance(v, bool):
            pv.type = type_code("Boolean")
            pv.boolean_value = v
        elif isinstance(v, int):
            if -(2 ** 31) <= v < 2 ** 31:
                pv.type = type_code("Int32")
                pv.int_value = _unsigned(v, 32)
            else:
                pv.type = type_code("Int64")
                pv.long_value = _unsigned(v, 64)
        elif isinstance(v, float):
            pv.type = type_code("Double")
            pv.double_value = v
        elif isinstance(v, dict):
            pv.type = type_code("PropertySet")
            encode_properties(pv.propertyset_value, v)
        else:
            pv.type = type_code("String")
            pv.string_value = str(v)


def quality_from_properties(props: dict[str, Any], prop_name: str = "Quality") -> Quality:
    q = props.get(prop_name)
    if q is None:
        return Quality.GOOD
    if q == 192:
        return Quality.GOOD
    if q == 500:
        return Quality.UNCERTAIN
    return Quality.BAD


QUALITY_CODES = {Quality.GOOD: 192, Quality.UNCERTAIN: 500, Quality.BAD: 0}


# -- metrics and payloads --------------------------------------------------------------------

@dataclass
class MetricDef:
    """A metric as defined in a BIRTH."""

    name: str
    datatype: str  # Sparkplug datatype name
    alias: int | None = None
    properties: dict[str, Any] = field(default_factory=dict)

    @property
    def tag_datatype(self) -> str | None:
        return tag_datatype(self.datatype)


@dataclass
class MetricValue:
    """One metric of a received payload."""

    name: str | None
    alias: int | None
    datatype: str | None
    value: Any
    timestamp: datetime | None
    is_null: bool = False
    is_historical: bool = False
    is_transient: bool = False
    properties: dict[str, Any] = field(default_factory=dict)
    raw: pb.Payload.Metric | None = None

    def record(self, quality_prop: str = "Quality") -> ValueRecord:
        if self.is_null:
            return ValueRecord(None, Quality.UNCERTAIN, source_ts=self.timestamp)
        return ValueRecord(self.value, quality_from_properties(self.properties, quality_prop),
                           source_ts=self.timestamp)


@dataclass
class Payload:
    timestamp: datetime | None
    seq: int | None
    metrics: list[MetricValue]
    uuid: str | None = None
    body: bytes | None = None


def decode_payload(data: bytes, known_types: dict[int, str] | None = None,
                   known_names: dict[str, str] | None = None) -> Payload:
    """Decode a protobuf payload. Metrics without a datatype (DATA by alias) are decoded
    with the type from ``known_types`` (alias -> type) or ``known_names`` (name -> type)."""
    p = pb.Payload.FromString(data)
    metrics = []
    for m in p.metrics:
        alias = m.alias if m.HasField("alias") else None
        name = m.name if m.HasField("name") else None
        if m.HasField("datatype"):
            sp_type = type_name(m.datatype)
        elif alias is not None and known_types and alias in known_types:
            sp_type = known_types[alias]
        elif name and known_names and name in known_names:
            sp_type = known_names[name]
        else:
            sp_type = None
        props = decode_properties(m.properties) if m.HasField("properties") else {}
        if sp_type is None or sp_type in UNSUPPORTED:
            value = None
        else:
            value = decode_value(m, sp_type)
        metrics.append(MetricValue(
            name=name, alias=alias, datatype=sp_type, value=value,
            timestamp=from_ms(m.timestamp) if m.HasField("timestamp") else None,
            is_null=m.is_null, is_historical=m.is_historical, is_transient=m.is_transient,
            properties=props, raw=m,
        ))
    ts = from_ms(p.timestamp) if p.HasField("timestamp") else None
    for mv in metrics:
        if mv.timestamp is None:
            mv.timestamp = ts
    return Payload(
        timestamp=ts,
        seq=p.seq if p.HasField("seq") else None,
        metrics=metrics,
        uuid=p.uuid if p.HasField("uuid") else None,
        body=p.body if p.HasField("body") else None,
    )


@dataclass
class OutMetric:
    """A metric to encode."""

    name: str | None
    datatype: str
    value: Any
    alias: int | None = None
    timestamp: datetime | None = None
    properties: dict[str, Any] | None = None
    with_type: bool = True
    historical: bool = False


def encode_payload(metrics: list[OutMetric], seq: int | None = None,
                   timestamp: datetime | None = None) -> bytes:
    p = pb.Payload()
    p.timestamp = _ms(timestamp or datetime.now(UTC))
    if seq is not None:
        p.seq = seq
    for om in metrics:
        m = p.metrics.add()
        if om.name is not None:
            m.name = om.name
        if om.alias is not None:
            m.alias = om.alias
        if om.timestamp is not None:
            m.timestamp = _ms(om.timestamp)
        encode_value(m, om.datatype, om.value)
        if not om.with_type:
            m.ClearField("datatype")
        if om.historical:
            m.is_historical = True
        if om.properties:
            encode_properties(m.properties, om.properties)
    return p.SerializeToString()


# -- topics -----------------------------------------------------------------------------------

@dataclass(frozen=True)
class Topic:
    message_type: str  # NBIRTH ... DCMD, or STATE
    group: str | None = None
    node: str | None = None
    device: str | None = None
    host_id: str | None = None

    def __str__(self) -> str:
        if self.message_type == "STATE":
            return f"{NAMESPACE}/STATE/{self.host_id}"
        parts = [NAMESPACE, self.group, self.message_type, self.node]
        if self.device is not None:
            parts.append(self.device)
        return "/".join(parts)


def parse_topic(topic: str) -> Topic | None:
    parts = topic.split("/")
    if len(parts) < 3 or parts[0] != NAMESPACE:
        return None
    if parts[1] == "STATE" and len(parts) == 3:
        return Topic("STATE", host_id=parts[2])
    if len(parts) not in (4, 5) or parts[2] not in MESSAGE_TYPES:
        return None
    device = parts[4] if len(parts) == 5 else None
    if parts[2].startswith("D") and device is None:
        return None
    if parts[2].startswith("N") and device is not None:
        return None
    return Topic(parts[2], group=parts[1], node=parts[3], device=device)


def topic(message_type: str, group: str, node: str, device: str | None = None) -> str:
    return str(Topic(message_type, group, node, device))


def state_topic(host_id: str) -> str:
    return f"{NAMESPACE}/STATE/{host_id}"


def state_payload(online: bool, ts: datetime | None = None) -> bytes:
    return json.dumps({"online": online, "timestamp": _ms(ts or datetime.now(UTC))}).encode()


def check_id(value: str) -> str | None:
    """Why ``value`` is not a valid Sparkplug group/node/device/host id."""
    if not value:
        return "must not be empty"
    if any(c in value for c in "/+#"):
        return "must not contain '/', '+' or '#'"
    return None


def markdown_table() -> str:
    """The datatype table of ``docs/sparkplug.md``: ``python -m opcua_hub.connectors.sparkplug.codec``."""
    lines = ["| Sparkplug datatype | Tag datatype |", "|---|---|"]
    lines += [f"| {sp} | {tag} |" for sp, tag in mapping_table()]
    return "\n".join(lines)


if __name__ == "__main__":
    print(markdown_table())
