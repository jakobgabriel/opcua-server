"""Subscribe to Demo/Sine and print updates until N samples are received.

Usage:
    python asyncua_subscribe.py [opc.tcp://localhost:4840] [count=10]
"""
from __future__ import annotations

import asyncio
import sys

from asyncua import Client


class Handler:
    def __init__(self, target: int):
        self._target = target
        self._count = 0
        self.done = asyncio.Event()

    def datachange_notification(self, node, value, data):
        self._count += 1
        print(f"[{self._count:>3}] {node} = {value}")
        if self._count >= self._target:
            self.done.set()


async def main(url: str, count: int) -> int:
    async with Client(url=url) as client:
        ns_idx = await client.get_namespace_index("urn:opcua-server:demo")
        sine = await client.nodes.objects.get_child([f"{ns_idx}:Demo", f"{ns_idx}:Sine"])

        handler = Handler(count)
        sub = await client.create_subscription(200, handler)
        await sub.subscribe_data_change(sine)
        try:
            await asyncio.wait_for(handler.done.wait(), timeout=15)
        finally:
            await sub.delete()
    return 0


if __name__ == "__main__":
    target = sys.argv[1] if len(sys.argv) > 1 else "opc.tcp://localhost:4840"
    n = int(sys.argv[2]) if len(sys.argv) > 2 else 10
    sys.exit(asyncio.run(main(target, n)))
