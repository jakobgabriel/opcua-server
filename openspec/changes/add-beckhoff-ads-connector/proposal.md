# Proposal

## Why

Beckhoff TwinCAT controllers (CX embedded PCs, IPCs, C6015 and the like) are common in machine
building and packaging lines. TwinCAT 3 can run an OPC UA server, but it is a paid function
(TF6100) that many machines do not have or do not have configured. Every TwinCAT runtime speaks
ADS (Automation Device Specification) over AMS/TCP, port 48898, without extra licences. The
gateway should read and write TwinCAT variables by name, browse the PLC's symbols and receive
value changes as they happen.

Beckhoff publishes ADS as an open protocol, and its own client library (`Beckhoff/ADS`, MIT) is
C++. Like the S7CommPlus connector, ADS gets its own small C implementation. That keeps the
server in C, adds no build dependency, and keeps the connector a self-contained module.

## What Changes

- Connector kind `ads` (own C implementation of AMS/TCP and ADS):
  - Addresses are TwinCAT symbol names: `MAIN.counter`, `GVL.motor.speed`, `GVL.levels[3]`, and
    raw index group and offset with a type (`ig=0x4020,io=4:dint`).
  - Types follow the IEC 61131-3 names TwinCAT reports (BOOL … LREAL, STRING(n), WSTRING(n),
    TIME, LTIME, DATE, DT, TOD, enums). Structures and arrays read as JSON objects and arrays.
  - Reads are batched with ADS sum commands (up to 500 variables per request). A variable the
    PLC refuses makes only that value bad.
  - Subscriptions use ADS device notifications (on change, with a cycle time), so routes get
    changes without polling. Above `max_notifications` the connector polls the rest with sum
    reads.
  - Browse lists the symbol tree (namespaces, programs, global variable lists, structure members,
    array elements) from the symbol and datatype tables, which are uploaded once per connection.
    It pages like the S7 connectors, so 100,000 symbols list quickly.
  - A runtime in STOP or CONFIG degrades the connector and makes values uncertain. A changed
    symbol version (online change, download) reloads the symbols.
  - Optional route registration: with `route.username` and `route.password` the connector adds a
    route on the target over UDP 48899 before it connects, as TwinCAT's "Add Route" dialog does.
- Bridge `ads-to-opcua`: declared points become OPC UA variables under `Hub/ADS/<connector>/…`,
  on device notifications (or polling), with scaling, unit and write-back. A self-contained module.
- Tests:
  - unit tests for the codec;
  - a fuzz target for every frame and table parser;
  - an ADS emulator (Python standard library only) for the e2e tests: symbols, structures,
    arrays, sum commands, notifications over TCP, runtime state, route registration.

## Impact

- New: `gw_ads.[ch]` (codec), `gw_kind_ads.c`, `gw_bridge_ads_in.c`, the connector schema
  `ads.json`, the docs page `docs/beckhoff-ads.md`, and the fixture `tests/fixtures/ads_emulator.py`.
- No new build or runtime dependencies. No change to existing kinds or bridges.
