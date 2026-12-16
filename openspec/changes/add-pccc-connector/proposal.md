# Proposal

## Why

Many plants still run machines on Allen-Bradley SLC 500 and MicroLogix processors: packaging,
mixers, conveyors and utilities built before Logix. They have no OPC UA server and no tag names;
their memory is data files (`N7:0`, `F8:2`, `T4:0.ACC`), reached with PCCC. The `cip` kind
addresses Logix tags by name and cannot read them, and the roadmap
(`docs/industrial-protocols.md`, rank 3) lists "PCCC (PLC-5, SLC, MicroLogix) not yet".

On Ethernet, PCCC is carried by EtherNet/IP: the CIP service Execute PCCC (0x4B) on the PCCC
object (class 0x67), either over a CIP class 3 connection (Forward Open, as RSLinx does) or as
unconnected messages. A client needs only the encapsulation, the common packet format, Forward
Open and Close, and three PCCC functions: protected typed logical read (0xA2), write (0xAA) and
masked write (0xAB). That is small, so the connector gets its own C implementation, like
MELSEC, FINS, ADS and BACnet, instead of libplctag. It adds no build dependency and keeps the
connector a self-contained, fuzzed module. It shares no code with the `cip` kind.

## What Changes

- Connector kind `pccc` (own C implementation, EtherNet/IP over TCP, port 44818):
  - Addresses are data files as in RSLogix 500: `N7:0`, `N7:0/3`, `B3/28` (bit across the
    file), `F8:2`, `L9:0`, `ST10:1`, `A11:0`, `S:1`, `O:0/2`, `I:1.2/3` (slot, word, bit),
    `T4:0.ACC`, `T4:0/DN`, `C5:0.PRE`, `R6:0.POS`. File and element numbers up to 999.
  - `connected: true` (default) opens a CIP connection with Forward Open and sends every request
    over it (SendUnitData); `false` sends unconnected messages (SendRRData). A refused Forward
    Open says to set `connected` to false.
  - Reads are batched per file: elements up to `max_gap` apart are read with one typed read of at
    most `max_bytes` (236) bytes; whole elements are read and members and bits taken from them.
    A batch the processor refuses is read one by one.
  - Writes use the typed write; bits use the masked write so the other bits are kept. Inputs, the
    status file, T/C/R status bits and bits of an `L` are read-only.
  - The processor's identity is logged at connect. The status word S:1 is read every
    `status_interval_ms`: outside run mode, or with a major fault, the connector is degraded and
    values are `uncertain`.
  - Late replies are dropped by sender context or sequence count; a reply with another PCCC
    transaction number ends the connection. Repeated timeouts degrade the connector and, after
    `reconnect_after_timeouts`, count as a lost connection. A connection the processor closed is
    reopened once and the request repeated, at most every 5 s.
- Bridge `pccc-to-opcua`: declared points become OPC UA variables under `Hub/PCCC/<connector>/…`,
  polled, with scaling, unit and write-back. It is a self-contained module.
- Edges: an edge's PLC can be of kind `pccc`. Its points are published with `pccc-to-opcua`.
- Tests:
  - unit tests for the codec;
  - a fuzz target for addresses, values and every packet parser;
  - a misbehaving processor in the chaos run (a corrupting proxy and a garbage processor);
  - a PCCC emulator (Python standard library only) for the e2e tests: sessions, Forward Open,
    connected and unconnected messages, identity, typed reads, writes and masked writes on 13
    data files, S:1 with mode and fault, a mode without connections and a small reply size;
  - the PLC fault harness (`ci/plc_faults.py`) gains a PCCC processor.

## Impact

- New:
  - `gw_pccc.[ch]`, `gw_pccc_frame.c` (codec), `gw_kind_pccc.[ch]`, `gw_kind_pccc_io.c`,
    `gw_bridge_pccc_in.c`;
  - the connector schema `pccc.json`;
  - the docs page `docs/allen-bradley-pccc.md`;
  - the fixture `tests/fixtures/pccc_emulator.py`, `ci/chaos/pccc_chaos.py`;
  - `fuzz_pccc`.
- Changed: the bridge types and the edge PLC kinds gain `pccc`, in the config schema and the
  OpenAPI document.
- No new build or runtime dependencies. No change to the other kinds or bridges.
- Not included: PLC-5 (other addressing and functions), DH+ routing through a ControlLogix
  backplane, and PCCC over serial DF1.
