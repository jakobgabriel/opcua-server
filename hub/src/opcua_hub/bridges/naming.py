"""Shared name mapping for bridges (spec ``bridges/common``, design D4).

Templates are expanded first, then each segment is sanitised for the target,
then collisions are resolved deterministically: among items that map to the
same name, the one whose source name sorts first keeps it and the others get
``_2``, ``_3``, ... in source-name order.
"""

from __future__ import annotations

import fnmatch
import re
from collections.abc import Callable, Iterable
from dataclasses import dataclass

_PLACEHOLDER = re.compile(r"\{([a-z_]+)\}")
_TAG_BAD = re.compile(r"[^A-Za-z0-9_-]")


def expand(template: str, values: dict[str, str | None]) -> list[str]:
    """Expand ``{placeholder}`` in ``template`` and split into non-empty ``/`` segments.

    A placeholder whose value is ``None`` or empty drops its segment (e.g. ``{device}``
    for node-level Sparkplug metrics). Unknown placeholders raise ``KeyError``.
    """
    def sub(m: re.Match[str]) -> str:
        key = m.group(1)
        if key not in values:
            raise KeyError(key)
        return values[key] or ""

    return [s for s in _PLACEHOLDER.sub(sub, template).split("/") if s != ""]


def placeholders(template: str) -> set[str]:
    return set(_PLACEHOLDER.findall(template))


def mqtt_segment(seg: str) -> str:
    return seg.replace("+", "_").replace("#", "_").replace("\x00", "_")


def sparkplug_segment(seg: str) -> str:
    return seg.replace("/", "_").replace("+", "_").replace("#", "_")


def tag_segment(seg: str) -> str:
    return _TAG_BAD.sub("_", seg) or "_"


SANITIZERS: dict[str, Callable[[str], str]] = {
    "mqtt": mqtt_segment,
    "sparkplug": sparkplug_segment,
    "tag": tag_segment,
}


def glob_match(patterns: Iterable[str] | None, name: str) -> bool:
    """``fnmatch``-style match where ``*`` also crosses ``/`` (simple and predictable)."""
    return any(fnmatch.fnmatchcase(name, p) for p in (patterns or ()))


def selected(name: str, include: list[str] | None, exclude: list[str] | None) -> bool:
    if include and not glob_match(include, name):
        return False
    return not glob_match(exclude, name)


@dataclass
class Mapped:
    name: str  # sanitised, '/'-joined, with collision suffix
    display: list[str]  # original segments (for OPC UA BrowseName/DisplayName)


class NameMapper:
    """Assigns target names to source names; stable across rescans and restarts."""

    def __init__(self, sanitize: str, remembered: dict[str, str] | None = None,
                 changed: Callable[[], None] | None = None):
        self.sanitize = SANITIZERS[sanitize]
        #: source -> name assigned in an earlier run (persisted by the hub), so that
        #: collision suffixes do not depend on the order items show up after a restart.
        self.remembered = remembered if remembered is not None else {}
        self._changed = changed or (lambda: None)
        self._by_source: dict[str, Mapped] = {}
        self._taken: dict[str, str] = {}  # target name -> source name
        #: ``(source, name)`` of every collision resolved so far.
        self.collisions: list[tuple[str, str]] = []

    def get(self, source: str) -> Mapped | None:
        return self._by_source.get(source)

    def assign_all(self, items: dict[str, list[str]]) -> dict[str, Mapped]:
        """Assign names for several sources at once, in source-name order."""
        return {src: self.assign(src, items[src]) for src in sorted(items)}

    def assign(self, source: str, segments: list[str]) -> Mapped:
        if source in self._by_source:
            return self._by_source[source]
        clean = [self.sanitize(s) for s in segments if s != ""]
        base = "/".join(clean)
        prev = self.remembered.get(source)
        if prev is not None and prev not in self._taken and (prev == base or prev.startswith(base + "_")):
            name = prev
        else:
            name = base
            n = 2
            # names remembered for other sources stay reserved for them
            reserved = {v for k, v in self.remembered.items() if k != source}
            while name in self._taken or name in reserved:
                name = f"{base}_{n}"
                n += 1
        if name != base:
            self.collisions.append((source, name))
        m = Mapped(name, [s for s in segments if s != ""])
        self._by_source[source] = m
        self._taken[name] = source
        if self.remembered.get(source) != name and name != base:
            self.remembered[source] = name
            self._changed()
        return m

    def release(self, source: str) -> None:
        m = self._by_source.pop(source, None)
        if m is not None:
            self._taken.pop(m.name, None)
        if self.remembered.pop(source, None) is not None:
            self._changed()
