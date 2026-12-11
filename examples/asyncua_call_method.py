"""Call the Demo Add(x, y) and Echo(s) methods.

Usage:
    python asyncua_call_method.py [opc.tcp://localhost:4840]
"""
from __future__ import annotations

import asyncio
import sys

from asyncua import Client, ua


async def main(url: str) -> int:
    async with Client(url=url) as client:
        ns_idx = await client.get_namespace_index("urn:opcua-server:demo")
        demo = await client.nodes.objects.get_child([f"{ns_idx}:Demo"])
        add_node = await demo.get_child(f"{ns_idx}:Add")
        echo_node = await demo.get_child(f"{ns_idx}:Echo")

        a = ua.Variant(2.0, ua.VariantType.Double)
        b = ua.Variant(3.0, ua.VariantType.Double)
        result = await demo.call_method(add_node, a, b)
        print(f"Add(2, 3) = {result}")
        assert result == 5.0, f"expected 5.0, got {result}"

        msg = ua.Variant("hello opcua-server", ua.VariantType.String)
        result = await demo.call_method(echo_node, msg)
        print(f"Echo('hello opcua-server') = {result!r}")
        assert result == "hello opcua-server"
    return 0


if __name__ == "__main__":
    target = sys.argv[1] if len(sys.argv) > 1 else "opc.tcp://localhost:4840"
    sys.exit(asyncio.run(main(target)))
