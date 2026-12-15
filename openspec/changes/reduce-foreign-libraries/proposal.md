# Proposal

## Why

The connector code links third-party protocol libraries, some under copyleft licenses, for
protocols that are small compared with what the project already writes itself (S7CommPlus, ADS,
FINS and CIP are its own code):

| Library | License | Used for |
|---|---|---|
| snap7 | LGPL-3.0 | S7comm client of the `s7` kind, loaded at run time |
| libmodbus | LGPL-2.1-or-later | Modbus TCP/RTU client of the `modbus` kind |
| libmosquitto | EPL-2.0 / EDL-1.0 | MQTT client of `mqtt`, `sparkplug`, the edge link and bridges |
| Tahu `sparkplug_b.proto` and code generated from it | EPL-2.0 | Sparkplug B payloads |
| protobuf-c | BSD-2-Clause | runtime of the generated Sparkplug code |
| libcurl | curl (MIT-style) | HTTP client of the `rest` kind and the Kubernetes API |
| libwebsockets | MIT | HTTP/WebSocket API server, `websocket` kind |

Copyleft libraries bring obligations to every image that ships them: the LGPL needs the library
to stay replaceable and, once modified, its changed source offered. The image ships snap7 built
with `ci/snap7-bounds.patch` (bounds checks snap7 lacks), while `LICENSE-THIRD-PARTY` calls it
unmodified. Each library is also a boundary where lengths from the network are not ours to check
(the snap7 patch exists because of that), another release cycle and CVE feed, and a package in
every image and CI job.

The OPC UA stack (open62541, MPL-2.0 with its crypto library) and OpenSSL are not part of this
change: they are the platform the server is built on.

Two files written by test emulators (`mem.json`, `stats.json`) are committed at the repository root.

libcurl carries much more than its own license. The server uses it for one blocking request at a
time (the `rest` kind and the Kubernetes API), yet on Debian it links about 30 more shared
libraries: GnuTLS, nettle, GMP, libssh, librtmp, Kerberos, OpenLDAP, libidn2, libpsl and others,
several of them LGPL.

## What Changes

In order of license weight; each phase complete (tests, fuzzing, sanitizers, chaos, docs) before
the next:

1. **Own S7comm client** in the `s7` kind: ISO-on-TCP (RFC 1006/COTP), setup communication and
   PDU negotiation, read/write var (multi-item, split by PDU size), CPU state via SZL. snap7, its
   patch, its build script, `OPCUA_SNAP7_LIB` and the run-time loading go away.
2. **Own Modbus client** in the `modbus` kind: TCP (MBAP) and RTU (CRC-16, serial line, RS-485
   mode). libmodbus is no longer linked by the server.
3. **Own MQTT client** behind `gw_mqtt.h` (MQTT 3.1.1 and 5: QoS 0-2, will, properties, TLS with
   OpenSSL), and **own Sparkplug B payload codec** written from the Sparkplug specification
   (protobuf wire format, no vendored `.proto`, no generated code). libmosquitto, protobuf-c and
   the EPL files go away.
4. Optional, permissive licenses: own HTTP client (libcurl, and with it its transitive libraries)
   and own HTTP/WebSocket server and client (libwebsockets).

After phase 3 the server links, apart from the C library: open62541, mbedTLS and OpenSSL (the
platform), libxml2 (nodeset import, MIT), libcap, libmosquitto until phase 3 ends, and libcurl
and libwebsockets until phase 4.

Tests keep talking to independent implementations (python-snap7 or snap7 server, libmodbus or
Python peers, the Mosquitto broker); a library used only by tests is not shipped.

Own code stays modular: no source file under `server/src` grows past 500 lines
(`ci/module_size.py` in CI; files that were larger before are listed and may only shrink). The S7
code is the first to be split this way.

Config, REST API, OPC UA address space and wire behaviour stay the same; no user-facing setting
changes, except that `OPCUA_SNAP7_LIB` is no longer needed.

## Impact

- `server/CMakeLists.txt`, `docker/Dockerfile`, `.github/workflows/*`, `ci/`, `LICENSE-THIRD-PARTY`.
- New own code per protocol, inside the module that speaks it (connector kinds and bridges still
  share no code); new fuzz targets for every new parser.
- Docs: protocol pages (`siemens-s7.md`, `connectors.md`), `development.md`, `CHANGELOG.md`.
