# Proposal

## Why

Omron controllers (CS1, CJ1/CJ2, CP1, NJ/NX with FINS enabled) are common on packaging,
assembly and process lines. Older CPUs have no OPC UA server, and newer ones expose OPC UA only
with extra configuration. Every Omron Ethernet unit and built-in Ethernet port speaks FINS
(Factory Interface Network Service) on port 9600, over TCP or UDP. The gateway should read and
write Omron memory areas, the way it already handles Modbus, S7 and ADS, and an edge should be
able to run next to one Omron PLC.

The open-source FINS libraries are small and unevenly maintained: libfins (MIT, C) and several
Python packages. FINS is a simple request/response protocol, so the connector gets its own small
C implementation, like ADS and S7CommPlus. That adds no build dependency and keeps the connector
a self-contained module.

## What Changes

- Connector kind `fins` (own C implementation of FINS/TCP and FINS/UDP):
  - Addresses are Omron memory addresses: `D100`, `D100:float32`, `CIO0.05`, `W10.3`, `H5`,
    `A100`, `E0_100` (EM bank 0), `T0`/`C0` (timer and counter present values) and
    `TF0`/`CF0` (completion flags).
  - Types: bool, int16, uint16, int32, uint32, int64, uint64, float32, float64, bcd16, bcd32
    and string<n>. 32- and 64-bit values default to Omron's word order (low word first,
    `cdab`); the connector and each address can change it.
  - Reads are batched: addresses in one memory area, up to `max_gap` words apart, are read
    with one Memory Area Read request of at most `max_words` words. A request the PLC refuses
    is retried address by address, so one bad address does not fail its neighbours.
  - Writes use Memory Area Write. A bit is written with the area's bit code, without a
    read-modify-write.
  - On connect the connector reads the CPU model (Controller Data Read) and logs it. It reads
    the CPU's operating mode (Controller Status Read) every `status_interval_ms`. A CPU in
    PROGRAM mode degrades the connector and makes values read `uncertain`.
  - Responses are matched by service id. A late reply is dropped. Repeated timeouts degrade
    the connector and, after `reconnect_after_timeouts`, reconnect.
- Bridge `fins-to-opcua`: declared points become OPC UA variables under `Hub/FINS/<connector>/…`,
  polled, with scaling, unit and write-back. It is a self-contained module.
- Edges: an edge's PLC can be of kind `fins`. Its points are published with `fins-to-opcua`.
- Tests:
  - unit tests for the codec;
  - a fuzz target for the address parser and every frame parser;
  - a misbehaving FINS server in the chaos run;
  - a FINS emulator (Python standard library only) for the e2e tests, checked against the source of two
    independent client implementations: memory areas, TCP node handshake, UDP, CPU data and
    status, error injection.

## Impact

- New:
  - `gw_fins.[ch]` (codec), `gw_kind_fins.c`, `gw_bridge_fins_in.c`;
  - the connector schema `fins.json`;
  - the docs page `docs/omron-fins.md`;
  - the fixture `tests/fixtures/fins_emulator.py`;
  - `fuzz_fins`.
- Changed: the edge PLC kinds gain `fins`, in the config schema and the OpenAPI document.
- No new build or runtime dependencies. No change to the other kinds or bridges.
