# Proposal

## Why

Plants run on utilities as much as on machines: cooling water, compressed air, room climate of
clean rooms and energy meters. Those are building automation devices, and building automation
speaks BACnet, rarely OPC UA. The roadmap (`docs/industrial-protocols.md`, rank 7) planned
BACnet/IP for facility and energy data on bacnet-stack. The gateway should read and write BACnet
devices like the PLCs, so their points sit in the same OPC UA address space and UNS, and an edge
should be able to run next to a building controller.

A BACnet client needs a small part of the standard: BVLC and NPDU framing, ReadProperty,
ReadPropertyMultiple, WriteProperty and Who-Is, and the application tag encoding. That is a
simple request/response protocol over UDP, so the connector gets its own C implementation, like
MELSEC, FINS and ADS, instead of linking bacnet-stack (GPL-2.0+ with a linking exception). That
adds no build dependency and keeps the connector a self-contained, fuzzed module.

## What Changes

- Connector kind `bacnet` (own C implementation of BACnet/IP, UDP):
  - Addresses are objects and properties: `analog-input:3`, `av:12`, `bo:1.out-of-service`,
    `msv:2.state-text[1]`, `device:1234.object-name`; the object by name, short form or
    number, the property by name or number, present-value by default, an optional array index.
  - The device is found with Who-Is when `device_instance` is not set. A device on another
    BACnet network (MS/TP) is reached through its router with `network` and `mac`.
  - Reads are batched into ReadPropertyMultiple per object, `max_per_request` properties at a
    time; an answer too long for the device halves the batch, a device without
    ReadPropertyMultiple is read with ReadProperty, a refused batch is read one by one.
  - The status flags of each object read come with the same request: fault and out-of-service
    make the value `uncertain`. The device's system-status is read every `status_interval_ms`;
    a device that is not operational degrades the connector and makes values `uncertain`.
  - Writes use WriteProperty with the type the property needs, at `write_priority` or the
    write's `options.priority`; `null` relinquishes. Input objects are read-only.
  - Browse lists the device's object-list with object-names, cached per connection, paged and
    filtered from memory.
  - Repeated timeouts degrade the connector and, after `reconnect_after_timeouts`, count as a
    lost connection. Answers are matched by invoke ID; segmented answers are never accepted.
- Bridge `bacnet-to-opcua`: declared points become OPC UA variables under
  `Hub/BACnet/<connector>/…`, polled, with scaling, unit and write-back. It is a self-contained
  module.
- Edges: an edge's PLC can be of kind `bacnet`. Its points are published with `bacnet-to-opcua`.
- Tests:
  - unit tests for the codec;
  - a fuzz target for addresses, values and every datagram parser;
  - a misbehaving BACnet device in the chaos run (a corrupting UDP proxy and a garbage device);
  - a BACnet/IP device emulator (Python standard library only) for the e2e tests: Who-Is,
    ReadProperty, ReadPropertyMultiple, WriteProperty with priority arrays, a router mode, a
    small APDU and a device without ReadPropertyMultiple;
  - the PLC fault harness (`ci/plc_faults.py`) gains a BACnet device behind a UDP proxy.

## Impact

- New:
  - `gw_bacnet.[ch]`, `gw_bacnet_value.c`, `gw_bacnet_frame.c` (codec), `gw_kind_bacnet.[ch]`,
    `gw_kind_bacnet_io.c`, `gw_kind_bacnet_browse.c`, `gw_bridge_bacnet_in.c`;
  - the connector schema `bacnet.json`;
  - the docs page `docs/bacnet.md`;
  - the fixture `tests/fixtures/bacnet_emulator.py`, `ci/chaos/bacnet_chaos.py`;
  - `fuzz_bacnet`.
- Changed: the bridge types and the edge PLC kinds gain `bacnet`, in the config schema and the
  OpenAPI document.
- No new build or runtime dependencies. No change to the other kinds or bridges.
