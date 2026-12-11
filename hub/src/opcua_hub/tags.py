"""Tag registry: named, typed data points; the hub's single internal data model."""

from __future__ import annotations

import base64
import bisect
import json
import math
import re
import uuid
from collections.abc import Awaitable, Callable
from dataclasses import dataclass, field
from datetime import datetime
from typing import Any, Protocol

from .errors import HubError, already_exists, not_found
from .values import Quality, ValueRecord, format_ts, parse_ts, utcnow

NAME_RE = re.compile(r"^[A-Za-z0-9_-]+(/[A-Za-z0-9_-]+)*$")
MAX_NAME = 255

INT_RANGES = {
    "int8": (-(2**7), 2**7 - 1),
    "int16": (-(2**15), 2**15 - 1),
    "int32": (-(2**31), 2**31 - 1),
    "int64": (-(2**63), 2**63 - 1),
    "uint8": (0, 2**8 - 1),
    "uint16": (0, 2**16 - 1),
    "uint32": (0, 2**32 - 1),
    "uint64": (0, 2**64 - 1),
}
SCALAR_TYPES = (
    ["bool"] + list(INT_RANGES) + ["float", "double", "string", "datetime", "guid", "bytes", "json"]
)
ACCESS = ("read", "readwrite")


def is_valid_datatype(dt: str) -> bool:
    base = dt[:-2] if dt.endswith("[]") else dt
    return base in SCALAR_TYPES


def validate_name(name: Any) -> str:
    if not isinstance(name, str) or len(name) > MAX_NAME or not NAME_RE.match(name):
        raise HubError(
            "invalid_name",
            "tag names are '/'-separated segments of [A-Za-z0-9_-], at most 255 characters",
            422,
            [{"pointer": "/name", "message": "invalid tag name"}],
        )
    return name


class _Mismatch(Exception):
    pass


def _to_int(v: Any, dt: str) -> int:
    if isinstance(v, bool):
        raise _Mismatch
    if isinstance(v, int):
        out = v
    elif isinstance(v, float):
        if not math.isfinite(v) or not v.is_integer():
            raise _Mismatch
        out = int(v)
    elif isinstance(v, str):
        try:
            out = int(v.strip(), 10)
        except ValueError:
            try:
                f = float(v)
            except ValueError:
                raise _Mismatch from None
            if not math.isfinite(f) or not f.is_integer():
                raise _Mismatch from None
            out = int(f)
    else:
        raise _Mismatch
    lo, hi = INT_RANGES[dt]
    if not lo <= out <= hi:
        raise _Mismatch
    return out


def _to_float(v: Any) -> float:
    if isinstance(v, bool):
        raise _Mismatch
    if isinstance(v, (int, float)):
        return float(v)
    if isinstance(v, str):
        try:
            return float(v.strip())
        except ValueError:
            raise _Mismatch from None
    raise _Mismatch


def _coerce_scalar(v: Any, dt: str) -> Any:
    if dt == "json":
        return v
    if dt == "bool":
        if isinstance(v, bool):
            return v
        if isinstance(v, int) and v in (0, 1):
            return bool(v)
        if isinstance(v, str) and v.strip().lower() in ("true", "false", "1", "0"):
            return v.strip().lower() in ("true", "1")
        raise _Mismatch
    if dt in INT_RANGES:
        return _to_int(v, dt)
    if dt in ("float", "double"):
        return _to_float(v)
    if dt == "string":
        if isinstance(v, str):
            return v
        if isinstance(v, (bool, int, float)):
            return json.dumps(v)
        raise _Mismatch
    if dt == "datetime":
        d = parse_ts(v)
        if d is None:
            raise _Mismatch
        return format_ts(d)
    if dt == "guid":
        try:
            return str(uuid.UUID(str(v)))
        except ValueError:
            raise _Mismatch from None
    if dt == "bytes":
        if not isinstance(v, str):
            raise _Mismatch
        try:
            base64.b64decode(v, validate=True)
        except ValueError:
            raise _Mismatch from None
        return v
    raise _Mismatch


def coerce(value: Any, datatype: str) -> Any:
    """Convert ``value`` to ``datatype`` or raise ``type_mismatch``. ``None`` is always allowed."""
    if value is None:
        return None
    try:
        if datatype.endswith("[]"):
            if not isinstance(value, list):
                raise _Mismatch
            return [_coerce_scalar(x, datatype[:-2]) for x in value]
        return _coerce_scalar(value, datatype)
    except _Mismatch:
        raise HubError(
            "type_mismatch", f"value {value!r:.80} cannot be converted to {datatype}", 422
        ) from None


def infer_datatype(value: Any) -> str:
    if isinstance(value, bool):
        return "bool"
    if isinstance(value, int):
        return "int64"
    if isinstance(value, float):
        return "double"
    if isinstance(value, str):
        return "string"
    return "json"


@dataclass
class Tag:
    name: str
    datatype: str
    access: str = "readwrite"
    unit: str | None = None
    description: str | None = None
    display_path: list[str] | None = None
    eu_range: dict[str, float] | None = None  # {"low": .., "high": ..} -> EURange property
    origin: str = "api"
    current: ValueRecord = field(default_factory=lambda: ValueRecord(None, Quality.UNCERTAIN))
    created: datetime = field(default_factory=utcnow)

    def meta_json(self) -> dict[str, Any]:
        return {
            "name": self.name,
            "datatype": self.datatype,
            "access": self.access,
            "unit": self.unit,
            "description": self.description,
            "display_path": self.display_path,
            "eu_range": self.eu_range,
            "origin": self.origin,
        }

    def to_json(self) -> dict[str, Any]:
        return {**self.meta_json(), **self.current.to_json()}

    def spec(self) -> dict[str, Any]:
        """The fields needed to recreate this tag (for persistence)."""
        return {k: v for k, v in self.meta_json().items() if v is not None and k != "origin"}


class TagListener(Protocol):
    async def tag_created(self, tag: Tag) -> None: ...
    async def tag_deleted(self, tag: Tag) -> None: ...
    def tag_value(self, tag: Tag, record: ValueRecord) -> None: ...


ValueCallback = Callable[[Tag, ValueRecord], None]


class TagRegistry:
    def __init__(self) -> None:
        self._tags: dict[str, Tag] = {}
        self._listeners: list[TagListener] = []
        self._value_callbacks: list[ValueCallback] = []
        #: Optional check run before a tag is deleted (e.g. "a route uses it").
        self.before_delete: Callable[[Tag], Awaitable[None]] | None = None

    def add_listener(self, listener: TagListener) -> None:
        self._listeners.append(listener)

    def on_value(self, cb: ValueCallback) -> None:
        self._value_callbacks.append(cb)

    def __contains__(self, name: str) -> bool:
        return name in self._tags

    def __len__(self) -> int:
        return len(self._tags)

    def get(self, name: str) -> Tag:
        try:
            return self._tags[name]
        except KeyError:
            raise not_found(f"tag '{name}'") from None

    def find(self, name: str) -> Tag | None:
        return self._tags.get(name)

    def all(self) -> list[Tag]:
        return [self._tags[k] for k in sorted(self._tags)]

    @staticmethod
    def build(spec: dict[str, Any], origin: str = "api") -> Tag:
        name = validate_name(spec.get("name"))
        dt = spec.get("datatype")
        if not isinstance(dt, str) or not is_valid_datatype(dt):
            raise HubError("invalid_datatype", f"unknown datatype {dt!r}", 422,
                           [{"pointer": "/datatype", "message": "unknown datatype"}])
        access = spec.get("access", "readwrite")
        if access not in ACCESS:
            raise HubError("invalid_config", "access must be read or readwrite", 422,
                           [{"pointer": "/access", "message": "must be read or readwrite"}])
        dp = spec.get("display_path")
        if dp is not None and (
            not isinstance(dp, list) or len(dp) != name.count("/") + 1 or not all(isinstance(x, str) and x for x in dp)
        ):
            raise HubError("invalid_config", "display_path needs one non-empty name per segment", 422,
                           [{"pointer": "/display_path", "message": "one entry per name segment"}])
        eur = spec.get("eu_range")
        if eur is not None and not (
            isinstance(eur, dict) and set(eur) == {"low", "high"}
            and all(isinstance(eur[k], (int, float)) and not isinstance(eur[k], bool) for k in eur)
        ):
            raise HubError("invalid_config", "eu_range is {\"low\": number, \"high\": number}", 422,
                           [{"pointer": "/eu_range", "message": "needs numeric low and high"}])
        return Tag(name=name, datatype=dt, access=access, unit=spec.get("unit"),
                   description=spec.get("description"), display_path=dp,
                   eu_range={"low": float(eur["low"]), "high": float(eur["high"])} if eur else None,
                   origin=origin)

    async def create(self, spec: dict[str, Any], origin: str = "api") -> Tag:
        tag = self.build(spec, origin)
        if tag.name in self._tags:
            raise already_exists(f"tag '{tag.name}'")
        if "value" in spec:
            tag.current = ValueRecord(coerce(spec["value"], tag.datatype)).stamped()
        self._tags[tag.name] = tag
        for lst in self._listeners:
            await lst.tag_created(tag)
        return tag

    async def replace(self, name: str, spec: dict[str, Any]) -> Tag:
        """Update metadata; a datatype change keeps the value only if it converts."""
        old = self.get(name)
        new = self.build({**spec, "name": name}, old.origin)
        try:
            new.current = old.current.with_value(coerce(old.current.value, new.datatype))
        except HubError:
            new.current = ValueRecord(None, Quality.UNCERTAIN).stamped()
        for lst in self._listeners:
            await lst.tag_deleted(old)
        self._tags[name] = new
        for lst in self._listeners:
            await lst.tag_created(new)
        return new

    async def delete(self, name: str) -> None:
        tag = self.get(name)
        if self.before_delete:
            await self.before_delete(tag)
        del self._tags[name]
        for lst in self._listeners:
            await lst.tag_deleted(tag)

    def write(self, name: str, record: ValueRecord, *, notify_origin: bool = True) -> Tag:
        """Store a new value (coerced to the tag datatype) and notify listeners."""
        tag = self.get(name)
        value = coerce(record.value, tag.datatype)
        rec = record.with_value(value)
        if rec.server_ts is None:
            rec = rec.stamped()
        tag.current = rec
        for lst in self._listeners:
            lst.tag_value(tag, rec)
        for cb in self._value_callbacks:
            cb(tag, rec)
        return tag


def paginate(keys: list[str], limit: int, cursor: str | None, prefix: str | None) -> tuple[list[str], str | None]:
    """Keyset pagination over sorted keys. The cursor is the last key, base64url-encoded."""
    if limit < 1 or limit > 1000:
        raise HubError("invalid_request", "limit must be between 1 and 1000", 422,
                       [{"pointer": "/limit", "message": "1..1000"}])
    if prefix:
        keys = [k for k in keys if k.startswith(prefix)]
    start = 0
    if cursor:
        try:
            after = base64.urlsafe_b64decode(cursor.encode()).decode()
        except ValueError:
            raise HubError("invalid_request", "bad cursor", 422) from None
        start = bisect.bisect_right(keys, after)
    page = keys[start:start + limit]
    more = start + limit < len(keys)
    nxt = base64.urlsafe_b64encode(page[-1].encode()).decode() if more and page else None
    return page, nxt
