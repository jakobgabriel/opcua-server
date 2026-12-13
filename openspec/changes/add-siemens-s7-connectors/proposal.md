# Proposal

## Why

Siemens controllers are the largest installed base in European plants, and many of them have no
OPC UA server, or one that is not licensed or not configured. The gateway can reach them today
only through a third-party OPC UA server or a Modbus mapping someone has to program into the PLC.
Two protocols cover the fleet:

- **S7 communication (S7comm)**: S7-300/400, ET 200 CPUs, LOGO!, and S7-1200/1500 with PUT/GET
  access enabled. Absolute addresses (`DB10.DBD4`, `M0.1`). Open-source C library: snap7
  (LGPL-3.0).
- **S7CommPlus**: the native protocol of S7-1200/1500, needed where PUT/GET is off and data
  blocks are "optimized" (no absolute addresses). Symbolic access (`"Line1".Speed`), TLS on
  current firmware, PLC password (legitimation). No C library exists; the MIT-licensed Python
  implementation `s7commplus` (client and PLC emulator) is the reference to port from.

## What Changes

- Connector kind `s7` (snap7):
  - Siemens address syntax with an optional type: `DB10.DBX0.1`, `DB10.DBW2:int`,
    `DB10.DBD4:real`, `MB10`, `IW64`, `QX0.3`, `DB1.DBB20:string[16]`, `T5`, `C3`.
  - Types: S7 elementary types (BOOL … LREAL, CHAR, STRING[n], WSTRING[n], DATE, TIME, TOD, S5TIME,
    DATE_AND_TIME, DTL).
  - Reads are batched: adjacent addresses merge, and up to 20 ranges go into one PDU-sized
    multi-read.
  - Item errors make only that value bad; timeouts degrade, then reconnect; a lost connection
    reconnects with backoff.
  - CPU in STOP degrades the connector and makes values uncertain.
  - `browse` lists data blocks with their sizes, and `describe` reports the CPU identity and
    operating state.
- Connector kind `s7plus` (own C implementation of S7CommPlus):
  - TLS 1.3 (OpenSSL) and password legitimation.
  - Symbolic browse of the PLC tag tree, and read/write by symbol.
  - Supported PLCs: S7-1200 FW ≥ 4.3 and S7-1500 FW ≥ 2.9 with TLS. Unencrypted V1 is supported
    for the emulator and old firmware that accepts it; legacy session-key firmware is out of
    scope.
- Bridges: `s7-to-opcua` and `s7plus-to-opcua`, each a self-contained module (no code shared
  with `modbus-to-opcua`), publish
  declared points as OPC UA variables, with batched polling, scaling and write-back.
- Build: `ci/build-snap7.sh` builds snap7 as a shared library (dynamic linking, as the LGPL
  requires). The `s7` kind is compiled when snap7 is found. `s7plus` needs only OpenSSL.
- Tests:
  - unit tests and fuzz targets for both address/value codecs;
  - e2e against snap7's server (in-process) and the `s7commplus` emulator (V1 and TLS);
  - chaos with an S7 peer that answers wrong.

## Impact

- New: `gw_s7.[ch]`, `gw_kind_s7.c`, `gw_s7plus*.c`, connector schemas `s7.json`/`s7plus.json`,
  docs `docs/siemens-s7.md`.
- Docker image: libsnap7.so (+ license texts).
- No change to existing kinds; `modbus-to-opcua` keeps its spec.
