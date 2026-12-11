"""Loads the example ``memory`` connector kind from docs/connectors.md.

Tests use exactly the code shown in the documentation, so the docs cannot drift.
"""

from __future__ import annotations

import re
from pathlib import Path

DOC = Path(__file__).resolve().parents[2] / "docs" / "connectors.md"


def load_memory_connector():
    text = DOC.read_text(encoding="utf-8")
    m = re.search(r"<!-- example: memory-connector -->\s*```python\n(.*?)```", text, re.S)
    assert m, "memory connector example missing from docs/connectors.md"
    namespace: dict = {"__name__": "memory_connector_example"}
    exec(compile(m.group(1), str(DOC), "exec"), namespace)  # noqa: S102 - our own docs
    return namespace["MemoryConnector"]


MemoryConnector = load_memory_connector()
