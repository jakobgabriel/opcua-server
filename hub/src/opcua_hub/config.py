"""Loads the ``hub`` section of the opcua-server config file.

The hub reads the same JSON file as the C server (which ignores ``hub``).
Secrets can be given indirectly: ``password_env`` / ``token_env`` name an
environment variable that holds the value.
"""

from __future__ import annotations

import contextlib
import hashlib
import json
import os
from dataclasses import dataclass, field
from importlib import resources
from pathlib import Path
from typing import Any

from .errors import HubError
from .schema_util import validate

DEFAULT_CONFIG_PATHS = ("/etc/opcua-server/config.json",)
DEMO_NS_URI = "urn:opcua-server:demo"
HUB_NS_URI = "urn:opcua-server:hub"


def load_main_schema() -> dict[str, Any]:
    """The repository's config schema (shipped inside the wheel, or found next to the repo)."""
    candidates: list[Path] = []
    with contextlib.suppress(Exception):
        candidates.append(Path(str(resources.files("opcua_hub") / "opcua-server.schema.json")))
    candidates += [
        Path(__file__).resolve().parents[3] / "config" / "schema" / "opcua-server.schema.json",
        Path("/etc/opcua-server/schema/opcua-server.schema.json"),
    ]
    for c in candidates:
        if c.exists():
            return json.loads(c.read_text(encoding="utf-8"))
    raise FileNotFoundError("opcua-server.schema.json not found")


@dataclass
class ServerConn:
    endpoint: str = "opc.tcp://127.0.0.1:4840"
    user: str | None = None
    password: str | None = None
    security_policy: str = "None"
    security_mode: str = "None"
    client_cert: str | None = None
    client_key: str | None = None
    application_uri: str = "urn:opcua-server:hub"
    write_batch_ms: int = 20


@dataclass
class ApiToken:
    name: str
    role: str
    sha256: str


@dataclass
class HubConfig:
    enabled: bool = True
    host: str = "0.0.0.0"
    port: int = 8080
    docs_ui: bool = True
    server: ServerConn = field(default_factory=ServerConn)
    allow_anonymous: bool = False
    tokens: list[ApiToken] = field(default_factory=list)
    persist: bool = False
    state_file: str | None = None
    connectors: list[dict[str, Any]] = field(default_factory=list)
    tags: list[dict[str, Any]] = field(default_factory=list)
    routes: list[dict[str, Any]] = field(default_factory=list)
    bridges: list[dict[str, Any]] = field(default_factory=list)
    #: ``historizing.enabled`` of the server section (tag history needs it).
    historizing: bool = False
    #: The raw file, kept so persisted changes can be written next to it.
    source_path: str | None = None


def hash_token(token: str) -> str:
    return hashlib.sha256(token.encode("utf-8")).hexdigest()


def _env(name: str, pointer: str) -> str:
    value = os.environ.get(name)
    if value is None:
        raise HubError(
            "invalid_config",
            f"environment variable {name} is not set",
            422,
            [{"pointer": pointer, "message": f"${name} is not set"}],
        )
    return value


def _tokens(auth: dict[str, Any]) -> list[ApiToken]:
    raw: list[dict[str, Any]] = list(auth.get("tokens") or [])
    if auth.get("tokens_file"):
        data = json.loads(Path(auth["tokens_file"]).read_text(encoding="utf-8"))
        raw += data if isinstance(data, list) else data.get("tokens", [])
    out = []
    for i, t in enumerate(raw):
        ptr = f"/hub/auth/tokens/{i}"
        if t.get("token_sha256"):
            digest = t["token_sha256"]
        elif t.get("token_env"):
            digest = hash_token(_env(t["token_env"], ptr + "/token_env"))
        elif t.get("token"):
            digest = hash_token(t["token"])
        else:
            raise HubError("invalid_config", "a token needs token, token_env or token_sha256", 422,
                           [{"pointer": ptr, "message": "no token value"}])
        if t.get("role") not in ("viewer", "operator", "admin"):
            raise HubError("invalid_config", "invalid token role", 422,
                           [{"pointer": ptr + "/role", "message": "must be viewer, operator or admin"}])
        out.append(ApiToken(t.get("name", f"token{i}"), t["role"], digest))
    return out


def parse(doc: dict[str, Any], source_path: str | None = None) -> HubConfig:
    """Build a :class:`HubConfig` from a whole config document."""
    errors = validate(doc, load_main_schema())
    if errors:
        raise HubError("invalid_config", "config file does not match the schema", 422, errors)
    hub = doc.get("hub") or {}
    endpoint_port = (doc.get("endpoint") or {}).get("port", 4840)
    srv = hub.get("server") or {}
    password = srv.get("password")
    if srv.get("password_env"):
        password = _env(srv["password_env"], "/hub/server/password_env")
    host, _, port = hub.get("listen", "0.0.0.0:8080").rpartition(":")
    return HubConfig(
        enabled=hub.get("enabled", True),
        host=host or "0.0.0.0",
        port=int(port),
        docs_ui=hub.get("docs_ui", True),
        server=ServerConn(
            endpoint=srv.get("endpoint", f"opc.tcp://127.0.0.1:{endpoint_port}"),
            user=srv.get("user"),
            password=password,
            security_policy=srv.get("security_policy", "None"),
            security_mode=srv.get("security_mode", "None" if srv.get("security_policy", "None") == "None" else "SignAndEncrypt"),
            client_cert=srv.get("client_cert"),
            client_key=srv.get("client_key"),
            application_uri=srv.get("application_uri", "urn:opcua-server:hub"),
            write_batch_ms=srv.get("write_batch_ms", 20),
        ),
        allow_anonymous=(hub.get("auth") or {}).get("allow_anonymous", False),
        tokens=_tokens(hub.get("auth") or {}),
        persist=hub.get("persist", False),
        state_file=hub.get("state_file"),
        connectors=list(hub.get("connectors") or []),
        tags=list(hub.get("tags") or []),
        routes=list(hub.get("routes") or []),
        bridges=list(hub.get("bridges") or []),
        historizing=bool((doc.get("historizing") or {}).get("enabled", False)),
        source_path=source_path,
    )


def resolve_path(cli_path: str | None) -> str:
    if cli_path:
        return cli_path
    env = os.environ.get("OPCUA_CONFIG")
    if env:
        return env
    for p in DEFAULT_CONFIG_PATHS:
        if os.path.exists(p):
            return p
    raise FileNotFoundError("no config file: pass --config or set OPCUA_CONFIG")


def load(path: str) -> HubConfig:
    doc = json.loads(Path(path).read_text(encoding="utf-8"))
    return parse(doc, source_path=path)
