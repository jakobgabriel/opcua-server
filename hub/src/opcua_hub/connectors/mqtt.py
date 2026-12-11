"""The ``mqtt`` connector kind: subscribe to topics and publish tag values.

Addresses are topics. Source addresses may use ``+`` and ``#``; a wildcard
route creates one tag per matching topic (see ``tag_template`` on routes).
Payloads are ``json`` (a bare value, or an envelope with ``value``,
``quality`` and ``timestamp``) or ``raw`` (UTF-8 text), chosen per route with
``format``.
"""

from __future__ import annotations

import asyncio
import contextlib
import json
import ssl
from dataclasses import dataclass, field
from typing import Any
from urllib.parse import urlsplit

import aiomqtt
from paho.mqtt.packettypes import PacketTypes
from paho.mqtt.properties import Properties

from ..values import Capability, Quality, ValueRecord, format_ts, record_from_json
from .base import (
    AddressRole,
    CallbackSubscription,
    Connector,
    DeliveryError,
    PermanentError,
    Sink,
    Subscription,
    TransientError,
    invalid_address,
)

FORMATS = ("json", "raw")
#: Internal formats for bridges: ``message`` delivers :class:`MqttMessage` values,
#: ``bytes`` publishes ``bytes`` values as they are (with optional MQTT 5 properties).
INTERNAL_FORMATS = ("message", "bytes")


@dataclass
class MqttMessage:
    """A received message as bridges see it (format ``message``)."""

    payload: bytes
    retain: bool = False
    response_topic: str | None = None
    correlation_data: bytes | None = None
    user_properties: dict[str, str] = field(default_factory=dict)
#: CONNACK reasons that mean the configuration is wrong rather than the broker unreachable.
PERMANENT_REASONS = ("not authorized", "bad user name or password", "client identifier not valid",
                     "unsupported protocol version", "banned")


def split_levels(topic: str) -> list[str]:
    return topic.split("/")


def check_topic(topic: str, wildcards: bool) -> str | None:
    """Why ``topic`` is not a valid topic (or filter, with ``wildcards``), or ``None``."""
    if not topic:
        return "topic is empty"
    if "\x00" in topic:
        return "topic contains NUL"
    if len(topic.encode()) > 65535:
        return "topic is too long"
    levels = split_levels(topic)
    for i, lvl in enumerate(levels):
        if "+" in lvl or "#" in lvl:
            if not wildcards:
                return "wildcards (+, #) are not allowed in a publish topic"
            if lvl not in ("+", "#"):
                return f"a wildcard must fill a whole level ('{lvl}')"
            if lvl == "#" and i != len(levels) - 1:
                return "'#' must be the last level"
    return None


def wildcard_parts(pattern: str, topic: str) -> list[str] | None:
    """The topic levels matched by ``+``/``#`` in ``pattern`` (``#`` contributes every remaining level)."""
    p, t = split_levels(pattern), split_levels(topic)
    if p and p[0] in ("+", "#") and t and t[0].startswith("$"):
        return None  # wildcards do not match $SYS topics
    out: list[str] = []
    for i, lvl in enumerate(p):
        if lvl == "#":
            out.extend(t[i:])
            return out
        if i >= len(t):
            return None
        if lvl == "+":
            out.append(t[i])
        elif lvl != t[i]:
            return None
    return out if len(p) == len(t) else None


def decode(payload: bytes, fmt: str) -> ValueRecord:
    """A received payload as a value; raises ``DeliveryError`` when it does not fit ``fmt``."""
    if fmt == "raw":
        try:
            return ValueRecord(payload.decode("utf-8"))
        except UnicodeDecodeError:
            raise DeliveryError("payload is not UTF-8 text") from None
    try:
        doc = json.loads(payload)
    except (ValueError, UnicodeDecodeError):
        raise DeliveryError(f"payload is not JSON: {payload[:40]!r}") from None
    try:
        return record_from_json(doc)
    except ValueError as exc:
        raise DeliveryError(str(exc)) from None


def encode(rec: ValueRecord, fmt: str) -> bytes:
    if fmt == "raw":
        v = rec.value
        return (v if isinstance(v, str) else json.dumps(v)).encode()
    doc = {
        "value": rec.value,
        "quality": str(rec.quality),
        "timestamp": format_ts(rec.source_ts or rec.server_ts),
    }
    if rec.quality != Quality.GOOD and rec.status_detail:
        doc["status"] = rec.status_detail
    return json.dumps(doc).encode()


#: Broker settings shared by the ``mqtt`` and ``sparkplug`` kinds.
BROKER_PROPERTIES: dict[str, Any] = {
    "broker_url": {"type": "string", "pattern": "^mqtts?://[^/:]+(:[0-9]{1,5})?/?$",
                   "examples": ["mqtt://mosquitto:1883"]},
    "client_id": {"type": "string", "maxLength": 128,
                  "description": "Default: opcua-hub-<connector id>"},
    "username": {"type": "string"},
    "password": {"type": "string", "x-secret": True},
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
    "keepalive_s": {"type": "integer", "minimum": 1, "maximum": 65535, "default": 30},
    "connect_timeout_s": {"type": "number", "minimum": 0.1, "default": 10},
}


def check_broker_config(config: dict[str, Any]) -> list[dict[str, str]]:
    tls = config.get("tls") or {}
    if bool(tls.get("client_cert")) != bool(tls.get("client_key")):
        return [{"pointer": "/tls/client_cert", "message": "client_cert and client_key go together"}]
    return []


def broker_endpoint(config: dict[str, Any]) -> tuple[str, int, bool]:
    u = urlsplit(config["broker_url"])
    secure = u.scheme == "mqtts"
    return u.hostname or "localhost", u.port or (8883 if secure else 1883), secure


def tls_context(config: dict[str, Any]) -> ssl.SSLContext:
    tls = config.get("tls") or {}
    ctx = ssl.create_default_context(cafile=tls.get("ca_file"))
    if tls.get("client_cert"):
        ctx.load_cert_chain(tls["client_cert"], tls["client_key"])
    if tls.get("insecure_skip_verify"):
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
    return ctx


async def open_client(config: dict[str, Any], identifier: str, *, v5: bool,
                      will: aiomqtt.Will | None = None, clean: bool = True) -> aiomqtt.Client:
    """Connect an aiomqtt client with the shared broker settings.

    Raises :class:`PermanentError` when the configuration cannot work and
    :class:`TransientError` when the broker is unreachable.
    """
    host, port, secure = broker_endpoint(config)
    kwargs: dict[str, Any] = {"clean_start": clean} if v5 else {"clean_session": clean}
    try:
        ctx = tls_context(config) if secure else None
    except (OSError, ssl.SSLError) as exc:
        raise PermanentError(f"TLS setup failed: {exc}") from exc
    client = aiomqtt.Client(
        host, port,
        username=config.get("username"),
        password=config.get("password"),
        identifier=identifier,
        protocol=aiomqtt.ProtocolVersion.V5 if v5 else aiomqtt.ProtocolVersion.V311,
        will=will,
        keepalive=config.get("keepalive_s", 30),
        timeout=config.get("connect_timeout_s", 10),
        tls_context=ctx,
        tls_insecure=bool((config.get("tls") or {}).get("insecure_skip_verify")) if secure else None,
        **kwargs,
    )
    try:
        await client.__aenter__()
    except aiomqtt.MqttCodeError as exc:
        msg = str(exc)
        if any(r in msg.lower() for r in PERMANENT_REASONS):
            raise PermanentError(f"broker refused the connection: {msg}") from exc
        raise TransientError(f"cannot connect to {host}:{port}: {msg}") from exc
    except aiomqtt.MqttError as exc:
        if "certificate" in str(exc).lower():
            raise PermanentError(f"TLS: {exc}") from exc
        raise TransientError(f"cannot connect to {host}:{port}: {exc}") from exc
    except ssl.SSLCertVerificationError as exc:
        raise PermanentError(f"TLS: {exc}") from exc
    return client


async def close_client(client: aiomqtt.Client | None) -> None:
    if client is not None:
        with contextlib.suppress(Exception):
            await asyncio.wait_for(client.__aexit__(None, None, None), 5)


def _message(payload: bytes, msg: Any) -> MqttMessage:
    out = MqttMessage(payload, bool(getattr(msg, "retain", False)))
    props = getattr(msg, "properties", None)
    if props is not None:
        out.response_topic = getattr(props, "ResponseTopic", None) or None
        cd = getattr(props, "CorrelationData", None)
        out.correlation_data = bytes(cd) if cd is not None else None
        out.user_properties = dict(getattr(props, "UserProperty", None) or [])
    return out


@dataclass
class _Sub:
    pattern: str
    fmt: str
    sink: Sink


class MqttConnector(Connector):
    kind = "mqtt"
    title = "MQTT client (3.1.1 / 5)"
    capabilities = frozenset({Capability.SUBSCRIBE, Capability.PUBLISH, Capability.WRITE})
    address_syntax = "MQTT topic; sources may use + and # wildcards (whole levels)"
    offline_queue_key = "max_queue"
    config_schema = {
        "type": "object",
        "additionalProperties": False,
        "required": ["broker_url"],
        "properties": {
            **BROKER_PROPERTIES,
            "protocol_version": {"enum": ["3.1.1", "5"], "default": "5"},
            "clean_start": {"type": "boolean", "default": True},
            "default_qos": {"type": "integer", "enum": [0, 1, 2], "default": 1},
            "max_queue": {"type": "integer", "minimum": 0, "default": 10000,
                          "description": "Messages kept while reconnecting; the oldest are dropped beyond this"},
            "last_will": {
                "type": "object",
                "additionalProperties": False,
                "required": ["topic", "payload"],
                "properties": {
                    "topic": {"type": "string"},
                    "payload": {"type": "string"},
                    "qos": {"type": "integer", "enum": [0, 1, 2], "default": 1},
                    "retain": {"type": "boolean", "default": False},
                },
            },
        },
    }

    @classmethod
    def check_config(cls, config: dict[str, Any]) -> list[dict[str, str]]:
        errs = check_broker_config(config)
        lw = config.get("last_will")
        if lw and (why := check_topic(lw["topic"], wildcards=False)):
            errs.append({"pointer": "/last_will/topic", "message": why})
        return errs

    def __init__(self, connector_id, config, ctx):
        super().__init__(connector_id, config, ctx)
        self.client: aiomqtt.Client | None = None
        self._reader: asyncio.Task | None = None
        self._subs: dict[int, _Sub] = {}
        self._filters: dict[str, int] = {}  # topic filter -> number of subscriptions using it
        self._next = 1

    # -- lifecycle --------------------------------------------------------------

    async def start(self) -> None:
        cfg = self.config
        will = None
        if lw := cfg.get("last_will"):
            will = aiomqtt.Will(lw["topic"], lw["payload"], lw.get("qos", 1), lw.get("retain", False))
        client = await open_client(cfg, cfg.get("client_id") or f"opcua-hub-{self.id}",
                                   v5=cfg.get("protocol_version", "5") == "5", will=will,
                                   clean=cfg.get("clean_start", True))
        self.client = client
        self._reader = asyncio.create_task(self._read_loop(), name=f"mqtt-read:{self.id}")

    async def _read_loop(self) -> None:
        assert self.client is not None
        try:
            async for msg in self.client.messages:
                self._dispatch(str(msg.topic), msg.payload, msg)
        except aiomqtt.MqttError as exc:
            self.ctx.connection_lost(f"broker connection lost: {exc}")
        except asyncio.CancelledError:
            raise
        except Exception as exc:  # noqa: BLE001
            self.ctx.connection_lost(exc)

    def _dispatch(self, topic: str, payload: Any, msg: Any = None) -> None:
        if isinstance(payload, str):
            payload = payload.encode()
        elif payload is None:
            payload = b""
        elif not isinstance(payload, (bytes, bytearray)):
            payload = str(payload).encode()
        for sub in list(self._subs.values()):
            if not self.matches(sub.pattern, topic):
                continue
            if sub.fmt == "message":
                sub.sink(topic, ValueRecord(_message(bytes(payload), msg)).stamped())
                continue
            try:
                rec: ValueRecord | DeliveryError = decode(bytes(payload), sub.fmt)
            except DeliveryError as exc:
                rec = exc
            sub.sink(topic, rec)

    async def stop(self) -> None:
        if self._reader:
            self._reader.cancel()
            with contextlib.suppress(BaseException):
                await self._reader
        client, self.client = self.client, None
        await close_client(client)

    # -- addressing ------------------------------------------------------------

    def validate_address(self, address: str, role: AddressRole) -> None:
        if why := check_topic(address, wildcards=role == "source"):
            raise invalid_address(address, why)

    def has_wildcards(self, address: str) -> bool:
        return any(lvl in ("+", "#") for lvl in split_levels(address))

    def matches(self, pattern: str, address: str) -> bool:
        if not self.has_wildcards(pattern):
            return pattern == address
        return wildcard_parts(pattern, address) is not None

    def wildcard_parts(self, pattern: str, address: str) -> list[str] | None:
        if not self.has_wildcards(pattern):
            return None
        return wildcard_parts(pattern, address)

    # -- data -------------------------------------------------------------------

    def _client(self) -> aiomqtt.Client:
        if self.client is None:
            raise TransientError("not connected")
        return self.client

    @staticmethod
    def _format(options: dict[str, Any]) -> str:
        fmt = options.get("format", "json")
        if fmt not in FORMATS + INTERNAL_FORMATS:
            raise ValueError(f"format must be one of {', '.join(FORMATS)}")
        return fmt

    async def subscribe(self, address: str, options: dict[str, Any], sink: Sink) -> Subscription:
        client = self._client()
        fmt = self._format(options)
        qos = int(options.get("qos", self.config.get("default_qos", 1)))
        key = self._next
        self._next += 1
        self._subs[key] = _Sub(address, fmt, sink)
        if address not in self._filters:
            try:
                await client.subscribe(address, qos=qos)
            except Exception:
                self._subs.pop(key, None)
                raise
        self._filters[address] = self._filters.get(address, 0) + 1

        async def close() -> None:
            if self._subs.pop(key, None) is None:
                return
            self._filters[address] -= 1
            if self._filters[address] == 0:
                del self._filters[address]
                if self.client is not None:
                    with contextlib.suppress(Exception):
                        await self.client.unsubscribe(address)

        return CallbackSubscription(close)

    async def write(self, address: str, value: ValueRecord, options: dict[str, Any]) -> None:
        client = self._client()
        fmt = self._format(options)
        if fmt == "bytes":
            v = value.value
            payload = v if isinstance(v, (bytes, bytearray)) else str(v).encode()
        else:
            payload = encode(value, fmt)
        qos = int(options.get("qos", self.config.get("default_qos", 1)))
        props = None
        v5 = self.config.get("protocol_version", "5") == "5"
        if v5 and fmt == "json":
            props = Properties(PacketTypes.PUBLISH)
            props.ContentType = "application/json"
        if v5 and (extra := options.get("properties")):
            props = props or Properties(PacketTypes.PUBLISH)
            if extra.get("content_type"):
                props.ContentType = extra["content_type"]
            if extra.get("response_topic"):
                props.ResponseTopic = extra["response_topic"]
            if extra.get("correlation_data") is not None:
                props.CorrelationData = extra["correlation_data"]
            for k, val in (extra.get("user_properties") or {}).items():
                props.UserProperty = (k, val)
        await client.publish(address, payload, qos=qos, retain=bool(options.get("retain", False)),
                             properties=props)
