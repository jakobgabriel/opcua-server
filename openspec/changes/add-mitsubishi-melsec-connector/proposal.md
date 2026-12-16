# Proposal

## Why

Mitsubishi Electric controllers (MELSEC iQ-R, iQ-F/FX5, Q and L) run a large share of the
machines built in Asia, and many of them sit next to the Siemens, Rockwell, Beckhoff and Omron
PLCs the gateway already reads. Most have no OPC UA server; iQ-R needs an extra module for one.
Every MELSEC Ethernet port and module speaks the MELSEC communication protocol (MC protocol,
SLMP on newer CPUs) once a port is opened for it. The gateway should read and write MELSEC
devices, the way it handles FINS, ADS and S7, and an edge should be able to run next to one
Mitsubishi PLC.

No maintained open-source C library for the MC protocol exists; there are implementations in
Java (Apache PLC4X), C#, Rust and Python. The binary 3E/4E frames are a simple
request/response protocol, so the connector gets its own small C implementation, like FINS and
ADS. That adds no build dependency and keeps the connector a self-contained module.

## What Changes

- Connector kind `melsec` (own C implementation of the MC protocol, binary 3E and 4E frames,
  over TCP and UDP):
  - Addresses are MELSEC devices: `D100`, `D100:float32`, `M10`, `X1F`, `W1A:int32`, `ZR100`,
    `D10.A` (a bit of a word), `TN0`/`CN0` (timer and counter current values) and `TS0`/`CC0`
    (contacts and coils), for the bit devices X Y M L F V S SM B SB DX DY and the word devices
    D SD W SW R ZR Z.
  - `series` picks the request format: `ql` (Q, L), `iqr` (4-byte device numbers, 2-byte
    codes) or `fx5` (octal X and Y).
  - Types: bool, int16, uint16, int32, uint32, int64, uint64, float32, float64, bcd16, bcd32
    and string<n>. 32- and 64-bit values default to MELSEC's word order (low word first,
    `cdab`); the connector and each address can change it.
  - Reads are batched: addresses of one device, up to `max_gap` words apart, are read with one
    Batch Read of at most `max_words` words; bits of bit devices in words of 16 points. A
    request the PLC refuses is retried address by address.
  - Writes use Batch Write: bools of bit devices in bit units, everything else in word units.
    Bits of word devices and timer and counter contacts and coils are read-only.
  - On connect the connector reads the CPU model. It reads the operating status (SD203) every
    `status_interval_ms`. A CPU in STOP or PAUSE degrades the connector and makes values read
    `uncertain`.
  - Repeated timeouts degrade the connector and, after `reconnect_after_timeouts`, reconnect.
    4E frames match answers by serial number; with 3E over TCP a timeout opens a fresh
    connection before the next request, so a late answer is never taken for another.
- Bridge `melsec-to-opcua`: declared points become OPC UA variables under
  `Hub/MELSEC/<connector>/…`, polled, with scaling, unit and write-back. It is a self-contained
  module.
- Edges: an edge's PLC can be of kind `melsec`. Its points are published with `melsec-to-opcua`.
- Tests:
  - unit tests for the codec;
  - a fuzz target for the address parser, values and every frame parser;
  - a misbehaving MELSEC PLC in the chaos run;
  - a MELSEC emulator (Python standard library only) for the e2e tests, its framing and device
    codes checked against the source of the independent `pymcprotocol` client: 3E and 4E, TCP
    and UDP, the Q/L and iQ-R request formats, word and bit units, error injection;
  - the PLC fault harness (`ci/plc_faults.py`) gains a MELSEC PLC.

## Impact

- New:
  - `gw_melsec.[ch]`, `gw_melsec_frame.c` (codec), `gw_kind_melsec.[ch]`,
    `gw_kind_melsec_io.c`, `gw_bridge_melsec_in.c`;
  - the connector schema `melsec.json`;
  - the docs page `docs/mitsubishi-melsec.md`;
  - the fixture `tests/fixtures/melsec_emulator.py`, `ci/chaos/melsec_chaos.py`;
  - `fuzz_melsec`.
- Changed: the bridge types and the edge PLC kinds gain `melsec`, in the config schema and the
  OpenAPI document.
- No new build or runtime dependencies. No change to the other kinds or bridges.
