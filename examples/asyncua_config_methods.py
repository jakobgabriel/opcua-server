"""Call config-driven methods (see config/api.json's "methods" block).

Demonstrates a `write_node` method whose effect is visible on the target node —
proving config methods are real OPC UA methods.

Usage:
    python asyncua_config_methods.py [opc.tcp://localhost:4840]
"""
from __future__ import annotations

import asyncio
import sys

from asyncua import Client, ua


async def main(url: str) -> int:
    async with Client(url=url) as client:
        ns = await client.get_namespace_index("urn:opcua-ramp:demo")
        demo = await client.nodes.objects.get_child([f"{ns}:Demo"])

        # `add` template
        add = await demo.get_child(f"{ns}:Add")
        result = await demo.call_method(
            add,
            ua.Variant(2.0, ua.VariantType.Double),
            ua.Variant(3.0, ua.VariantType.Double),
        )
        print(f"Add(2, 3) = {result}")
        assert result == 5.0

        # `write_node` template -> writes to the writable Setpoint node.
        # The writable nodeset loads at ns=3 with config/api.json.
        setpoint = client.get_node("ns=3;i=2001")
        set_setpoint = await demo.get_child(f"{ns}:SetSetpoint")
        status = await demo.call_method(
            set_setpoint, ua.Variant(42.5, ua.VariantType.Double)
        )
        print(f"SetSetpoint(42.5) -> status={status!r}")

        value = await setpoint.read_value()
        print(f"Setpoint read-back = {value}")
        assert value == 42.5, value

        # `set_constant` template -> resets it to 0.
        reset = await demo.get_child(f"{ns}:ResetSetpoint")
        await demo.call_method(reset)
        value = await setpoint.read_value()
        print(f"Setpoint after ResetSetpoint = {value}")
        assert value == 0.0, value
    return 0


if __name__ == "__main__":
    target = sys.argv[1] if len(sys.argv) > 1 else "opc.tcp://localhost:4840"
    sys.exit(asyncio.run(main(target)))
