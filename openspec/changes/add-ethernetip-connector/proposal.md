# Proposal

## Why

EtherNet/IP is the second-largest industrial Ethernet. Allen-Bradley ControlLogix, CompactLogix
and Micro800 controllers are common in North American plants and in machines built for them,
and Omron NJ/NX controllers expose their variables through the same CIP tag services. Older
Logix controllers have no OPC UA server; newer ones need an extra module or licence. The
gateway should read and write Logix tags by name, list them, and run next to one controller as
an edge, as it already does for S7, ADS, FINS and Modbus.

The assessment in `industrial-protocols.md` proposed libplctag. The tag services the gateway
needs (Read/Write Tag, fragmented reads, bit writes, Multiple Service Packet, the tag list and
UDT templates) are a small, well-documented part of CIP. An own C implementation, like ADS,
S7CommPlus and FINS, adds no build dependency, keeps the connector a self-contained module, and
lets every length read from the network be checked and fuzzed in our code.

## What Changes

- Connector kind `cip` (own C implementation of EtherNet/IP explicit messaging, unconnected):
  - Encapsulation over TCP 44818: RegisterSession, SendRRData, UnRegisterSession.
  - Requests go through Unconnected Send with a route `path` (`1,0`: backplane, slot 0), or
    straight to the Message Router when `path` is empty (Micro800, Omron NJ/NX).
  - Addresses are tag names: `Speed`, `Program:Main.Count`, `Line.Motor[2].Amps`,
    `Grid[1,2]`, a bit of an integer `Status.3`, `n` elements from an index `Speeds[0]{10}`,
    and an optional type `:DINT`.
  - Atomic types BOOL, SINT, INT, DINT, LINT, USINT, UINT, UDINT, ULINT, REAL, LREAL; STRING
    and other LEN/DATA string types; structures (UDTs, built-in structures such as TIMER) are
    decoded with the controller's template into JSON objects.
  - Reads are batched into Multiple Service Packets that fit the request and reply size;
    a value too large for one reply is read with Read Tag Fragmented.
  - Writes use Write Tag (with the type the controller reported); a bit of an integer is
    written with Read-Modify-Write, so the other bits are not touched.
  - Browse lists the controller-scoped and program-scoped tags from the Symbol object, paged
    and filtered from a cache in memory, with the structure members from the templates.
  - At connect the connector reads the controller's identity (product name, revision) and logs
    it. Every `status_interval_ms` it reads the identity status: a major fault, or a Logix
    controller in PROGRAM mode, degrades the connector and makes values `uncertain`.
  - Timeouts degrade the connector and, after `reconnect_after_timeouts`, reconnect. A session
    the controller closed is opened again once and the request repeated.
- Bridge `cip-to-opcua`: declared points become OPC UA variables under `Hub/CIP/<connector>/…`,
  polled, with scaling, unit and write-back. It is a self-contained module.
- Edges: an edge's PLC can be of kind `cip`; its points are published with `cip-to-opcua`.
- Tests: unit tests for the codec; a fuzz target for the address parser and every reply parser;
  a misbehaving EtherNet/IP server in the chaos run; a Logix emulator (Python standard library
  only) for the e2e tests: encapsulation, Unconnected Send, Multiple Service Packet, tags of all
  atomic types, arrays, strings, UDTs with templates, the tag list, identity and status, and
  error injection. Its framing was checked against the source of an independent client
  (pycomm3).

Out of scope for this change: connected messaging (Forward Open, SendUnitData), PCCC for
PLC-5, SLC 500 and MicroLogix, BOOL arrays (packed in DWORDs), writing whole structures, and
implicit (I/O) messaging.

## Impact

- New: `gw_cip.[ch]` (codec), `gw_kind_cip.c`, `gw_bridge_cip_in.c`, the connector schema
  `cip.json`, the docs page `docs/allen-bradley-cip.md`, the fixture
  `tests/fixtures/cip_emulator.py`, `fuzz_cip`, `ci/chaos/cip_chaos.py`.
- Changed: the bridge types and the edge PLC kinds gain `cip`, in the config schema and the
  OpenAPI document.
- No new build or runtime dependencies. No change to the other kinds or bridges.
