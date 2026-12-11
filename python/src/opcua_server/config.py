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
        Path(__file__).resolve().parents[3] / "config" / "schema" / "opcua-server.schema.json",
        Path("/etc/opcua-server/schema/opcua-server.schema.json"),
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


HUB_PKI = "/var/lib/opcua-server/hub/pki"


def add_hub(cfg: dict[str, Any], *, server_host: str, hub_password_env: str = "HUB_OPCUA_PASSWORD",
            token_env: str = "HUB_ADMIN_TOKEN", hub_password: str) -> dict[str, Any]:
    """Add the ``hub`` user (role hub) and a ``hub`` section that reaches the server at ``server_host``.

    Secrets stay out of the hub section: it reads them from ``hub_password_env`` and
    ``token_env``. The server needs the hub password in its user list, so it is set there.
    """
    cfg = copy.deepcopy(cfg)
    auth = cfg.setdefault("auth", {})
    users = [u for u in auth.get("username_password", []) if u.get("user") != "hub"]
    users.append({"user": "hub", "password": hub_password, "role": "hub"})
    auth["username_password"] = users
    secure = "Basic256Sha256" in cfg.get("security", {}).get("policies", ["None"])
    server: dict[str, Any] = {
        "endpoint": f"opc.tcp://{server_host}:4840",
        "user": "hub",
        "password_env": hub_password_env,
        "security_policy": "Basic256Sha256" if secure else "None",
        "security_mode": "SignAndEncrypt" if secure else "None",
    }
    if secure:
        server["client_cert"] = f"{HUB_PKI}/server.der"
        server["client_key"] = f"{HUB_PKI}/server.key.pem"
    cfg["hub"] = {
        "listen": "0.0.0.0:8080",
        "server": server,
        "auth": {"tokens": [{"name": "admin", "role": "admin", "token_env": token_env}]},
        "persist": True,
        "state_file": "/var/lib/opcua-server/hub/state.json",
    }
    cfg.setdefault("historizing", {"enabled": True, "max_values_per_node": 1000})
    return cfg
