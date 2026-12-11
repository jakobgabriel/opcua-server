"""Registry of connector kinds, discovered through Python entry points."""

from __future__ import annotations

import logging
from importlib.metadata import entry_points
from typing import Any

from ..errors import HubError
from .base import Connector

ENTRY_POINT_GROUP = "opcua_ramp_hub.connectors"

log = logging.getLogger(__name__)

#: Settings the runtime adds to every kind's config schema.
COMMON_CONFIG_PROPERTIES: dict[str, Any] = {
    "reconnect": {
        "type": "object",
        "additionalProperties": False,
        "properties": {
            "initial_ms": {"type": "integer", "minimum": 10, "default": 1000},
            "factor": {"type": "number", "minimum": 1, "default": 2},
            "max_ms": {"type": "integer", "minimum": 10, "default": 60000},
            "jitter": {"type": "number", "minimum": 0, "maximum": 1, "default": 0.2},
        },
    }
}


def full_config_schema(kind: type[Connector]) -> dict[str, Any]:
    schema = dict(kind.config_schema)
    props = dict(schema.get("properties", {}))
    for k, v in COMMON_CONFIG_PROPERTIES.items():
        props.setdefault(k, v)
    schema["properties"] = props
    schema.setdefault("type", "object")
    return schema


class KindRegistry:
    def __init__(self) -> None:
        self._kinds: dict[str, type[Connector]] = {}

    def register(self, cls: type[Connector]) -> None:
        kind = getattr(cls, "kind", None)
        if not kind or kind != kind.lower():
            raise ValueError(f"connector class {cls!r} needs a lowercase 'kind'")
        self._kinds[kind] = cls

    def load_entry_points(self) -> None:
        for ep in entry_points(group=ENTRY_POINT_GROUP):
            try:
                cls = ep.load()
            except Exception as exc:  # noqa: BLE001 - a broken plugin must not stop the hub
                log.error("cannot load connector kind %s (%s): %s", ep.name, ep.value, exc)
                continue
            if ep.name != getattr(cls, "kind", None):
                log.warning("entry point %s names class with kind %r", ep.name, getattr(cls, "kind", None))
            self.register(cls)

    def get(self, kind: str) -> type[Connector]:
        try:
            return self._kinds[kind]
        except KeyError:
            raise HubError(
                "unknown_connector_kind", f"no connector kind '{kind}' is registered", 422
            ) from None

    def all(self) -> list[type[Connector]]:
        return [self._kinds[k] for k in sorted(self._kinds)]

    def describe(self, cls: type[Connector]) -> dict[str, Any]:
        return {
            "id": cls.kind,
            "title": cls.title,
            "version": cls.version,
            "capabilities": sorted(c.value for c in cls.capabilities),
            "address_syntax": cls.address_syntax,
            "config_schema": full_config_schema(cls),
        }
