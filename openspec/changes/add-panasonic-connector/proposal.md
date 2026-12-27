# Panasonic FP over MEWTOCOL-COM

## Why

Panasonic FP controllers are common in small assembly machines, feeders and electronics lines. Many have no OPC UA server. All with an Ethernet port, and older ones behind a serial device server, speak MEWTOCOL-COM, a text protocol.

## What Changes

- Connector kind `panasonic`: an own C implementation of MEWTOCOL-COM over TCP and UDP, with typed device addresses, standard and expansion frames, batched reads, writes, operating mode and self-diagnostic error, address quarantine and write policies as for the other PLC kinds.
- Bridge `panasonic-to-opcua`: declared points with scaling, write-back and poll rates.
- Edge PLC kind `panasonic`.
- Emulator, unit and e2e tests, fuzz target, chaos run, fault harness, docs.

Not part of it: MEWTOCOL7, the binary MEWTOCOL-DAT, monitor registration (`MC`/`MD`/`MG`), system registers, program transfer, changing the PLC's mode, passwords, and serial ports without a device server.

No foreign library: independent Node.js clients were read to check commands, frame lengths and error codes; no code was taken from them. Nothing was checked against a real PLC.

## Impact

- Affected specs: panasonic-connector (new), edge-runtime
- Affected code: `gw_panasonic*.c`, `gw_kind_panasonic*.c`, `gw_bridge_panasonic_in.c`, schemas
