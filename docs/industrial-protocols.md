# Industrial protocols: what is integrated and what is next

This page evaluates shop-floor protocols: which are worth a connector kind of their own, and which
are better reached another way. Most of the list is done: the gateway speaks OPC UA, MQTT, Sparkplug B,
WebSocket and HTTP, and thirteen PLC and device protocols (see [Connectors](connectors.md)). For each candidate it covers:

- what it is used for;
- the C library and its licence;
- whether the library is maintained;
- how the protocol fits the connector interface;
- the effort and risk.

Facts about libraries and licences were checked in December 2026; links are listed under
[Sources](#sources). Re-check a library's licence file before vendoring it.

## Summary

| Rank | Protocol | Verdict | Library (licence) | Effort |
|---|---|---|---|---|
| 1 | **Modbus TCP / RTU** | **Done:** the [`modbus` connector kind](connectors.md#modbus) | own client (earlier libmodbus, LGPL-2.1+) | S |
| 2 | **EUROMAP 77 / 83 / 84** (OPC 400xx) | No new protocol; support and test the companion nodesets | — (OPC UA) | S |
| 2a | **EUROMAP 63** and **files** (CSV, JSON, XML) | Proposed: a `file` and a `euromap63` connector kind, see [Old EUROMAP interfaces and files](files-and-euromap.md) | own (C) | M |
| 3 | **EtherNet/IP (CIP)**: Rockwell, Omron NX/NJ | **Done:** the [`cip` connector kind](allen-bradley-cip.md) and the `cip-to-opcua` bridge, an own C implementation; PCCC for SLC 500 and MicroLogix is the [`pccc` kind](allen-bradley-pccc.md), PLC-5 not yet | own (C) | M |
| 4 | **Siemens S7** | **Done:** the [`s7` and `s7plus` connector kinds](siemens-s7.md) and their bridges; the CPU's own OPC UA server stays the first choice | own S7comm (earlier snap7, LGPL-3.0), own S7CommPlus | L |
| 5 | **MTConnect** | No new kind; document a recipe for the `rest` and `mqtt` connectors | — | XS |
| 6 | **Beckhoff ADS** | **Done:** the [`ads` connector kind](beckhoff-ads.md) and the `ads-to-opcua` bridge, an own C implementation | own (C) | M |
| 7 | **BACnet/IP** | **Done:** the [`bacnet` connector kind](bacnet.md) and the `bacnet-to-opcua` bridge, an own C implementation; for facility and energy data | own (C) | M |
| 8 | **Mitsubishi SLMP / MC**, **Omron FINS** | **Done:** the [`melsec`](mitsubishi-melsec.md) and [`fins`](omron-fins.md) connector kinds and their bridges, own C implementations | own (C) | M |
| 9 | **Keyence KV**, **Panasonic FP** | **Done:** the [`keyence`](keyence-kv.md) and [`panasonic`](panasonic-fp.md) connector kinds and their bridges, own C implementations | own (C) | S |
| 9a | **Saia PCD** (Ether-S-Bus) | **Done:** the [`saia` connector kind](saia-pcd.md) and the `saia-to-opcua` bridge, an own C implementation; common in buildings, water and energy | own (C) | S |
| 9b | **Unitronics PCOM** (Vision, Samba) | **Done:** the [`unitronics` connector kind](unitronics.md) and the `unitronics-to-opcua` bridge, an own C implementation; common in small machines | own (C) | S |
| 9c | **Industrial robots** (KUKA, ABB, FANUC, Yaskawa, UR) | Own OPC UA server first; proposed: a `kuka` connector kind, then UR and Yaskawa, see [Industrial robots](robots.md) | own (C) | S each |
| 9d | **AGV and AMR fleets** (VDA 5050), humanoids | Works for single values with `mqtt-to-opcua`; proposed: several values per message, then a bridge, see [Mobile robots and humanoids](mobile-robots.md) | own (C) | S, M |
| 10 | Kafka, AMQP | Not in the server; bridge at the broker | librdkafka | — |
| — | DNP3, IEC 60870-5-104, IEC 61850 | Out of scope (utility protocols; licences don't fit) | — | — |
| — | PROFINET, EtherCAT, PROFIBUS, IO-Link (raw) | Out of scope (real-time fieldbuses) | — | — |
| — | Fanuc FOCAS | Out of scope (proprietary library) | — | — |

Effort sizes: XS = docs only, S ≈ one connector the size of `mqtt`, M ≈ one the size of `rest`
plus vendor quirks.

## How a protocol fits in

Every connector is a [module](connector-modules.md) that implements `gw_conn_kind` (`server/api/gw_conn.h`):

- capabilities (`read`, `write`, `subscribe`, `browse`, `call`, ...);
- an address syntax with validation and wildcard matching;
- instance functions that run on the connector's own I/O thread.

The shared runtime already provides:

- reconnect with backoff;
- the offline write queue;
- statistics;
- secret masking;
- a persistent per-connector store.

So a new kind means code for the protocol and nothing else. Once a kind exists, routes, the REST
and WebSocket APIs and OPC UA tags work with it unchanged.

Most PLC protocols are **poll-only**. They have no subscriptions and no way to discover
addresses. For them, the kind implements `subscribe` as a poll loop on its I/O thread, the same
pattern the `rest` kind uses with `poll_interval_ms`. It delivers a value only when the value
changes, and reports bad quality when a poll fails. Without `browse`, the signal list comes
from configuration. Each signal becomes a route from the connector address to a tag.

## 1. Modbus TCP / RTU: build it first

> **Status:** implemented as the [`modbus` connector kind](connectors.md#modbus) and the
> [`modbus-to-opcua` bridge](bridges.md#modbus-to-opcua) (change `add-modbus-connector`).
> Differences from the plan below: `poll_interval_ms` is set on the connector and overridable
> per route or bridge; the batch size is `max_registers` / `max_bits` with `max_gap`;
> `int64`/`uint64` were added; the unit id is optional in addresses; `scale`/`offset` are per
> bridge point (routes keep their own transforms).

**Why.** Modbus is the smallest common denominator on the shop floor. Most auxiliaries and
utilities speak it even when the main PLC does not, for example:

- temperature controllers;
- gravimetric dosing units;
- chillers;
- energy and power meters;
- VFDs;
- and many other small controllers.

In new installations Modbus TCP is only about 5 % of industrial-Ethernet nodes, according to
HMS's 2026 market study. Our judgement is that the installed base is what matters for
retrofits. The study also shows Ethernet at 79 % of new nodes, with PROFINET 30 %,
EtherNet/IP 25 % and EtherCAT 20 %.

**Library.** None: the connector has its own Modbus client (`gw_mbclient*.c`), written from the
Modbus Application Protocol and Serial Line specifications. It replaced
[libmodbus](https://github.com/stephane/libmodbus) (LGPL-2.1-or-later), which the tests keep
using as an independent Modbus device. The own client pipelines TCP requests (`max_in_flight`),
matches replies by transaction id, and is fuzzed (`fuzz_modbus`).

**Mapping.**

| Interface | Modbus |
|---|---|
| Address | `<unit>/<table>/<offset>[:<type>[:<order>]]`, for example `1/hr/100:float32:cdab` or `3/coil/7`. Tables are `coil`, `di`, `ir` and `hr`; types are `bool`, `int16`, `uint16`, `int32`, `uint32`, `float32`, `float64` and `string<n>`. |
| `read` | Batched: adjacent registers are merged into one request, up to 125 registers. |
| `write` | Coils and holding registers (FC 5/6/15/16). |
| `subscribe` | Polled; `poll_interval_ms` per connector, overridable per route. |
| `browse` | Not supported. Signals are declared in configuration. |
| Config | `mode: tcp` (`host`, `port`), or `mode: rtu` (`device`, `baud`, `parity`, `data_bits`, `stop_bits`), plus `timeout_ms`, `max_batch` and `scale`/`offset` per route through the existing transforms. |

**Risks.**

- Word and byte order varies by vendor. Make the order explicit in the address and default it
  per connector.
- RTU in a container needs the serial device mounted. On Kubernetes that means a `hostPath`
  device and node affinity, so TCP (or an RTU-to-TCP gateway) is the default to document.
- End-to-end tests can use libmodbus's own server API in `test_e2e`. No external simulator is
  needed.

## 2. EUROMAP companion specifications: support, don't build

**Why.** For plastics machinery, which includes extrusion lines for profiles, the industry
interface **is OPC UA**:

- **EUROMAP 84 / OPC 40084** covers extrusion. It defines models for the extrusion line, the
  extruder, haul-off, melt pump, filter, die and other components. Part 2 (Extrusion Line)
  release 2.00 was published in 2022.
- **EUROMAP 77 / OPC 40077** covers the interface between injection moulding machines and MES.
  Release 1.01 was published in 2020.
- **EUROMAP 83 / OPC 40083** defines the general types they share.

New machines that implement these appear to the gateway as ordinary OPC UA servers. Older ones with the
file-based EUROMAP 63 are the subject of [Old EUROMAP interfaces and files](files-and-euromap.md).

**What's needed.** There is no new protocol here; the work is to support these information
models properly:

- **Client side.** The `opcua` connector and the `opcua-to-mqtt` and `opcua-to-sparkplug`
  bridges can already mirror such a machine. A documented bridge selector for the standard
  `MachineryItems` / `ExtrusionLine` folders would let a plant publish a line to the UNS with one
  request.
- **Server side.** `nodeset_files` loads nodesets at start-up. A test should load the dependency
  chain in order and check that the types appear:
  1. DI;
  2. Machinery;
  3. PlasticsRubber GeneralTypes (40083);
  4. Extrusion (40084).

  This gives a simulated EUROMAP 84 line for integration tests, and an aggregation server for
  machines that only speak a PLC protocol.
- **Security.** OPC 40077 requires X.509 application certificates and at least signed
  messages. That matches the `secure` profile, but the defaults need checking against the spec
  before calling it compliant.

**Effort.** Small: a test, two example configs and a docs page.

## 3. EtherNet/IP (CIP): Rockwell and Omron

> **Status:** implemented as the [`cip` connector kind](allen-bradley-cip.md) and the
> `cip-to-opcua` bridge (change `add-ethernetip-connector`), an own C implementation of
> EtherNet/IP and CIP explicit messaging, not libplctag: like `ads` and `fins` it needs no
> library. Browse reads the controller's tag list, and structures are decoded with its
> templates. A stdlib emulator of a Logix controller is the test target. Connected messaging is
> not part of it.
>
> PCCC for SLC 500 and MicroLogix is the [`pccc` connector kind](allen-bradley-pccc.md) and the
> `pccc-to-opcua` bridge (change `add-pccc-connector`), a separate own C implementation:
> Execute PCCC on EtherNet/IP over a CIP connection or unconnected, data file addresses, batched
> typed reads and masked bit writes, tested against a stdlib emulator whose framing was checked
> against pycomm3. PLC-5 and DH+ routing through a ControlLogix are not supported.

**Why.** EtherNet/IP is the second-largest industrial Ethernet. Allen-Bradley ControlLogix and
CompactLogix are common in North American plants, and Omron NX/NJ speaks the same CIP tag
protocol.

**Library.** [libplctag](https://github.com/libplctag/libplctag) is plain C, dual-licensed
under MPL-2.0 or LGPL-2+, and actively released (2.6.14 and 2.7.0 in 2026). It supports:

- ControlLogix, CompactLogix and Micro800;
- legacy PCCC: PLC-5, SLC 500 and MicroLogix;
- Omron NX/NJ;
- Modbus TCP.

It handles tag reads and writes by symbolic name and does its own request packing.

**Mapping.** The address is the tag path, for example `Program:Main.Line1.Speed` or
`Speeds[3]`. `read`, `write` and polled `subscribe` map directly. `browse` can use libplctag's
tag-listing feature (`@tags`) on Logix controllers, which makes it the one PLC kind here that
can discover its signals.

**Risks.**

- UDTs and arrays need a decoding schema; start with atomic types and arrays of them.
- Test hardware or a simulator is needed for CI. libplctag 2.7 includes an experimental CIP
  server that may serve this purpose.

## 4. Siemens S7

> **Status:** implemented as the [`s7` connector kind](siemens-s7.md) (snap7), the `s7plus`
> kind (an own C implementation of S7CommPlus with TLS and symbolic access) and their bridges (change `add-siemens-s7-connectors`). Unlike the assessment below, browse
> lists the data blocks, and snap7 1.4.3 (2025) shows the library is maintained again.

**Prefer OPC UA.** S7-1500 CPUs (and recent S7-1200) have a built-in OPC UA server. Siemens
sells it as a runtime licence per CPU in three tiers: small up to CPU 1513, medium up to
CPU 1516, and large. With it, the existing `opcua` connector reaches symbolic, optimized data
blocks without changing the PLC program's data layout. Recommend this path first.

**Classic S7 (S7comm) as a fallback.** Use it for S7-300/400, and for S7-1200/1500 where the OPC
UA licence is not available. [snap7](https://snap7.sourceforge.net/) (C/C++, LGPL) speaks the
classic protocol. The constraints:

- On S7-1200/1500 it needs **PUT/GET enabled** and **non-optimized data blocks**. Both are
  changes to the PLC project, and both weaken the PLC's security posture.
- The newer S7CommPlus protocol, which secure symbolic access uses, has no open-source C
  implementation.
- snap7's last published release news dates from 2014. It is widely used and stable, but treat
  it as unmaintained.
- Payload per request is small: 880 bytes to an S7-1500 and 160 bytes to an S7-1200 partner,
  per Siemens' PUT/GET example.

**Mapping.** Addresses are absolute, for example `DB10.DBD4:real`, `M0.1` or `IW64`. `read`,
`write` and polled `subscribe` work; `browse` does not.

**Verdict.** Implement it only when a concrete plant has S7-300/400 or unlicensed CPUs. Document
the PUT/GET security trade-off on the connector page.

## 5. MTConnect: a recipe, not a kind

MTConnect is the read-only standard for machine tools (CNC). It is HTTP/XML, and the reference
agent ([cppagent](https://github.com/mtconnect/cppagent), Apache-2.0) also serves JSON. Since
2.x the agent can publish to MQTT through its MQTT sink.

- The `rest` connector can poll `/current` and pick values with a JSON pointer.
- The `mqtt` connector or the `mqtt-to-opcua` bridge can consume the agent's MQTT output.

A docs page with an agent configuration and example routes covers it. A dedicated kind is only
worth building if XML-only agents are common.

## 6. Beckhoff ADS

> **Status:** implemented as the [`ads` connector kind](beckhoff-ads.md), a client written in C
> (option 2 below), and the `ads-to-opcua` bridge (change `add-beckhoff-ads-connector`). It uses
> the symbol and datatype upload, sum commands and device notifications, and adds its route over
> UDP.

TwinCAT PLCs speak ADS/AMS over TCP (port 48898). Beckhoff publishes an open-source
[ADS library](https://github.com/Beckhoff/ADS) for platforms without TwinCAT. It is C++, and is
listed as MIT; confirm against the repository's LICENSE file. Linking C++ would break the
C-only rule for this codebase. The options, in order:

1. TwinCAT's own OPC UA server (TF6100), reached with the existing `opcua` connector.
2. A small ADS client written in C. The protocol is simple and well documented: symbol handles,
   read/write by handle, and device notifications, which give real subscriptions.

Revisit when a plant needs it.

## 7. BACnet/IP

This is for building automation: HVAC, compressed air and energy metering in the facility, not
on the machines.

**Done:** the [`bacnet` connector kind](bacnet.md) and the `bacnet-to-opcua` bridge, an own C
implementation of BACnet/IP (BVLC, NPDU with routing to other networks, ReadProperty,
ReadPropertyMultiple, WriteProperty with priority and relinquish, Who-Is / I-Am). The planned
library, [bacnet-stack](https://github.com/bacnet-stack/bacnet-stack) (GPL-2.0-or-later with the
GCC linking exception), is not used: the client side needs only a small part of it, and our own
code keeps the module self-contained and fuzzed like the other kinds. It is tested against an
emulator, not yet against a plant's device.

The mapping:

- objects and properties form the address, for example `analog-input:3.present-value`;
- Who-Is plus the device's object-list gives a `browse`;
- the status flags of an object give the quality of its value.

Not yet: COV subscriptions (values are polled), segmented answers, BBMD registration as a
foreign device, and BACnet/SC.

## 8. Mitsubishi, Keyence, Panasonic, Saia, Unitronics and Omron

- **SLMP / MC protocol. Done:** the [`melsec` connector kind](mitsubishi-melsec.md) and the
  `melsec-to-opcua` bridge, an own C implementation of the binary 3E and 4E frames over TCP and
  UDP for iQ-R, iQ-F (FX5), Q and L. No maintained open-source C library was found; the Python
  `pymcprotocol` package served as a reference for the framing and device codes. It is tested
  against an emulator, not yet against a plant's PLC.
- **Keyence Host Link. Done:** the [`keyence` connector kind](keyence-kv.md) and the `keyence-to-opcua`
  bridge, an own C implementation over TCP and UDP for the KV series. The Python `plc-comm-kv-hostlink`
  package (MIT) served as a reference. It is tested against an emulator, not yet against a real PLC.
- **Panasonic MEWTOCOL-COM. Done:** the [`panasonic` connector kind](panasonic-fp.md) and the
  `panasonic-to-opcua` bridge, an own C implementation over TCP and UDP for the FP series. Two Node.js clients
  served as references. It is tested against an emulator, not yet against a real PLC. Not yet: MEWTOCOL7 and
  serial ports without a device server.
- **Saia PCD Ether-S-Bus. Done:** the [`saia` connector kind](saia-pcd.md) and the `saia-to-opcua` bridge, an
  own C implementation over UDP. Three independent sources agree on the telegrams: Wireshark's S-Bus dissector, the
  Python `digimat-saia` package and the Node-RED `node-red-contrib-saia-sbus` node, whose documentation has captured
  telegrams the unit tests use. It is tested against an emulator, not yet against a real PLC. Not yet: writes to
  data blocks, texts, and serial S-Bus.
- **Unitronics PCOM. Done:** the [`unitronics` connector kind](unitronics.md) and the `unitronics-to-opcua` bridge,
  an own C implementation of PCOM/TCP for Vision and Samba. The PCOM modules of Wireshark, Scapy and Metasploit and
  the Python `pcom` package (MIT) served as references. It is tested against an emulator, not yet against a real PLC. Not yet:
  data tables, the PLC's run state, and serial PCOM without a device server.
- **Omron FINS. Done:** the [`fins` connector kind](omron-fins.md) and the `fins-to-opcua`
  bridge, an own C implementation of FINS/TCP and FINS/UDP. [libfins](https://github.com/lammertb/libfins)
  (MIT, C, FINS/TCP only) and the Python `fins` package served as references. Newer Omron NX/NJ
  controllers can also be reached through CIP (libplctag, item 3) or their OPC UA server, which
  address variables by name.

## 9. Kafka and AMQP

These are not shop-floor protocols. The usual architecture sends OPC UA through the gateway to
MQTT or Sparkplug in the broker or UNS, and from there to Kafka through the broker's
Kafka bridge or extension. That keeps the server free of a large dependency (librdkafka) and
keeps the UNS the single integration point.

## Out of scope

- **DNP3, IEC 60870-5-104 and IEC 61850** are utility and substation protocols:
  - opendnp3 reached end-of-life in 2022, and its successor (Step Function I/O's Rust `dnp3`)
    needs a commercial licence for production.
  - MZ Automation's lib60870 and libiec61850 are GPLv3 or commercial. GPLv3 would change the
    licence of the distributed image.

  Revisit only for an energy or substation use case, and with a commercial licence.
- **PROFINET, EtherCAT, PROFIBUS and raw IO-Link** are real-time fieldbuses:
  - they need a device role with GSDML or ESI descriptions, often special NICs or
    real-time kernels, and they carry cyclic I/O, not tag data;
  - a data gateway should talk to the controller that owns the bus, not join the bus;
  - IO-Link masters usually expose their ports over REST/JSON or MQTT, which the `rest` and
    `mqtt` connectors already handle.
- **Fanuc FOCAS** is a proprietary library licensed by Fanuc and cannot be distributed. Use the
  CNC's MTConnect adapter or its OPC UA option instead.

## Proposed sequence

1. **`modbus` kind and `modbus-to-opcua` bridge (done):** TCP and RTU. Tests run against
   libmodbus's server in `test_e2e`, over TCP and, for RTU, over a pseudo-terminal.
2. **EUROMAP nodesets:** a test loading DI, Machinery, 40083 and 40084; a selector example for
   publishing a line to MQTT and Sparkplug; a docs page.
3. **MTConnect recipe:** docs only.
4. **`cip` kind (done):** an own C implementation, tested against a stdlib Logix emulator.
5. **`s7` kind (done):** an own S7comm client (earlier snap7), with the PUT/GET caveats documented.
6. **`melsec`, `fins`, `bacnet`, `pccc`, `keyence`, `panasonic`, `saia` and `unitronics` kinds (done):** own C
   implementations, each tested against a stdlib emulator.

Each step is a separate OpenSpec change (`openspec/changes/add-<kind>-connector`) with its own
requirements and tests. Each new library also goes into `LICENSE-THIRD-PARTY`.

## Sources

- HMS Networks, industrial network market shares
  [2025](https://cdn.hms-networks.com/news/news-details/27-05-2025-hms-networks-report-industrial-trends-2025)
  and [2026](https://www.hms-networks.com/news/news-details/15-06-2026-annual-hms-report-2026).
- libmodbus: [repository](https://github.com/stephane/libmodbus) and
  [FreshPorts 3.2.0](https://www.freshports.org/comms/libmodbus/).
- libplctag: [repository](https://github.com/libplctag/libplctag),
  [site](https://libplctag.github.io), and the
  [2.6.14](https://groups.google.com/g/libplctag/c/NIHRhaKqCaQ) and
  [2.7.0](https://groups.google.com/g/libplctag/c/_9rESPwyT7Q) release notes.
- OPC 40084 (EUROMAP 84):
  [Part 1](https://reference.opcfoundation.org/specs/OPC-40084-1/full) and
  [Part 2 Extrusion Line](https://reference.opcfoundation.org/specs/OPC-40084-2).
- OPC 40077 (EUROMAP 77): [specification](https://reference.opcfoundation.org/specs/OPC-40077/full)
  and [OPC Foundation, plastics and rubber](https://opcfoundation.org/markets-collaboration/plastics-and-rubber-machinery/).
- Siemens:
  - [SIMATIC OPC UA S7-1500 small (6ES7823-0BA00-1BA0)](https://mall.industry.siemens.com/mall/en/de/Catalog/Product/6ES7823-0BA00-1BA0);
  - [S7 communication S7-1500/S7-1200 (PUT/GET)](https://support.industry.siemens.com/cs/attachments/82212115/82212115_S7_communication_S7-1500_S7-1200_en.pdf);
  - [forum: optimized DBs and PUT/GET](https://support.industry.siemens.com/forum/CN/en/post/1159489).
- snap7: [project](https://snap7.sourceforge.net/home.html),
  [news](https://snap7.sourceforge.net/news.html), and the
  [python-snap7 PLC support matrix](https://python-snap7.readthedocs.io/en/latest/plc-support.html).
- MTConnect cppagent: [repository](https://github.com/mtconnect/cppagent) and
  [documentation](https://github.com/mtconnect/cppagent/wiki/MTConnect-CPP-Reference-Agent-Documentation).
- Beckhoff ADS: [repository](https://github.com/Beckhoff/ADS) and
  [TF6000 ADS Comm Lib](https://infosys.beckhoff.com/content/1033/tf6000_tc3_ads_commlib/78617611.html).
- bacnet-stack: [project](https://bacnet.sourceforge.net/) and
  [repository](https://github.com/bacnet-stack/bacnet-stack).
- Mitsubishi SLMP in [Apache PLC4X](https://plc4x.apache.org/plc4x/latest/users/protocols/slmp.html);
  [libfins](https://github.com/lammertb/libfins).
- DNP3: [Step Function I/O dnp3](https://docs.rs/crate/dnp3/latest/source/README.md) and
  [dnp3.github.io](https://dnp3.github.io).
- MZ Automation: [lib60870](https://github.com/mz-automation/lib60870) and
  [libiec61850](https://github.com/mz-automation/libiec61850).
