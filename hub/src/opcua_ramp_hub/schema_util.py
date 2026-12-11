"""JSON Schema helpers: validation with JSON-pointer errors and secret masking."""

from __future__ import annotations

import copy
from typing import Any

import jsonschema

MASK = "***"


def _pointer(parts: list[Any]) -> str:
    return "".join("/" + str(p).replace("~", "~0").replace("/", "~1") for p in parts)


def validate(instance: Any, schema: dict[str, Any], prefix: str = "") -> list[dict[str, str]]:
    """Return every violation as ``{"pointer", "message"}``; empty when valid."""
    validator = jsonschema.Draft202012Validator(schema)
    out: list[dict[str, str]] = []
    for err in sorted(validator.iter_errors(instance), key=lambda e: list(e.absolute_path)):
        path = list(err.absolute_path)
        if err.validator == "required" and isinstance(err.instance, dict):
            missing = [k for k in err.validator_value if k not in err.instance]
            for k in missing:
                out.append({"pointer": prefix + _pointer(path + [k]), "message": f"'{k}' is required"})
            continue
        out.append({"pointer": prefix + _pointer(path), "message": err.message})
    return out


def _secret_paths(schema: dict[str, Any]) -> dict[str, Any]:
    """Tree of secret keys: ``{key: True}`` for a secret leaf, ``{key: {...}}`` for nested."""
    tree: dict[str, Any] = {}
    branches = [schema] + list(schema.get("oneOf", [])) + list(schema.get("anyOf", [])) + list(schema.get("allOf", []))
    for b in branches:
        for key, sub in (b.get("properties") or {}).items():
            if not isinstance(sub, dict):
                continue
            if sub.get("x-secret"):
                tree[key] = True
            elif sub.get("type") == "object" or "properties" in sub or "oneOf" in sub:
                nested = _secret_paths(sub)
                if nested:
                    existing = tree.get(key)
                    if isinstance(existing, dict):
                        existing.update(nested)
                    elif existing is None:
                        tree[key] = nested
    return tree


def mask_secrets(config: dict[str, Any], schema: dict[str, Any]) -> dict[str, Any]:
    out = copy.deepcopy(config)

    def walk(obj: Any, tree: dict[str, Any]) -> None:
        if not isinstance(obj, dict):
            return
        for key, sub in tree.items():
            if key not in obj:
                continue
            if sub is True:
                if obj[key] not in (None, ""):
                    obj[key] = MASK
            else:
                walk(obj[key], sub)

    walk(out, _secret_paths(schema))
    return out


def merge_secrets(new: dict[str, Any], old: dict[str, Any], schema: dict[str, Any]) -> dict[str, Any]:
    """Replace ``"***"`` in ``new`` by the stored secret from ``old``."""
    out = copy.deepcopy(new)

    def walk(n: Any, o: Any, tree: dict[str, Any]) -> None:
        if not isinstance(n, dict):
            return
        for key, sub in tree.items():
            if key not in n:
                continue
            if sub is True:
                if n[key] == MASK and isinstance(o, dict) and key in o:
                    n[key] = o[key]
            else:
                walk(n[key], o.get(key) if isinstance(o, dict) else None, sub)

    walk(out, old, _secret_paths(schema))
    return out


def secret_values(config: dict[str, Any], schema: dict[str, Any]) -> list[str]:
    """All secret strings in ``config`` (used to scrub log messages)."""
    found: list[str] = []

    def walk(obj: Any, tree: dict[str, Any]) -> None:
        if not isinstance(obj, dict):
            return
        for key, sub in tree.items():
            if key not in obj:
                continue
            if sub is True:
                if isinstance(obj[key], str) and obj[key]:
                    found.append(obj[key])
            else:
                walk(obj[key], sub)

    walk(config, _secret_paths(schema))
    return found
