"""``mqtt-to-opcua``: an MQTT topic tree as OPC UA nodes (spec ``bridges/mqtt-to-opcua``).

Discovery is event-driven: every concrete topic that matches ``source.topics``
(retained messages included, so a broker's retained tree appears right away)
becomes an item. By default an item is a bridge-owned tag (a node under
``Objects/Hub``); with ``target.connector`` and ``target.map`` the bridge writes
into existing nodes of a remote ``opcua`` connector instead.

The datatype of a tag comes from ``source.types`` (first matching glob) or is
inferred from the first value; it does not change afterwards (values that do not
convert are dropped). Items are kept while silent unless ``expire_silent``.
"""

from __future__ import annotations

import asyncio
import contextlib
import json
import time
from typing import Any, ClassVar

from ..connectors.mqtt import MqttMessage, check_topic, wildcard_parts
from ..errors import HubError
from ..local import MethodFailed
from ..tags import coerce, infer_datatype
from ..values import Quality, ValueRecord, json_pointer, parse_ts, utcnow
from .base import Bridge, Item, check_template, invalid_bridge
from .naming import expand, glob_match

RESERVED_SUFFIXES = ("/$meta", "/$status", "/set", "/set/result", "/$call", "/$call/result", "/$method")


class Undecodable(ValueError):
    pass


def topic_matches(pattern: str, topic: str) -> bool:
    if "+" not in pattern and "#" not in pattern:
        return pattern == topic
    return wildcard_parts(pattern, topic) is not None


def decode_payload(payload: bytes, fmt: str, extract: str | None) -> tuple[ValueRecord, str]:
    """A message as a value plus the payload style it used (``envelope``, ``json`` or ``raw``)."""
    text: str | None
    try:
        text = payload.decode("utf-8")
    except UnicodeDecodeError:
        text = None
    if fmt == "raw":
        if text is None:
            raise Undecodable("payload is not UTF-8 text")
        return ValueRecord(text), "raw"
    doc: Any
    try:
        if text is None:
            raise ValueError
        doc = json.loads(text)
    except ValueError:
        if fmt == "json":
            raise Undecodable(f"payload is not JSON: {payload[:40]!r}") from None
        if text is None:
            raise Undecodable("payload is neither JSON nor UTF-8 text") from None
        return ValueRecord(text), "raw"
    if extract:
        try:
            doc = json_pointer(doc, extract)
        except KeyError:
            raise Undecodable(f"extract {extract} not found in the payload") from None
    if isinstance(doc, dict) and "value" in doc:
        q = doc.get("quality", "good")
        if q not in ("good", "uncertain", "bad"):
            q = "bad"
        try:
            ts = parse_ts(doc["timestamp"]) if doc.get("timestamp") is not None else None
        except ValueError:
            ts = None
        return ValueRecord(doc["value"], Quality(q), source_ts=ts, status_detail=doc.get("status")), "envelope"
    return ValueRecord(doc), "json"


def encode_like(value: Any, style: str) -> bytes:
    if style == "raw":
        return (value if isinstance(value, str) else json.dumps(value)).encode()
    if style == "envelope":
        return json.dumps({"value": value, "quality": "good",
                           "timestamp": utcnow().isoformat(timespec="milliseconds").replace("+00:00", "Z")}).encode()
    return json.dumps(value).encode()


class MqttToOpcUa(Bridge):
    type: ClassVar[str] = "mqtt-to-opcua"
    source_kinds: ClassVar[tuple[str, ...]] = ("mqtt",)
    owns_tags: ClassVar[bool] = True
    sanitize: ClassVar[str] = "tag"
    PLACEHOLDERS: ClassVar[set[str]] = {"root", "topic"}

    def __init__(self, *a: Any, **kw: Any):
        super().__init__(*a, **kw)
        self.scans = bool(self.options.get("expire_silent"))  # type: ignore[misc]
        self._subs: list[int] = []
        self._seen: dict[str, float] = {}  # topic -> monotonic time of the last message
        self._pending: dict[tuple[str, Any], asyncio.Future[Any]] = {}  # (response topic, id) -> reply
        self._cmd_seq = 0

    # -- config ------------------------------------------------------------------------------------

    @property
    def map_mode(self) -> bool:
        return bool(self.target.get("connector"))

    def connector_ids(self) -> list[str]:
        return [c for c in (self.source.get("connector"), self.target.get("connector")) if c]

    @classmethod
    def validate(cls, spec: dict[str, Any], hub: Any) -> None:
        super().validate(spec, hub)
        src, tgt = spec["source"], spec.get("target") or {}
        for i, f in enumerate(src["topics"]):
            flt = f if isinstance(f, str) else f["filter"]
            if why := check_topic(flt, wildcards=True):
                raise invalid_bridge(f"topic filter {flt!r}: {why}", f"/source/topics/{i}")
            if not isinstance(f, str) and f.get("extract") and not f["extract"].startswith("/"):
                raise invalid_bridge("extract is a JSON pointer such as /value", f"/source/topics/{i}/extract")
        check_template(tgt.get("name_template", "{root}/{topic}"), cls.PLACEHOLDERS, "/target/name_template")
        if tgt.get("connector"):
            cls._check_connector(hub, tgt["connector"], ("opcua",), "/target/connector")
            if not tgt.get("map"):
                raise invalid_bridge("target.connector needs a map of topic -> NodeId", "/target/map")
            inst = hub.connectors.get(tgt["connector"])
            for topic, nid in tgt["map"].items():
                try:
                    inst.validate_address(nid, "target")
                except HubError as exc:
                    raise invalid_bridge(exc.message, f"/target/map/{topic.replace('~', '~0').replace('/', '~1')}") from None
        elif tgt.get("map"):
            raise invalid_bridge("target.map needs target.connector", "/target/connector")
        seen: set[str] = set()
        for i, cmd in enumerate((spec.get("options") or {}).get("commands") or []):
            ptr = f"/options/commands/{i}"
            if not cmd["name"] or any(not s for s in cmd["name"].split("/")):
                raise invalid_bridge("a command name is a path such as Line1/Mixer/Start", f"{ptr}/name")
            if cmd["name"] in seen:
                raise invalid_bridge(f"command {cmd['name']} is defined twice", f"{ptr}/name")
            seen.add(cmd["name"])
            for key in ("request_topic", "response_topic"):
                if cmd.get(key) and (why := check_topic(cmd[key], wildcards=False)):
                    raise invalid_bridge(f"{key} {cmd[key]!r}: {why}", f"{ptr}/{key}")
            names = [a["name"] for a in cmd.get("inputs") or []]
            if len(set(names)) != len(names):
                raise invalid_bridge("input names must be unique", f"{ptr}/inputs")

    @property
    def source_inst(self):
        return self.connector(self.source["connector"])

    def _filters(self) -> list[tuple[str, str | None]]:
        return [(f, None) if isinstance(f, str) else (f["filter"], f.get("extract")) for f in self.source["topics"]]

    def _accept(self, topic: str) -> str | None | bool:
        """The ``extract`` pointer of the first filter that selects ``topic`` (``False``: not selected)."""
        if glob_match(self.source.get("exclude"), topic) or any(
                topic_matches(p, topic) for p in self.source.get("exclude") or ()):
            return False
        for flt, extract in self._filters():
            if not topic_matches(flt, topic):
                continue
            if topic.endswith(RESERVED_SUFFIXES):
                # reserved topics only when the filter names that level literally
                suffix = next(s for s in RESERVED_SUFFIXES if topic.endswith(s))
                if suffix.lstrip("/") not in flt.split("/"):
                    continue
            return extract
        return False

    def datatype_for(self, topic: str, value: Any) -> str:
        for pattern, dt in (self.source.get("types") or {}).items():
            if glob_match([pattern], topic) or topic_matches(pattern, topic):
                return dt
        return infer_datatype(value)

    # -- lifecycle ------------------------------------------------------------------------------------

    async def setup(self) -> None:
        inst = self.source_inst
        for flt, _ in self._filters():
            self._subs.append(await inst.subscribe(flt, {"format": "message"}, self._on_message))
        if self.options.get("stale_after_s"):
            self.spawn(self._stale_loop())
        await self._setup_commands()

    async def teardown(self) -> None:
        for h in self._subs:
            with contextlib.suppress(Exception):
                await self.source_inst.unsubscribe(h)
        self._subs.clear()

    # -- commands: OPC UA methods that publish an MQTT request (bridges/methods) ---------------------------

    async def _setup_commands(self) -> None:
        commands = self.options.get("commands") or []
        inst = self.source_inst
        for topic in sorted({c["response_topic"] for c in commands if c.get("response_topic")}):
            self._subs.append(await inst.subscribe(topic, {"format": "message"}, self._on_reply))
        root = self.target.get("root", "MQTT")
        for cmd in commands:
            folder, _, name = f"{root}/{cmd['name']}".rpartition("/")
            if not await self.add_hub_method(
                    folder, name, lambda values, c=cmd: self._command(c, values),
                    [(a["name"], a["datatype"]) for a in cmd.get("inputs") or []],
                    [(a["name"], a["datatype"]) for a in cmd.get("outputs") or []],
                    cmd.get("description") or f"Publishes a request to MQTT topic {cmd['request_topic']}"):
                self.warn("no_local_server", "commands need the local OPC UA server", cmd["name"])

    def _on_reply(self, topic: str, rec: Any) -> None:
        msg = getattr(rec, "value", None)
        if not isinstance(msg, MqttMessage) or not msg.payload:
            return
        try:
            doc = json.loads(msg.payload)
        except ValueError:
            return
        if isinstance(doc, dict) and (fut := self._pending.get((topic, doc.get("id")))) and not fut.done():
            fut.set_result(doc)

    async def _command(self, cmd: dict[str, Any], values: list[Any]) -> list[Any]:
        self._cmd_seq += 1
        call_id = self._cmd_seq
        inputs = cmd.get("inputs") or []
        payload = json.dumps({"id": call_id, "args": {a["name"]: v for a, v in zip(inputs, values, strict=True)}},
                             default=lambda o: o.isoformat() if hasattr(o, "isoformat") else str(o))
        reply_topic = cmd.get("response_topic")
        fut: asyncio.Future[Any] | None = None
        if reply_topic:
            fut = asyncio.get_running_loop().create_future()
            self._pending[(reply_topic, call_id)] = fut
        try:
            try:
                await self.source_inst.write(cmd["request_topic"], ValueRecord(payload.encode()),
                                             {"format": "bytes", "retain": False, "qos": cmd.get("qos", 1),
                                              "queue": False})
            except HubError as exc:
                raise MethodFailed("BadNotConnected", exc.message) from None
            if fut is None:
                return []
            try:
                doc = await asyncio.wait_for(fut, cmd.get("timeout_ms", 10000) / 1000)
            except TimeoutError:
                raise MethodFailed("BadTimeout") from None
        finally:
            if reply_topic:
                self._pending.pop((reply_topic, call_id), None)
        status = doc.get("status", "Good")
        if status != "Good":
            raise MethodFailed(status if isinstance(status, str) and status.startswith(("Bad", "Uncertain"))
                               else "BadUnexpectedError")
        outs = doc.get("outputs")
        spec = cmd.get("outputs") or []
        if isinstance(outs, dict):
            outs = [outs.get(a["name"]) for a in spec]
        elif not isinstance(outs, list):
            outs = []
        try:
            return [coerce(v, a["datatype"]) if v is not None else None for a, v in zip(spec, outs, strict=False)]
        except HubError:
            raise MethodFailed("BadTypeMismatch", "the response outputs do not fit the declared datatypes") from None

    def _on_message(self, topic: str, rec: Any) -> None:
        msg = getattr(rec, "value", None)
        if not isinstance(msg, MqttMessage):
            return
        extract = self._accept(topic)
        if extract is False:
            return
        if self.map_mode and topic not in self.target["map"]:
            return
        if not msg.payload and msg.retain:
            return  # a cleared retained message
        try:
            value, style = decode_payload(msg.payload, self.source.get("format", "auto"),
                                          extract if isinstance(extract, str) else None)
        except Undecodable as exc:
            self.dropped += 1
            if not self.warnings or self.warnings[-1].get("code") != "decode_failed":
                self.warn("decode_failed", str(exc), topic)
            return
        self._seen[topic] = time.monotonic()
        item = self.items.get(topic)
        if item is not None and item.missing_since is None:
            self.feed(item, value.stamped() if value.server_ts is None else value)
            return
        self.spawn(self._discover(topic, value, style))

    async def _discover(self, topic: str, value: ValueRecord, style: str) -> None:
        item = self.items.get(topic)
        if item is None:
            item = await self.admit(topic, (value, style))
            if item is None:
                return
        elif item.missing_since is not None:
            item.missing_since = None
            await self.restored_item(item, None)
        self.feed(item, value.stamped())

    # -- items -------------------------------------------------------------------------------------------

    async def add_item(self, key: str, spec: Any) -> Item | None:
        value, style = spec
        if self.map_mode:
            return Item(key, self.target["map"][key], {"node_id": self.target["map"][key], "format": style})
        segments = expand(self.target.get("name_template", "{root}/{topic}"),
                          {"root": self.target.get("root", "MQTT"), "topic": key})
        mapped = self.mapper.assign(key, segments)
        datatype = self.datatype_for(key, value.value)
        try:
            initial = coerce(value.value, datatype)
        except HubError:
            initial = None
        allowed = self.write_allowed(key)
        tag_spec: dict[str, Any] = {
            "datatype": datatype,
            "access": "readwrite" if allowed else "read",
            "display_path": mapped.display if len(mapped.display) == mapped.name.count("/") + 1 else None,
            "description": f"MQTT topic {key}",
        }
        if tag_spec["display_path"] is None:
            del tag_spec["display_path"]
        tag = await self.ensure_tag(mapped.name, tag_spec)
        if initial is None:
            self.dropped += 1
        return Item(key, tag.name, {"datatype": tag.datatype, "format": style, "writable": allowed})

    async def remove_item(self, item: Item) -> None:
        self._seen.pop(item.key, None)
        if not self.map_mode and self.hub.tags.find(item.target) is not None:
            with contextlib.suppress(Exception):
                await self.hub.tags.delete(item.target)

    async def mark_missing(self, item: Item) -> None:
        if not self.map_mode:
            self.mark_tag(item.target, Quality.BAD, "BadNoCommunication")

    async def scan(self) -> dict[str, Any] | None:
        """With ``expire_silent``: items silent for ``rescan_interval_s`` start the removal grace."""
        if self.options.get("expire_silent"):
            limit = self.options.get("rescan_interval_s", 300)
            now = time.monotonic()
            for item in self.items.values():
                if item.missing_since is None and now - self._seen.get(item.key, now) >= limit:
                    item.missing_since = now
                    await self.mark_missing(item)
        return None

    async def _stale_loop(self) -> None:
        after = float(self.options["stale_after_s"])
        stale: set[str] = set()
        while True:
            await asyncio.sleep(min(max(after / 4, 0.05), 1.0))
            now = time.monotonic()
            for key, item in list(self.items.items()):
                seen = self._seen.get(key)
                if seen is None or item.missing_since is not None:
                    continue
                if now - seen >= after:
                    if key not in stale:
                        stale.add(key)
                        if not self.map_mode:
                            self.mark_tag(item.target, Quality.UNCERTAIN, "UncertainLastUsableValue")
                else:
                    stale.discard(key)

    # -- data --------------------------------------------------------------------------------------------

    async def forward(self, item: Item, rec: ValueRecord) -> None:
        if self.map_mode:
            await self.connector(self.target["connector"]).write(item.target, rec)
            return
        tag = self.hub.tags.find(item.target)
        if tag is None:
            return
        try:
            value = coerce(rec.value, tag.datatype)
        except HubError:
            # the datatype is fixed: a value that does not fit is dropped (the node keeps its value)
            raise HubError("type_mismatch", f"value {rec.value!r:.60} does not fit {tag.datatype}; dropped",
                           422) from None
        self.write_tag(item.target, rec.with_value(value))

    # -- write-back -----------------------------------------------------------------------------------------

    async def deliver_write(self, item: Item, rec: ValueRecord) -> None:
        topic = item.key + self.write_back.get("topic_suffix", "")
        payload = encode_like(rec.value, item.meta.get("format", "json"))
        await self.source_inst.write(topic, ValueRecord(payload), {"format": "bytes", "retain": False, "queue": False})
        # the published value is what the node shows until the topic says otherwise
        item.last = rec.with_origin(self.origin_tag)
