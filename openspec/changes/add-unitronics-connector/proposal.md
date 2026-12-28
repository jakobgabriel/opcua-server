# Unitronics Vision and Samba over PCOM

## Why

Unitronics Vision and Samba controllers, PLC and panel in one, run many small machines. They have no OPC UA server. With an Ethernet port they speak PCOM/TCP.

## What Changes

- Connector kind `unitronics`: an own C implementation of PCOM/TCP, with typed addresses for bits, integers, longs, double words, floats, inputs, outputs, timers and counters, batched reads, writes, address quarantine and write policies as for the other PLC kinds.
- Bridge `unitronics-to-opcua`: declared points with scaling, write-back and poll rates.
- Edge PLC kind `unitronics`.
- Emulator, unit and e2e tests, fuzz target, chaos run, fault harness, docs.

Not part of it: data tables, writes to system floats, timers and counters, the PLC's clock, its run state, starting and stopping it, serial PCOM, and UniStream controllers.

No foreign library: the PCOM modules of Wireshark, Scapy and Metasploit (by one author) and an independent Python client were read to check messages, commands and operand codes; no code was taken from them. The manufacturer's description could not be reached. Nothing was checked against a real PLC.

## Impact

- Affected specs: unitronics-connector (new), edge-runtime
- Affected code: the module `server/connectors/unitronics`, schemas
