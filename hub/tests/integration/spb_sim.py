"""Scripted Sparkplug B peers for tests: an edge node and a message recorder.

Kept free of pytest so ``ci/`` scripts can reuse it.
"""

from __future__ import annotations

import asyncio
import contextlib
import json
from dataclasses import dataclass, field
from typing import Any
from urllib.parse import urlsplit

import aiomqtt

from opcua_hub.connectors.sparkplug import codec
from opcua_hub.connectors.sparkplug.codec import OutMetric


def drop(client: aiomqtt.Client) -> None:
    """Cut a client's TCP connection without DISCONNECT: the broker fires its will and the
    client sees the connection end (as on a network failure)."""
    import socket
    sock = client._client.socket()  # paho client underneath aiomqtt
    if sock is not None:
        sock.shutdown(socket.SHUT_RDWR)


def _hostport(url: str) -> tuple[str, int]:
    u = urlsplit(url)
    return u.hostname or "127.0.0.1", u.port or 1883


@dataclass
class Message:
    topic: str
    payload: bytes
    retain: bool = False

    @property
    def parsed(self) -> codec.Topic | None:
        return codec.parse_topic(self.topic)

    def decode(self, **kw: Any) -> codec.Payload:
        return codec.decode_payload(self.payload, **kw)

    def json(self) -> Any:
        return json.loads(self.payload)


class Recorder:
    """Subscribes to filters and keeps every message."""

    def __init__(self, url: str, *filters: str):
        self.url = url
        self.filters = filters or ("spBv1.0/#",)
        self.messages: list[Message] = []
        self._client: aiomqtt.Client | None = None
        self._task: asyncio.Task | None = None

    async def __aenter__(self) -> Recorder:
        host, port = _hostport(self.url)
        self._client = aiomqtt.Client(host, port, identifier=f"rec-{id(self)}")
        await self._client.__aenter__()
        for f in self.filters:
            await self._client.subscribe(f, qos=1)
        self._task = asyncio.create_task(self._loop())
        return self

    async def _loop(self) -> None:
        async for m in self._client.messages:
            self.messages.append(Message(str(m.topic), bytes(m.payload), bool(m.retain)))

    async def __aexit__(self, *exc: Any) -> None:
        if self._task:
            self._task.cancel()
            with contextlib.suppress(BaseException):
                await self._task
        with contextlib.suppress(Exception):
            await self._client.__aexit__(None, None, None)

    def of_type(self, mt: str) -> list[Message]:
        return [m for m in self.messages if m.parsed and m.parsed.message_type == mt]

    async def wait_for(self, pred, timeout: float = 5.0) -> Message:
        for _ in range(int(timeout * 50)):
            for m in self.messages:
                if pred(m):
                    return m
            await asyncio.sleep(0.02)
        raise AssertionError(f"no matching message; got {[m.topic for m in self.messages]}")

    def clear(self) -> None:
        self.messages.clear()


@dataclass
class SimMetric:
    name: str
    datatype: str
    value: Any
    alias: int | None = None
    properties: dict[str, Any] = field(default_factory=dict)


class EdgeSim:
    """A scripted edge node: full control over seq, bdSeq and what is sent."""

    def __init__(self, url: str, group: str, node: str, bd_seq: int = 0):
        self.url, self.group, self.node = url, group, node
        self.bd_seq = bd_seq
        self.seq = 0
        self.client: aiomqtt.Client | None = None
        self.commands: list[Message] = []
        self._task: asyncio.Task | None = None

    def _ndeath(self) -> bytes:
        return codec.encode_payload([OutMetric(codec.BDSEQ_METRIC, "Int64", self.bd_seq)])

    async def connect(self) -> None:
        host, port = _hostport(self.url)
        will = aiomqtt.Will(codec.topic("NDEATH", self.group, self.node), self._ndeath(), qos=1)
        self.client = aiomqtt.Client(host, port, identifier=f"sim-{self.group}-{self.node}-{id(self)}", will=will)
        await self.client.__aenter__()
        await self.client.subscribe(codec.topic("NCMD", self.group, self.node), qos=1)
        await self.client.subscribe(codec.topic("DCMD", self.group, self.node, "+"), qos=1)
        self._task = asyncio.create_task(self._loop())

    async def _loop(self) -> None:
        async for m in self.client.messages:
            self.commands.append(Message(str(m.topic), bytes(m.payload)))

    async def close(self, *, death: bool = True) -> None:
        if death and self.client:
            await self.client.publish(codec.topic("NDEATH", self.group, self.node), self._ndeath(), qos=1)
        if self._task:
            self._task.cancel()
            with contextlib.suppress(BaseException):
                await self._task
        with contextlib.suppress(Exception):
            await self.client.__aexit__(None, None, None)

    def kill(self) -> None:
        """Drop the TCP connection without DISCONNECT, so the broker fires the will."""
        drop(self.client)

    async def send(self, mt: str, metrics: list[OutMetric], device: str | None = None,
                   seq: int | None = None) -> None:
        if seq is None:
            seq = self.seq
        self.seq = (seq + 1) % 256
        await self.client.publish(codec.topic(mt, self.group, self.node, device),
                                  codec.encode_payload(metrics, seq=seq), qos=0)

    async def nbirth(self, metrics: list[SimMetric]) -> None:
        out = [OutMetric(codec.BDSEQ_METRIC, "Int64", self.bd_seq),
               OutMetric(codec.REBIRTH_METRIC, "Boolean", False)]
        out += [OutMetric(m.name, m.datatype, m.value, alias=m.alias, properties=m.properties or None)
                for m in metrics]
        await self.send("NBIRTH", out, seq=0)

    async def dbirth(self, device: str, metrics: list[SimMetric]) -> None:
        await self.send("DBIRTH", [OutMetric(m.name, m.datatype, m.value, alias=m.alias,
                                             properties=m.properties or None) for m in metrics], device)

    def rebirth_requests(self) -> list[Message]:
        out = []
        for m in self.commands:
            if m.parsed and m.parsed.message_type == "NCMD":
                p = m.decode(known_names={codec.REBIRTH_METRIC: "Boolean"})
                if any(x.name == codec.REBIRTH_METRIC and x.value for x in p.metrics):
                    out.append(m)
        return out
