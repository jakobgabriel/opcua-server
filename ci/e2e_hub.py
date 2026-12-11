#!/usr/bin/env python3
"""End-to-end check of server + hub + MQTT broker.

1. The hub is ready.
2. An MQTT connector and two routes are created through the REST API.
3. A value published to MQTT is read back over OPC UA.
4. A value written over OPC UA is published to MQTT.
5. Bridge round trip with the configs in examples/bridges/: a tag under Objects/Hub/Line1 ->
   Sparkplug edge (opcua-to-sparkplug) -> Sparkplug host (sparkplug-to-opcua) -> OPC UA nodes ->
   MQTT (opcua-to-mqtt) -> the broker. Value and quality must arrive within 1 s. The fourth
   example (mqtt-to-opcua with a command) is started and checked too.
6. With --throughput SECONDS: 1000 tag changes/s from MQTT reach an OPC UA
   subscription with nothing lost.

Usage:
  e2e_hub.py --hub http://localhost:8080 --token T --opcua opc.tcp://localhost:4840 \
             --mqtt-host localhost --mqtt-port 1883 --broker-url-for-hub mqtt://mosquitto:1883
"""

from __future__ import annotations

import argparse
import asyncio
import json
import sys
import time
from pathlib import Path

import aiomqtt
import httpx
from asyncua import Client, ua

HUB_NS = "urn:opcua-server:hub"
EXAMPLES = Path(__file__).resolve().parents[1] / "examples" / "bridges"
ROUND_TRIP_LIMIT_S = 1.0


def step(msg: str) -> None:
    print(f"==> {msg}", flush=True)


async def wait_ready(api: httpx.AsyncClient, timeout: float) -> None:
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        try:
            r = await api.get("/readyz")
            if r.status_code == 200:
                return
            last = r.text
        except httpx.TransportError as exc:
            last = str(exc)
        await asyncio.sleep(1)
    raise SystemExit(f"FAIL: hub not ready after {timeout}s: {last}")


async def wait_running(api: httpx.AsyncClient, cid: str, timeout: float = 30) -> None:
    deadline = time.monotonic() + timeout
    st = {}
    while time.monotonic() < deadline:
        st = (await api.get(f"/api/v1/connectors/{cid}/status")).json()
        if st["state"] == "running":
            return
        await asyncio.sleep(0.2)
    raise SystemExit(f"FAIL: connector {cid} is {st.get('state')}: {st.get('last_error')}")


def ok(r: httpx.Response, *codes: int) -> dict:
    if r.status_code not in codes:
        raise SystemExit(f"FAIL: {r.request.method} {r.request.url} -> {r.status_code} {r.text}")
    return r.json() if r.content else {}


async def until(fn, timeout: float, what: str):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        res = await fn()
        if res:
            return res
        await asyncio.sleep(0.1)
    raise SystemExit(f"FAIL: timed out waiting for {what}")


async def basic(args, api: httpx.AsyncClient, ua_client: Client, ns: int) -> None:
    step("create MQTT connector, tags and routes via REST")
    ok(await api.post("/api/v1/connectors", json={
        "id": "broker1", "kind": "mqtt", "config": {"broker_url": args.broker_url_for_hub}}), 201)
    await wait_running(api, "broker1")
    ok(await api.post("/api/v1/tags", json={"name": "E2E/Speed", "datatype": "double", "unit": "m/min"}), 201)
    ok(await api.post("/api/v1/tags", json={"name": "E2E/Setpoint", "datatype": "int32"}), 201)
    ok(await api.post("/api/v1/routes", json={
        "id": "speed-in", "source": "broker1:e2e/line1/speed", "target": "tag:E2E/Speed"}), 201)
    ok(await api.post("/api/v1/routes", json={
        "id": "setpoint-out", "source": "tag:E2E/Setpoint", "target": "broker1:e2e/line1/setpoint",
        "retain": True}), 201)
    await asyncio.sleep(1)

    step("publish to MQTT, read over OPC UA")
    async with aiomqtt.Client(args.mqtt_host, args.mqtt_port) as mq:
        await mq.publish("e2e/line1/speed", json.dumps({"value": 42.5}), qos=1)
    node = ua_client.get_node(ua.NodeId("E2E/Speed", ns))

    async def speed():
        return (await node.read_value()) == 42.5

    await until(speed, 10, "E2E/Speed == 42.5 over OPC UA")
    print("    OPC UA read E2E/Speed = 42.5")

    step("write over OPC UA, observe the MQTT publish")
    await ua_client.get_node(ua.NodeId("E2E/Setpoint", ns)).write_value(
        ua.DataValue(ua.Variant(7, ua.VariantType.Int32)))
    async with aiomqtt.Client(args.mqtt_host, args.mqtt_port) as mq:
        await mq.subscribe("e2e/line1/setpoint", qos=1)
        async with asyncio.timeout(10):
            async for msg in mq.messages:
                body = json.loads(msg.payload)
                if body["value"] == 7:
                    print(f"    MQTT e2e/line1/setpoint = {body}")
                    break


async def wait_bridge(api: httpx.AsyncClient, bid: str, timeout: float = 30) -> dict:
    deadline = time.monotonic() + timeout
    st: dict = {}
    while time.monotonic() < deadline:
        st = (await api.get(f"/api/v1/bridges/{bid}")).json()
        if st.get("state") == "running":
            return st
        await asyncio.sleep(0.2)
    raise SystemExit(f"FAIL: bridge {bid} is {st.get('state')}: {st.get('reason')}")


def example(name: str) -> dict:
    return json.loads((EXAMPLES / f"{name}.json").read_text())


async def bridges(args, api: httpx.AsyncClient, ua_client: Client, ns: int) -> None:
    step("bridges: Sparkplug connectors and the examples/bridges configs")
    for spec in ({"id": "spb-edge", "kind": "sparkplug",
                  "config": {"broker_url": args.broker_url_for_hub, "role": "edge",
                             "group_id": "Plant1", "edge_node_id": "Hub"}},
                 {"id": "spb-host", "kind": "sparkplug",
                  "config": {"broker_url": args.broker_url_for_hub, "role": "host", "host_id": "e2e"}}):
        ok(await api.post("/api/v1/connectors", json=spec), 201)
        await wait_running(api, spec["id"])
    for name in ("Speed", "Setpoint"):  # config/hub.json already defines Line1/Speed
        ok(await api.post("/api/v1/tags", json={"name": f"Line1/{name}", "datatype": "double",
                                                "access": "readwrite", "value": 1.0}), 201, 409)
    for name in ("sparkplug-to-opcua", "opcua-to-sparkplug", "opcua-to-mqtt", "mqtt-to-opcua"):
        spec = example(name)
        if name == "opcua-to-mqtt":
            # its root (Objects/Hub/Sparkplug/Plant1) appears once the DBIRTH has arrived
            async def births():
                return (await api.get("/api/v1/tags/Sparkplug/Plant1/Hub/Line1/Speed")).status_code == 200
            await until(births, 15, "the Sparkplug/Plant1 nodes from the DBIRTH")
        ok(await api.post("/api/v1/bridges", json=spec), 201)
        await wait_bridge(api, spec["id"])
        print(f"    {name}: {spec['id']} running")

    step("round trip: OPC UA -> Sparkplug edge -> host -> OPC UA -> MQTT")
    async with aiomqtt.Client(args.mqtt_host, args.mqtt_port) as mq:
        await mq.subscribe("uns/#", qos=1)
        latest: dict[str, dict] = {}

        async def collect():
            async for msg in mq.messages:
                t = str(msg.topic)
                if t.endswith("/Line1/Speed") and msg.payload:
                    latest[t] = {**json.loads(msg.payload), "_at": time.monotonic()}

        reader = asyncio.create_task(collect())
        try:
            await until(lambda: asyncio.sleep(0, bool(latest)), 30, "the bridged Speed topic under uns/")
            topic = next(iter(latest))
            print(f"    topic {topic}")
            for value, quality in ((42.5, "good"), (43.5, "uncertain"), (44.5, "good")):
                t0 = time.monotonic()
                ok(await api.put("/api/v1/tags/Line1/Speed/value", json={"value": value, "quality": quality}), 200)

                def arrived(v=value, q=quality):
                    m = latest.get(topic) or {}
                    return m.get("value") == v and m.get("quality", "good") == q

                await until(lambda: asyncio.sleep(0, arrived()), 5, f"{value}/{quality} on {topic}")
                took = latest[topic]["_at"] - t0
                print(f"    {value} ({quality}) arrived after {took * 1000:.0f} ms")
                if took > ROUND_TRIP_LIMIT_S:
                    raise SystemExit(f"FAIL: round trip took {took:.2f}s (limit {ROUND_TRIP_LIMIT_S}s)")
        finally:
            reader.cancel()

        step("mqtt-to-opcua example: topic -> node, command -> MQTT request")
        await mq.publish("factory/line2/temperature", json.dumps(21.5), qos=1)
        node = ua_client.get_node(ua.NodeId("UNS/factory/line2/temperature", ns))

        async def temp():
            try:
                return (await node.read_value()) == 21.5
            except ua.UaError:
                return False

        await until(temp, 10, "UNS/factory/line2/temperature == 21.5")
        await mq.subscribe("factory/cmd/line2/reset", qos=1)

        async def answer():
            async for msg in mq.messages:
                if str(msg.topic) == "factory/cmd/line2/reset":
                    req = json.loads(msg.payload)
                    await mq.publish("factory/cmd/line2/reset/ack", json.dumps({"id": req["id"], "status": "Good"}))
                    return req

        responder = asyncio.create_task(answer())
        obj = ua_client.get_node(ua.NodeId("folder:UNS/Line2", ns))
        await obj.call_method(ua.NodeId("method:UNS/Line2/Reset", ns), ua.Variant("e2e", ua.VariantType.String))
        req = await asyncio.wait_for(responder, 5)
        if req.get("args") != {"reason": "e2e"}:
            raise SystemExit(f"FAIL: unexpected command request {req}")
        print(f"    Reset() published {req} and returned Good")


class Counter:
    def __init__(self):
        self.values: dict[str, list[float]] = {}

    def datachange_notification(self, node, val, data):
        if val is not None:
            self.values.setdefault(node.nodeid.Identifier, []).append(val)


async def throughput(args, api: httpx.AsyncClient, ua_client: Client, ns: int) -> None:
    n_tags, rate, seconds = 100, 1000, args.throughput
    per_tag = rate // n_tags
    step(f"throughput: {rate} changes/s over {n_tags} tags for {seconds}s (MQTT -> tag -> OPC UA)")
    for i in range(n_tags):
        ok(await api.post("/api/v1/tags", json={"name": f"Load/T{i:03d}", "datatype": "double"}), 201)
    ok(await api.post("/api/v1/routes", json={"id": "load", "source": "broker1:e2e/load/+",
                                              "target": "tag:Load", "tag_template": "{tag}/{1}"}), 201)
    await asyncio.sleep(1)

    counter = Counter()
    sub = await ua_client.create_subscription(100, counter)
    nodes = [ua_client.get_node(ua.NodeId(f"Load/T{i:03d}", ns)) for i in range(n_tags)]
    await sub.subscribe_data_change(nodes, queuesize=50, sampling_interval=0)
    await asyncio.sleep(1)
    counter.values.clear()

    sent = 0
    start = time.monotonic()
    async with aiomqtt.Client(args.mqtt_host, args.mqtt_port, max_inflight_messages=1000) as mq:
        for tick in range(seconds * per_tag):
            target = start + (tick + 1) / per_tag
            for i in range(n_tags):
                await mq.publish(f"e2e/load/T{i:03d}", str(float(tick + 1)), qos=0)
                sent += 1
            delay = target - time.monotonic()
            if delay > 0:
                await asyncio.sleep(delay)
    elapsed = time.monotonic() - start
    expected = seconds * per_tag

    async def complete():
        return all(len(counter.values.get(f"Load/T{i:03d}", [])) >= expected for i in range(n_tags))

    try:
        await until(complete, 15, "all values over OPC UA")
    except SystemExit:
        pass
    received = sum(len(v) for v in counter.values.values())
    missing = {k: expected - len(v) for k, v in counter.values.items() if len(v) < expected}
    missing.update({f"Load/T{i:03d}": expected for i in range(n_tags) if f"Load/T{i:03d}" not in counter.values})
    route = (await api.get("/api/v1/routes/load")).json()
    print(f"    sent {sent} in {elapsed:.1f}s ({sent / elapsed:.0f}/s), received {received} over OPC UA, "
          f"route forwarded={route['forwarded']} dropped={route['dropped']}")
    if missing:
        raise SystemExit(f"FAIL: {sum(missing.values())} values missing, e.g. {list(missing.items())[:5]}")
    if sent / elapsed < rate * 0.9:
        raise SystemExit(f"FAIL: could only publish {sent / elapsed:.0f}/s")


async def main() -> None:
    p = argparse.ArgumentParser()
    p.add_argument("--hub", default="http://localhost:8080")
    p.add_argument("--token", required=True)
    p.add_argument("--opcua", default="opc.tcp://localhost:4840")
    p.add_argument("--mqtt-host", default="localhost")
    p.add_argument("--mqtt-port", type=int, default=1883)
    p.add_argument("--broker-url-for-hub", default="mqtt://mosquitto:1883",
                   help="the broker as the hub sees it")
    p.add_argument("--throughput", type=int, default=0, metavar="SECONDS")
    p.add_argument("--ready-timeout", type=float, default=90)
    args = p.parse_args()

    async with httpx.AsyncClient(base_url=args.hub, headers={"Authorization": f"Bearer {args.token}"},
                                 timeout=10) as api:
        step("wait for /readyz")
        await wait_ready(api, args.ready_timeout)
        ua_client = Client(args.opcua, timeout=10)
        await ua_client.connect()
        try:
            ns = await ua_client.get_namespace_index(HUB_NS)
            await basic(args, api, ua_client, ns)
            await bridges(args, api, ua_client, ns)
            if args.throughput:
                await throughput(args, api, ua_client, ns)
        finally:
            await ua_client.disconnect()
    step("hub e2e PASS")


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
