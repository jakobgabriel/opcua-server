# Saia PCD over Ether-S-Bus

## Why

Saia PCD controllers run heating, ventilation, water and energy plants, and machines. Older ones have no OPC UA server. All with Ethernet speak Ether-S-Bus, and those without can be reached through one that does.

## What Changes

- Connector kind `saia`: an own C implementation of Ether-S-Bus over UDP, with typed addresses for registers, flags, inputs, outputs, timers, counters and data blocks, the PCD's own floating point format, batched reads, writes, CPU status, address quarantine and write policies as for the other PLC kinds.
- Bridge `saia-to-opcua`: declared points with scaling, write-back and poll rates.
- Edge PLC kind `saia`.
- Emulator, unit and e2e tests, fuzz target, chaos run, fault harness, docs.

Not part of it: writes to data blocks, texts, the PCD's clock, system registers, display registers, starting and stopping the CPU, passwords, and serial S-Bus without a gateway.

No foreign library: Wireshark's dissector and two independent clients were read to check telegrams, commands and codes; no code was taken from them. Captured telegrams from the documentation of one of them are test vectors. Nothing was checked against a real PLC.

## Impact

- Affected specs: saia-connector (new), edge-runtime
- Affected code: the module `server/connectors/saia`, schemas
