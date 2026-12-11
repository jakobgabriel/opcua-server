"""Error type shared by every hub layer; the API renders it as RFC 9457 problem+json."""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any


@dataclass
class HubError(Exception):
    """A failure with a machine-readable ``code`` and the HTTP status the API should use."""

    code: str
    message: str
    status: int = 400
    errors: list[dict[str, str]] = field(default_factory=list)
    extra: dict[str, Any] = field(default_factory=dict)

    def __str__(self) -> str:  # pragma: no cover - trivial
        return f"{self.code}: {self.message}"


def not_found(what: str) -> HubError:
    return HubError("not_found", f"{what} not found", 404)


def already_exists(what: str) -> HubError:
    return HubError("already_exists", f"{what} already exists", 409)
