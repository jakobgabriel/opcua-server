from __future__ import annotations

import copy
import importlib.resources as resources
import json
from pathlib import Path
from typing import Any

try:
    import jsonschema
except ImportError:
    jsonschema = None


PROFILES = ("default", "secure", "pubsub-mqtt")


def _read_packaged(name: str) -> str:
    pkg = resources.files("opcua_server.templates")
    return (pkg / name).read_text(encoding="utf-8")


def load_template(profile: str) -> dict[str, Any]:
    if profile not in PROFILES:
        raise ValueError(f"unknown profile '{profile}'; choose from {PROFILES}")
    return json.loads(_read_packaged(f"{profile}.json"))


def load_schema() -> dict[str, Any]:
    candidates = [
        Path(__file__).resolve().parents[3] / "config" / "schema" / "opcua-ramp.schema.json",
        Path("/etc/opcua-ramp/schema/opcua-ramp.schema.json"),
    ]
    for c in candidates:
        if c.exists():
            return json.loads(c.read_text(encoding="utf-8"))
    return {}


def deep_merge(base: dict, override: dict) -> dict:
    out = copy.deepcopy(base)
    for k, v in override.items():
        if isinstance(v, dict) and isinstance(out.get(k), dict):
            out[k] = deep_merge(out[k], v)
        else:
            out[k] = copy.deepcopy(v)
    return out


def apply_cli_overrides(
    cfg: dict[str, Any],
    port: int | None,
    security: list[str] | None,
    users: list[str] | None,
    simulators: list[str] | None,
    nodesets: list[str] | None,
    log_level: str | None,
) -> dict[str, Any]:
    cfg = copy.deepcopy(cfg)

    if port is not None:
        cfg.setdefault("endpoint", {})["port"] = int(port)
    if security:
        cfg.setdefault("security", {})["policies"] = list(security)
    if users:
        pairs = []
        for u in users:
            if ":" not in u:
                raise ValueError(f"user spec '{u}' must be 'user:password'")
            user, _, password = u.partition(":")
            pairs.append({"user": user, "password": password})
        cfg.setdefault("auth", {})["username_password"] = pairs
        cfg["auth"]["anonymous"] = False
    if simulators is not None:
        names = {s.strip().lower() for s in simulators}
        cfg["simulators"] = [s for s in cfg.get("simulators", []) if s["type"] in names]
    if nodesets:
        cfg["nodeset_files"] = list(cfg.get("nodeset_files", [])) + list(nodesets)
    if log_level:
        cfg.setdefault("log", {})["level"] = log_level
    return cfg


def validate(cfg: dict[str, Any]) -> list[str]:
    schema = load_schema()
    if not schema or jsonschema is None:
        return []
    validator = jsonschema.Draft202012Validator(schema)
    return [
        f"{'/'.join(str(p) for p in e.absolute_path) or '<root>'}: {e.message}"
        for e in validator.iter_errors(cfg)
    ]


def render(
    profile: str,
    *,
    port: int | None = None,
    security: list[str] | None = None,
    users: list[str] | None = None,
    simulators: list[str] | None = None,
    nodesets: list[str] | None = None,
    log_level: str | None = None,
    base: dict[str, Any] | None = None,
) -> dict[str, Any]:
    base = base or load_template(profile)
    cfg = apply_cli_overrides(
        base,
        port=port,
        security=security,
        users=users,
        simulators=simulators,
        nodesets=nodesets,
        log_level=log_level,
    )
    errors = validate(cfg)
    if errors:
        raise ValueError("config validation failed:\n  - " + "\n  - ".join(errors))
    return cfg
