# Keyence KV over Host Link

## Why

Keyence KV controllers are common in packaging, assembly and electronics lines, next to Keyence sensors and vision systems. Most have no OPC UA server. All with an Ethernet port speak Host Link (upper link), a documented text protocol.

## What Changes

- Connector kind `keyence`: an own C implementation of Host Link over TCP and UDP, with typed device addresses, batched reads, writes, operating mode and error number, address quarantine and write policies as for the other PLC kinds.
- Bridge `keyence-to-opcua`: declared points with scaling, write-back and poll rates.
- Edge PLC kind `keyence`.
- Emulator, unit and e2e tests, fuzz target, chaos run, fault harness, docs.

Not part of it: the high-speed counters `CTH`/`CTC`, device comments, monitor registration (`MWS`/`MWR`), expansion unit buffers, changing the PLC's mode, and serial Host Link.

No foreign library: the only one found is a Python package (MIT), used as a reference to check commands, limits and error codes. Nothing was checked against a real PLC.

## Impact

- Affected specs: keyence-connector (new), edge-runtime
- Affected code: `gw_keyence*.c`, `gw_kind_keyence*.c`, `gw_bridge_keyence_in.c`, schemas
