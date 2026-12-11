"""The protocol-neutral value shape every connector, tag and route exchanges."""

from __future__ import annotations

from dataclasses import dataclass, replace
from datetime import UTC, datetime
from enum import StrEnum
from typing import Any


class Quality(StrEnum):
    GOOD = "good"
    UNCERTAIN = "uncertain"
    BAD = "bad"


class Capability(StrEnum):
    READ = "read"
    WRITE = "write"
    SUBSCRIBE = "subscribe"
    PUBLISH = "publish"
    BROWSE = "browse"
    INBOUND = "inbound"
    CALL = "call"
    EVENTS = "events"
    HISTORY = "history"


def utcnow() -> datetime:
    return datetime.now(UTC)


def parse_ts(v: Any) -> datetime | None:
    """Accept RFC 3339 strings, epoch seconds/milliseconds, or datetimes."""
    if v is None:
        return None
    if isinstance(v, datetime):
        return v if v.tzinfo else v.replace(tzinfo=UTC)
    if isinstance(v, (int, float)) and not isinstance(v, bool):
        secs = v / 1000.0 if v > 1e11 else float(v)
        return datetime.fromtimestamp(secs, UTC)
    if isinstance(v, str):
        try:
            d = datetime.fromisoformat(v.replace("Z", "+00:00"))
        except ValueError:
            return None
        return d if d.tzinfo else d.replace(tzinfo=UTC)
    return None


def format_ts(d: datetime | None) -> str | None:
    if d is None:
        return None
    return d.astimezone(UTC).isoformat(timespec="milliseconds").replace("+00:00", "Z")


@dataclass(slots=True)
class ValueRecord:
    """One value with quality and timestamps.

    ``origin`` names where the value entered the hub (a connector address such as
    ``broker1:plant/speed``, ``api`` or ``opcua-client``); routing uses it to
    avoid echoing a value back to its source.
    """

    value: Any
    quality: Quality = Quality.GOOD
    source_ts: datetime | None = None
    server_ts: datetime | None = None
    status_detail: str | None = None
    origin: str | None = None

    def __post_init__(self) -> None:
        if not isinstance(self.quality, Quality):
            self.quality = Quality(self.quality)

    def stamped(self) -> ValueRecord:
        """Return a copy with ``server_ts`` set to now and ``source_ts`` defaulted to it."""
        now = utcnow()
        return replace(self, server_ts=now, source_ts=self.source_ts or now)

    def with_value(self, value: Any) -> ValueRecord:
        return replace(self, value=value)

    def with_origin(self, origin: str | None) -> ValueRecord:
        return replace(self, origin=origin)

    def to_json(self) -> dict[str, Any]:
        out: dict[str, Any] = {
            "value": self.value,
            "quality": self.quality.value,
            "source_ts": format_ts(self.source_ts),
            "server_ts": format_ts(self.server_ts),
        }
        if self.status_detail:
            out["status_detail"] = self.status_detail
        return out


def json_pointer(doc: Any, pointer: str) -> Any:
    """Resolve an RFC 6901 pointer; raises ``KeyError`` when it does not exist."""
    if pointer in ("", "/"):
        return doc
    if not pointer.startswith("/"):
        raise KeyError(pointer)
    cur = doc
    for part in pointer[1:].split("/"):
        part = part.replace("~1", "/").replace("~0", "~")
        if isinstance(cur, dict) and part in cur:
            cur = cur[part]
        elif isinstance(cur, list) and part.isdigit() and int(part) < len(cur):
            cur = cur[int(part)]
        else:
            raise KeyError(pointer)
    return cur


def record_from_json(doc: Any) -> ValueRecord:
    """A received JSON document as a value.

    An object with a ``value`` key is an envelope: its ``quality`` and
    ``timestamp`` keys are used when present. Anything else is the value itself.
    Raises ``ValueError`` for an unknown quality or an unreadable timestamp.
    """
    if isinstance(doc, dict) and "value" in doc:
        quality = doc.get("quality", Quality.GOOD)
        if quality not in Quality.__members__.values():
            raise ValueError(f"unknown quality {quality!r}")
        ts = doc.get("timestamp")
        source_ts = parse_ts(ts) if ts is not None else None
        if ts is not None and source_ts is None:
            raise ValueError(f"timestamp {ts!r} is not RFC 3339 or epoch")
        return ValueRecord(doc["value"], quality, source_ts=source_ts)
    return ValueRecord(doc)
