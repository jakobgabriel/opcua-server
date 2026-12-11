"""The ``rest`` connector kind: poll and push to HTTP/JSON APIs, and receive webhooks.

Addresses are ``[METHOD ]<path>[#<json-pointer>]``. ``METHOD`` defaults to
``GET`` for sources and ``POST`` for targets, ``path`` is relative to
``base_url`` and the pointer picks the value out of the JSON response.

With ``inbound: true`` the hub accepts ``POST /api/v1/connectors/<id>/inbound/<path>``
(authenticated by ``X-Hub-Token`` when ``inbound_token`` is set) and feeds the body
to routes whose source is ``<id>:/<path>``.
"""

from __future__ import annotations

import asyncio
import hmac
import ssl
from dataclasses import dataclass
from typing import Any

import httpx

from ..errors import HubError
from ..values import Capability, Quality, ValueRecord, json_pointer, record_from_json
from .base import (
    AddressRole,
    CallbackSubscription,
    Connector,
    DeliveryError,
    PermanentError,
    Sink,
    Subscription,
    invalid_address,
)

METHODS = ("GET", "POST", "PUT", "PATCH", "DELETE")


@dataclass(frozen=True)
class RestAddress:
    method: str
    path: str
    pointer: str | None


def parse_address(address: str, role: AddressRole) -> RestAddress:
    """Parse ``[METHOD ]path[#pointer]``; raises ``ValueError`` with the reason."""
    method = "GET" if role == "source" else "POST"
    rest = address.strip()
    head, sep, tail = rest.partition(" ")
    if sep and head.upper() in METHODS:
        method, rest = head.upper(), tail.strip()
    elif sep:
        raise ValueError(f"unknown method '{head}' (use {', '.join(METHODS)})")
    path, hsep, pointer = rest.partition("#")
    if not path.startswith("/"):
        raise ValueError("the path must start with '/'")
    if any(c.isspace() for c in path):
        raise ValueError("the path must not contain spaces")
    if hsep:
        if role == "target":
            raise ValueError("a target address cannot have a #pointer")
        if pointer and not pointer.startswith("/"):
            raise ValueError("the pointer must start with '/'")
    return RestAddress(method, path, pointer if hsep else None)


@dataclass
class _Inbound:
    path: str
    pointer: str | None
    sink: Sink


class RestConnector(Connector):
    kind = "rest"
    title = "REST / HTTP JSON"
    capabilities = frozenset({Capability.READ, Capability.WRITE, Capability.INBOUND})
    address_syntax = "[METHOD ]/path[#/json/pointer]  e.g. GET /api/orders/current#/quantity"
    config_schema = {
        "type": "object",
        "additionalProperties": False,
        "properties": {
            "base_url": {"type": "string", "pattern": "^https?://", "examples": ["https://mes.example.com"]},
            "headers": {"type": "object", "additionalProperties": {"type": "string"}},
            "auth": {
                "type": "object",
                "additionalProperties": False,
                "properties": {
                    "type": {"enum": ["none", "basic", "bearer", "api_key"], "default": "none"},
                    "username": {"type": "string"},
                    "password": {"type": "string", "x-secret": True},
                    "token": {"type": "string", "x-secret": True},
                    "header": {"type": "string", "default": "X-API-Key"},
                    "value": {"type": "string", "x-secret": True},
                },
            },
            "timeout_ms": {"type": "integer", "minimum": 100, "default": 5000},
            "retries": {"type": "integer", "minimum": 0, "maximum": 10, "default": 2},
            "tls": {
                "type": "object",
                "additionalProperties": False,
                "properties": {
                    "ca_file": {"type": "string"},
                    "client_cert": {"type": "string"},
                    "client_key": {"type": "string"},
                    "insecure_skip_verify": {"type": "boolean", "default": False},
                },
            },
            "inbound": {"type": "boolean", "default": False,
                        "description": "Accept webhooks at /api/v1/connectors/<id>/inbound/<path>"},
            "inbound_token": {"type": "string", "x-secret": True,
                              "description": "Required in X-Hub-Token on webhooks; without it webhooks are open"},
        },
    }

    @classmethod
    def instance_capabilities(cls, config: dict[str, Any]) -> frozenset[Capability]:
        caps = set()
        if config.get("base_url"):
            caps |= {Capability.READ, Capability.WRITE}
        if config.get("inbound"):
            caps.add(Capability.INBOUND)
        return frozenset(caps)

    @classmethod
    def check_config(cls, config: dict[str, Any]) -> list[dict[str, str]]:
        errs = []
        if not config.get("base_url") and not config.get("inbound"):
            errs.append({"pointer": "/base_url", "message": "set base_url, enable inbound, or both"})
        auth = config.get("auth") or {}
        needs = {"basic": ("username", "password"), "bearer": ("token",), "api_key": ("value",)}
        for key in needs.get(auth.get("type", "none"), ()):
            if not auth.get(key):
                errs.append({"pointer": f"/auth/{key}", "message": f"{key} is required for {auth['type']} auth"})
        tls = config.get("tls") or {}
        if bool(tls.get("client_cert")) != bool(tls.get("client_key")):
            errs.append({"pointer": "/tls/client_cert", "message": "client_cert and client_key go together"})
        return errs

    def __init__(self, connector_id, config, ctx):
        super().__init__(connector_id, config, ctx)
        self.http: httpx.AsyncClient | None = None
        self._inbound: dict[int, _Inbound] = {}
        self._next = 1

    # -- lifecycle --------------------------------------------------------------

    def _verify(self) -> ssl.SSLContext | bool:
        tls = self.config.get("tls") or {}
        if tls.get("insecure_skip_verify"):
            return False
        ctx = ssl.create_default_context(cafile=tls.get("ca_file"))
        if tls.get("client_cert"):
            ctx.load_cert_chain(tls["client_cert"], tls["client_key"])
        return ctx

    async def start(self) -> None:
        cfg = self.config
        if cfg.get("inbound") and not cfg.get("inbound_token"):
            self.log.warning("connector %s accepts webhooks without a token; set inbound_token", self.id)
        if not cfg.get("base_url"):
            return
        headers = dict(cfg.get("headers") or {})
        auth = cfg.get("auth") or {}
        basic = None
        if auth.get("type") == "basic":
            basic = httpx.BasicAuth(auth["username"], auth["password"])
        elif auth.get("type") == "bearer":
            headers["Authorization"] = f"Bearer {auth['token']}"
        elif auth.get("type") == "api_key":
            headers[auth.get("header", "X-API-Key")] = auth["value"]
        try:
            verify = self._verify()
        except (OSError, ssl.SSLError) as exc:
            raise PermanentError(f"TLS setup failed: {exc}") from exc
        self.http = httpx.AsyncClient(
            base_url=cfg["base_url"].rstrip("/"),
            headers=headers,
            auth=basic,
            timeout=cfg.get("timeout_ms", 5000) / 1000,
            verify=verify,
        )

    async def stop(self) -> None:
        http, self.http = self.http, None
        if http is not None:
            await http.aclose()

    # -- addressing ------------------------------------------------------------

    def validate_address(self, address: str, role: AddressRole) -> None:
        try:
            parse_address(address, role)
        except ValueError as exc:
            raise invalid_address(address, str(exc)) from None
        if role == "target" and not self.config.get("base_url"):
            raise invalid_address(address, "this connector has no base_url to send to")

    # -- data -------------------------------------------------------------------

    def _client(self) -> httpx.AsyncClient:
        if self.http is None:
            raise HubError("capability_not_supported", f"connector '{self.id}' has no base_url", 409)
        return self.http

    async def _read_one(self, address: str) -> ValueRecord:
        a = parse_address(address, "source")
        resp = await self._client().request(a.method, a.path)
        if not resp.is_success:
            return ValueRecord(None, Quality.BAD, status_detail=f"HTTP {resp.status_code}")
        try:
            doc = resp.json()
        except ValueError:
            return ValueRecord(None, Quality.BAD, status_detail="response is not JSON")
        if a.pointer is None:
            return record_from_json(doc) if isinstance(doc, dict) and "value" in doc else ValueRecord(doc)
        try:
            return ValueRecord(json_pointer(doc, a.pointer))
        except KeyError:
            return ValueRecord(None, Quality.BAD, status_detail=f"pointer {a.pointer} not found")

    async def read(self, addresses: list[str]) -> list[ValueRecord]:
        return list(await asyncio.gather(*(self._read_one(a) for a in addresses)))

    async def write(self, address: str, value: ValueRecord, options: dict[str, Any]) -> None:
        a = parse_address(address, "target")
        body = value.value if options.get("body") == "value" else value.to_json()
        retries = int(options.get("retries", self.config.get("retries", 2)))
        http = self._client()
        last = ""
        for attempt in range(retries + 1):
            if attempt:
                await asyncio.sleep(min(0.2 * 2 ** (attempt - 1), 5.0))
            try:
                resp = await http.request(a.method, a.path, json=body)
            except httpx.TransportError as exc:  # timeouts, refused connections...
                last = f"{type(exc).__name__}: {exc}"
                continue
            if resp.is_success:
                return
            last = f"HTTP {resp.status_code}"
            if resp.status_code < 500 and resp.status_code not in (408, 429):
                break  # a client error will not go away by retrying
        raise RuntimeError(f"{a.method} {a.path} failed: {last}")

    # -- inbound ---------------------------------------------------------------

    async def subscribe(self, address: str, options: dict[str, Any], sink: Sink) -> Subscription:
        a = parse_address(address, "source")
        key = self._next
        self._next += 1
        self._inbound[key] = _Inbound(a.path, a.pointer, sink)

        def close() -> None:
            self._inbound.pop(key, None)

        return CallbackSubscription(close)

    async def handle_inbound(self, path: str, body: Any, headers: dict[str, str]) -> None:
        token = self.config.get("inbound_token")
        if token and not hmac.compare_digest(headers.get("x-hub-token", "").encode(), token.encode()):
            raise HubError("unauthorized", "missing or wrong X-Hub-Token", 401)
        targets = [s for s in self._inbound.values() if s.path == path]
        if not targets:
            raise HubError("not_found", f"no route takes values from {self.id}:{path}", 404)
        for sub in targets:
            try:
                if sub.pointer is None:
                    rec: ValueRecord | DeliveryError = record_from_json(body)
                else:
                    rec = ValueRecord(json_pointer(body, sub.pointer))
            except KeyError:
                rec = DeliveryError(f"pointer {sub.pointer} not found in the webhook body")
            except ValueError as exc:
                rec = DeliveryError(str(exc))
            sub.sink(path, rec)
