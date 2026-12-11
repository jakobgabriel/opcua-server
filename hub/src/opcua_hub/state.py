"""Persistence of API-made changes (design D7).

The state file holds what the startup config does not: objects created
through the API, config objects edited through the API, and config objects
deleted through the API. Writes are atomic (temp file + rename) and debounced.
"""

from __future__ import annotations

import asyncio
import contextlib
import json
import logging
import os
import tempfile
from collections.abc import Callable
from pathlib import Path
from typing import Any

log = logging.getLogger(__name__)

KINDS = ("connectors", "tags", "routes", "bridges")


def empty_state() -> dict[str, Any]:
    return {"version": 1, **{k: [] for k in KINDS}, "deleted": {k: [] for k in KINDS}, "extra": {}}


def load_state(path: str | None) -> dict[str, Any]:
    if not path or not os.path.exists(path):
        return empty_state()
    try:
        data = json.loads(Path(path).read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        log.error("cannot read state file %s: %s; starting from config only", path, exc)
        return empty_state()
    out = empty_state()
    for k in KINDS:
        out[k] = list(data.get(k) or [])
        out["deleted"][k] = list((data.get("deleted") or {}).get(k) or [])
    out["extra"] = dict(data.get("extra") or {})
    return out


def write_atomic(path: str, data: dict[str, Any]) -> None:
    p = Path(path)
    p.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(prefix=".state-", dir=str(p.parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            json.dump(data, f, indent=2, sort_keys=True)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, p)
    except BaseException:
        with contextlib.suppress(OSError):
            os.unlink(tmp)
        raise


def merge(config_items: list[dict[str, Any]], state_items: list[dict[str, Any]], deleted: list[str],
          key: str) -> list[tuple[dict[str, Any], str]]:
    """Combine config objects with the state file; returns ``(spec, origin)`` pairs."""
    overrides = {s[key]: s for s in state_items if key in s}
    out: list[tuple[dict[str, Any], str]] = []
    seen = set()
    for item in config_items:
        k = item.get(key)
        if k in deleted:
            continue
        seen.add(k)
        out.append((overrides.get(k, item), "config"))
    for s in state_items:
        if s.get(key) not in seen:
            out.append((s, "api"))
    return out


class StateStore:
    """Debounced writer; ``snapshot`` is called to build the document."""

    def __init__(self, path: str | None, enabled: bool, snapshot: Callable[[], dict[str, Any]], debounce: float = 1.0):
        self.path = path
        self.enabled = enabled and bool(path)
        self.snapshot = snapshot
        self.debounce = debounce
        self._task: asyncio.Task[None] | None = None

    def changed(self) -> None:
        if not self.enabled or (self._task and not self._task.done()):
            return
        self._task = asyncio.create_task(self._later())

    async def _later(self) -> None:
        await asyncio.sleep(self.debounce)
        self.save()

    def save(self) -> None:
        if not self.enabled:
            return
        try:
            write_atomic(self.path, self.snapshot())
        except OSError as exc:
            log.error("cannot write state file %s: %s", self.path, exc)

    async def flush(self) -> None:
        if self._task and not self._task.done():
            self._task.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await self._task
            self.save()
