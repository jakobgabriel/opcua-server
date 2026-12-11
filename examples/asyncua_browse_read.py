"""Browse the Demo namespace and read each simulator variable.

Usage:
    python asyncua_browse_read.py [opc.tcp://localhost:4840]
"""
from __future__ import annotations

import asyncio
import sys

from asyncua import Client


async def main(url: str) -> int:
    async with Client(url=url) as client:
        ns_idx = await client.get_namespace_index("urn:opcua-server:demo")
        demo = await client.nodes.objects.get_child([f"{ns_idx}:Demo"])
        print(f"connected to {url} (demo namespace index={ns_idx})")

        children = await demo.get_children()
        for ch in children:
            bn = await ch.read_browse_name()
            node_class = await ch.read_node_class()
            try:
                val = await ch.read_value()
                print(f"  {bn.Name:<12} [{node_class.name}] = {val!r}")
            except Exception as e:
                print(f"  {bn.Name:<12} [{node_class.name}] (no value: {e})")
    return 0


if __name__ == "__main__":
    target = sys.argv[1] if len(sys.argv) > 1 else "opc.tcp://localhost:4840"
    sys.exit(asyncio.run(main(target)))
