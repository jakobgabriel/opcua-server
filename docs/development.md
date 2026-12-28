---
sidebar_position: 90
---

# Development

## Repository layout

| Path | Contents |
|---|---|
| `server/src` | the server: `main.c`, `srv_*.c` (config, security, demo, simulators, nodesets, PubSub, history), `healthprobe.c` |
| `server/src/gw` | the gateway core: HTTP/WebSocket API (`gw_http.c`, `gw_api*.c`), tags, the connector and bridge runtime, routes, the `opcua`, `mqtt`, `sparkplug` and `websocket` kinds with their bridges, schema validator |
| `server/connectors/<kind>` | one [connector module](connector-modules.md) each: codec, kind, bridge, schemas, unit tests, fuzz targets, emulator |
| `server/api` | the headers a connector module sees; `testing/` for its tests |
| `server/tests` | `test_gw_core.c`, `test_writes.c`, `test_quarantine.c`, `test_wqueue.c` (unit; the connector modules have their own), `test_e2e.c` (end to end against Mosquitto) |
| `server/schema` | OpenAPI document and the schemas of the core's own connector kinds, embedded at build time |
| `config/` | example configurations and the JSON Schema (embedded at build time) |
| `examples/` | C client examples, bridge configurations, a connector module (`connector-memory`) |
| `docker/`, `compose/` | image and Compose files |
| `deploy/` | Kubernetes (Kustomize) and Helm |
| `ci/` | test drivers for Docker, Kubernetes and kind |
| `docs/` | this documentation; `website/` builds it into the site |
| `openspec/` | specifications and change proposals |

## Build

Dependencies: a C compiler, CMake ≥ 3.16, pkg-config, open62541 v1.4 (installed with its CMake
package), libwebsockets, libcurl, mbedTLS, OpenSSL, libxml2. For the tests: Mosquitto (the
broker), libmosquitto, whose client checks that the server's own MQTT client interoperates, and libmodbus,
whose server plays an independent Modbus device (the server has its own MQTT and Modbus clients). Optional for the Siemens tests: snap7 as an independent S7 PLC
(`ci/build-snap7.sh /opt/snap7`, then `OPCUA_SNAP7_LIB=/opt/snap7/lib/libsnap7.so.1`; the server itself
does not use it) and the `s7commplus` Python package as the S7CommPlus emulator
(`python3 -m venv ~/s7 && ~/s7/bin/pip install s7commplus==0.9.0`, then `S7PLUS_PYTHON=~/s7/bin/python`).
Without them the `test_s7` and `test_s7plus` scenarios are skipped.

On Debian/Ubuntu:

```bash
sudo apt-get install build-essential cmake ninja-build pkg-config git python3 \
  libmbedtls-dev libssl-dev libxml2-dev libavahi-client-dev \
  libwebsockets-dev libmosquitto-dev libcurl4-openssl-dev libmodbus-dev mosquitto

# open62541 (the Dockerfile's builder stage uses the same options)
git clone --depth 1 --branch v1.4.6 https://github.com/open62541/open62541.git
cmake -S open62541 -B open62541/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/opt/open62541 -DBUILD_SHARED_LIBS=ON -DUA_NAMESPACE_ZERO=FULL \
  -DUA_ENABLE_SUBSCRIPTIONS_EVENTS=ON -DUA_ENABLE_SUBSCRIPTIONS_ALARMS_CONDITIONS=ON \
  -DUA_MULTITHREADING=100 -DUA_ENABLE_HISTORIZING=ON -DUA_ENABLE_ENCRYPTION=MBEDTLS \
  -DUA_ENABLE_PUBSUB=ON -DUA_ENABLE_PUBSUB_MQTT=ON -DUA_ENABLE_DISCOVERY=ON \
  -DUA_ENABLE_JSON_ENCODING=ON -DUA_ENABLE_XML_ENCODING=ON -DUA_ENABLE_NODESETLOADER=ON
cmake --build open62541/build && sudo cmake --install open62541/build

# the server, tests and examples
cmake -S server -B server/build -G Ninja -DCMAKE_PREFIX_PATH=/opt/open62541
cmake --build server/build
./server/build/opcua-server --config config/default.json
```

CMake options: `OPCUA_SERVER_TESTS` (default on), `OPCUA_SERVER_EXAMPLES` (default on),
`OPCUA_CONNECTORS` (default `all`) and `OPCUA_EXTRA_CONNECTORS`: which connectors are built in, see
[Connector modules](connector-modules.md#choosing-the-modules-of-a-build).
CMake checks that open62541 exports `UA_Server_loadNodeset` and then defines
`OPCUA_HAVE_NODESETLOADER`; without it NodeSet2 files cannot be loaded (see
[nodesets.md](nodesets.md#building-the-loader-in)).
The JSON Schema and the OpenAPI document are compiled into the binary: rebuild after editing
them.

## Tests

```bash
cd server/build && ctest --output-on-failure
```

| Test | What it covers |
|---|---|
| `gw_core` (`test_gw_core`) | values, coercion, JSON pointer, topic matching, hashing, schema validator, config parsing, the event loop, the Sparkplug B codec; every config in `config/` and `deploy/`, every bridge in `examples/bridges/`, and every `<!-- config: -->`/`<!-- example: -->` block in `docs/` validates |
| `writes` (`test_writes`) | writing to devices: the write policy (patterns, limits, steps, methods), rates, PLC state, read-back, the audit's ring, queries and file rotation, write rights of OPC UA sessions, token scopes, signed edge commands |
| `quarantine` (`test_quarantine`) | addresses a device refuses: left out of the polls, asked again with backoff, what ends it; the register ranges the `modbus` kind learns not to span |
| `wqueue` (`test_wqueue`) | bursts of writes: which waiting write a newer one replaces, pulses, triggers and order; the offline queue |
| `e2e` (`test_e2e`) | starts Mosquitto and the server per scenario: OPC UA users with `password_env`, the WebSocket API and connector, all six bridge directions with write-back, methods and events, then 1000 changes/s for `$E2E_THROUGHPUT_S` seconds (default 5, 0 skips) |

`test_e2e` skips (exit code 77) without Mosquitto; point `$MOSQUITTO` at the broker binary.
`E2E_ONLY=<part of a scenario name>` runs only matching scenarios.

Scripts in `ci/`:

| Script | Needs | Checks |
|---|---|---|
| `e2e.sh` | Docker | builds the image and the test image, health check, the C examples against the container, `ctest` in the test image |
| `pod-smoke.sh [image]` | Docker | the image run like the Kubernetes pod for each overlay (see [Kubernetes](deployment/kubernetes.md#tests)) |
| `k8s-check.sh` | kubectl, helm, kubeconform | Kustomize, Helm, kubeconform, config validation |
| `kind-e2e.sh` | a kind cluster | the chart and an overlay deployed and used |
| `sanitize.sh` | open62541 in `$OPEN62541_PREFIX`, Mosquitto | builds with AddressSanitizer + UBSan into `server/build-asan`, runs `test_gw_core`, `test_writes`, `test_quarantine`, `test_wqueue` and the whole `test_e2e` suite; any sanitizer report from a test or a server the suite started fails the run |
| `fuzz.sh [target...]` | clang, open62541 | builds the libFuzzer targets and runs each for `$FUZZ_SECONDS` (default 60) |
| `chaos.sh [server] [seconds]` | Mosquitto, Python 3, a `sanitize.sh` build | the server under attack and outage, see below |
| `plc_faults.py <server> <workdir> [plc...]` | Python 3 with python-snap7 and s7commplus (not in CI) | every PLC kind through a fault proxy: cable, reset, power, slow network, restart, mode, see below |
| `plc_scale.py <server> <workdir>` | Python 3 with python-snap7 and s7commplus, optionally asyncua; a release build (not in CI) | many PLCs of six kinds (`s7`, `s7plus`, `ads`, `fins`, `cip`, `modbus`) with about 100,000 tags on one gateway: startup time, age of the values, CPU and memory, API and OPC UA latencies; `--help` lists the sizes |
| `modbus_interop.py <server> <workdir>` | Python 3 with pymodbus and pyserial (not in CI) | the `modbus` connector against pymodbus, an independent Modbus device, over TCP and RTU |
| `load-fleet.sh [build dir] [out dir]` | Mosquitto, a release build with `fleet_load` | how many edges and tags one central server handles (memory, CPU, delivered rate, latency, browse), see [Edge fleet](edge-fleet.md#sizing) |

## Robustness testing

A gateway sits between networks it does not control. Everything that reads outside input is
fuzzed, and the running server is attacked while its peers fail; both run in
`robustness.yml` on every pull request that touches the server, with a longer run every week.

**Fuzz targets** (`server/tests/fuzz`, seed inputs in `server/tests/fuzz/corpus/<target>`; those of a
connector module in its `tests/`, seeds in `tests/corpus/<target>`):

| Target | Input |
|---|---|
| `fuzz_sp_decode` | Sparkplug B payloads from the broker (protobuf decode, metric records, sequence numbers) |
| `fuzz_sp_topic` | Sparkplug topics and ids |
| `fuzz_mqtt` | What an MQTT broker sends the client: a stream of MQTT 3.1.1 or 5 packets (remaining lengths, CONNACK, PUBLISH, acknowledgements, SUBACK, DISCONNECT, property lists); every PUBLISH that parses is built again and must parse the same |
| `fuzz_nodeset_scan` | NodeSet2 XML uploaded through `/api/v1/nodesets` |
| `fuzz_value` | JSON values coerced to every datatype, envelopes, JSON pointers |
| `fuzz_parsers` | NodeIds, MQTT topic filters, datatypes, qualities, `--set` paths and values |
| `fuzz_config` | configuration documents: schema validation, layering (`$replace`, `$delete`), interpolation, masking, parsing |
| `fuzz_edge` | edge-fleet messages from the broker: signed config envelopes, configs (also signed, to reach the parser behind the signature), secret references, status messages, write commands (a signature the edge accepts must be the server's own, once) |
| `fuzz_s7` | S7 addresses, PLC memory decoded by type, values encoded for the PLC, UDT layouts (TIA sources, JSON) |
| `fuzz_s7comm` | The S7comm client: COTP data units, setup, read/write var and user-data replies, CPU state and identification, the clock, block info, lists and images, start and stop, and the whole client (reassembly, pipelining, references, continuations, every PLC service with a hostile reply) on a socket pair |
| `fuzz_modbus` | The Modbus client: replies to every function (with 17, 22, 23, 43 and raw requests), RTU frame lengths and CRC, MBAP headers, device identification, and the whole client (TCP with transactions in flight and auto in flight, RTU with unit and CRC checks, broadcasts) on a socket pair |
| `fuzz_modbus_addr` | Modbus addresses and word orders, values encoded for the registers and decoded again |
| `fuzz_s7plus` | S7CommPlus replies from a PLC (frames, PValues, Get/SetMulti, CreateObject, explore, protection), symbols, values |
| `fuzz_ads` | ADS replies from a PLC (AMS/TCP frames, symbol and datatype uploads, sum replies, notifications, route replies), symbol paths, values |
| `fuzz_fins` | FINS replies from a PLC (FINS/TCP stream, FINS/UDP datagrams, end codes, controller data and status), FINS addresses, values decoded and encoded |
| `fuzz_melsec` | MC protocol replies from a PLC (3E and 4E TCP streams, UDP datagrams, end codes and error information, CPU model), MELSEC addresses for every series, values decoded at any offset into a read and encoded |
| `fuzz_keyence` | Host Link replies from a Keyence KV (values, error codes, models), KV addresses, values decoded at any point of a read and encoded and decoded again |
| `fuzz_panasonic` | MEWTOCOL-COM replies from a Panasonic FP (checksum, station, command, words, contacts, status), FP addresses, values decoded at any point of a read and encoded and decoded again |
| `fuzz_saia` | Ether-S-Bus replies from a Saia PCD (length, checksum, sequence number, kind, elements), PCD addresses, values decoded, encoded and decoded again |
| `fuzz_unitronics` | PCOM replies from a Unitronics PLC (TCP header, ASCII and binary messages, checksums, unit, command, values), operand addresses, values decoded, encoded and decoded again |
| `fuzz_bacnet` | BACnet/IP datagrams from a device (BVLC, NPDU with routing, APDUs, ReadProperty and ReadPropertyMultiple answers, errors, rejects, aborts, I-Am), BACnet addresses, values decoded (nested, every tag type) and encoded and decoded again |
| `fuzz_pccc` | EtherNet/IP packets from an SLC 500 or MicroLogix (encapsulation headers, SendRRData and SendUnitData items, Execute PCCC replies with STS and EXT STS, Forward Open replies, identity), data file addresses (also formatted and parsed again), values decoded at any element of a read and encoded and decoded again |
| `fuzz_cip` | EtherNet/IP and CIP replies from a controller (encapsulation stream, SendRRData items, CIP replies, Multiple Service Packets, identity, tag lists, templates), structures decoded with templates, tag addresses, route paths, values encoded and decoded |
| `fuzz_write_policy` | write policies (valid or not) with an address and a value: a denied address must never be writable |
| `fuzz_kube` | Kubernetes API responses of the deploy controller (Deployment and Pod lists, Status objects) and registry entries rendered into an edge's objects |

```bash
CC=clang cmake -S server -B server/build-fuzz -G Ninja -DOPCUA_SERVER_FUZZ=ON \
  -DOPCUA_SERVER_TESTS=OFF -DOPCUA_SERVER_EXAMPLES=OFF -DCMAKE_PREFIX_PATH=/opt/open62541
ninja -C server/build-fuzz
server/build-fuzz/fuzz_sp_decode server/tests/fuzz/corpus/sp_decode -max_total_time=300
server/build-fuzz/fuzz_sp_decode crash-<hash>   # reproduce a finding
```

Every input a fuzzer found becomes a case in `test_fuzz_regressions` (`test_gw_core`).

**Chaos** (`ci/chaos.sh`) starts the sanitizer build with MQTT, Sparkplug host and edge, Modbus,
S7, S7CommPlus, ADS, FINS, MELSEC, Keyence, Panasonic, Saia, Unitronics, EtherNet/IP, PCCC, BACnet, WebSocket and OPC UA client connectors, routes and bridges (`ci/chaos/chaos.json`), then at the
same time:

- sends malformed HTTP, oversized headers and bodies, hundreds of idle and half-sent connections,
  mutated JSON to every API route and WebSocket garbage, and calls the PLC services of the `s7`
  and `modbus` connectors with plausible and hostile arguments against the misbehaving devices
  below (`ci/chaos/http_ws_chaos.py`);
- publishes malformed Sparkplug and JSON payloads to every subscribed topic and kills and restarts
  the broker (`ci/chaos/mqtt_garbage.py`);
- corrupts what Mosquitto sends the server's MQTT client (lengths that lie, other packet types,
  QoS 3, bad topics and property lists, flipped, duplicated, truncated and split packets, stalls
  and resets) for an `mqtt` and a `sparkplug` connector, and plays a broker that answers garbage
  to an MQTT 3.1.1 connector (`ci/chaos/mqtt_broker_chaos.py`);
- plays a Modbus device that answers with exceptions, short, oversized or late frames, or hangs up,
  for connectors with one, four and `auto` requests in flight and with register-bit sources and
  targets (`ci/chaos/modbus_garbage.py`);
- plays an S7comm PLC that answers reads and writes with error classes, wrong item counts, short
  or oversized data, broken TPKT frames, late or not at all. It also sits between the `s7plus`
  connector and the S7CommPlus emulator, corrupting, truncating, splitting and stalling the
  PLC's replies, while the emulator is restarted now and then (`ci/chaos/s7_chaos.py`). Both
  connectors run routes and bridges with arrays, UDTs and `expand`;
- sits between the `ads` connector and the ADS emulator, corrupting the PLC's answers (lengths,
  error codes, invoke ids, notification counts, symbol tables, truncated, split and duplicated
  frames, stalls), each connection with its own share of corrupted frames, while the emulator
  goes through online changes, STOP/RUN and restarts; a second `ads` connector talks to a PLC
  that answers with random frames (`ci/chaos/ads_chaos.py`). Both run routes and an
  `ads-to-opcua` bridge with `expand`;
- sits between a `fins` connector and the FINS emulator, corrupting the PLC's FINS/TCP answers
  (lengths, FINS/TCP commands and error codes, foreign service ids, end codes, data of the wrong
  length, truncated, split and duplicated frames, stalls, resets), while the emulator switches to
  PROGRAM mode, hangs, refuses reads and restarts; two more `fins` connectors talk to a PLC that
  answers garbage over FINS/TCP and FINS/UDP (`ci/chaos/fins_chaos.py`). They run routes and
  `fins-to-opcua` bridges;
- sits between two `melsec` connectors (3E and 4E frames) and the MELSEC emulator, corrupting
  the PLC's answers (data lengths, subheaders and ASCII answers, foreign serial numbers, end
  codes, data of the wrong length, truncated, split and duplicated frames, stalls, resets), while
  the emulator goes to STOP and PAUSE, hangs, refuses reads, closes its connections and restarts;
  two more `melsec` connectors talk to a PLC that answers garbage over TCP and UDP
  (`ci/chaos/melsec_chaos.py`). They run routes and `melsec-to-opcua` bridges;
- sits between a `keyence` connector and the KV emulator, corrupting the PLC's Host Link replies (too few
  and too many values, numbers that are none or out of range, error codes, other line ends and none,
  binary bytes, truncated, split, duplicated and late replies, resets), while the emulator goes to
  PROGRAM, reports errors, answers late, hangs, refuses reads and restarts; a second one talks to it over
  UDP, and two more to a PLC that answers garbage over TCP and UDP (`ci/chaos/keyence_chaos.py`). They run
  routes and `keyence-to-opcua` bridges;
- sits between a `panasonic` connector and the FP emulator, corrupting the PLC's MEWTOCOL-COM replies (data
  of the wrong length or no hexadecimal digits, wrong checksums, error codes, other stations and commands,
  other line ends and none, truncated, split, duplicated and late replies, resets), while the emulator goes to
  PROG, reports errors, answers late, hangs, stops taking expansion frames, refuses reads and restarts; a second
  one talks to it over UDP, and two more to a PLC that answers garbage over TCP and UDP
  (`ci/chaos/panasonic_chaos.py`). They run routes and `panasonic-to-opcua` bridges;
- sits between a `saia` connector and the PCD emulator, corrupting the PLC's Ether-S-Bus replies (data of the
  wrong length, refusals, other sequence numbers and kinds, wrong lengths and checksums, truncated, duplicated,
  lost and late datagrams), while the emulator goes to STOP and HALT, loses requests, answers late, hangs, refuses
  reads and restarts; a second one talks to it directly, a third to a PLC that answers garbage
  (`ci/chaos/saia_chaos.py`). They run routes and `saia-to-opcua` bridges;
- sits between a `unitronics` connector and the Unitronics emulator, corrupting the PLC's PCOM replies (data of
  the wrong length, no hexadecimal digits, other message ids, modes, units and commands, wrong lengths and
  checksums, truncated, split, duplicated and late replies, resets), while the emulator leaves requests
  unanswered, drops its connections, answers late, hangs and restarts; a second one talks to it directly, a third
  to a PLC that answers garbage (`ci/chaos/unitronics_chaos.py`). They run routes and `unitronics-to-opcua`
  bridges;
- sits between two `bacnet` connectors and the BACnet emulator, corrupting the device's UDP
  answers (BVLC and NPDU headers, network messages, tags and lengths that lie, foreign invoke
  IDs, other PDU types, segmented answers, truncated and duplicated datagrams, silence), while
  the emulator goes non-operational, reports faults, stops answering and restarts; two more
  `bacnet` connectors, one routed to another network, talk to a device that answers garbage
  (`ci/chaos/bacnet_chaos.py`). They run routes and `bacnet-to-opcua` bridges;
- sits between two `pccc` connectors (over a CIP connection and unconnected) and the PCCC
  emulator, corrupting the processor's EtherNet/IP answers (encapsulation lengths, commands,
  sessions and status, sender contexts, sequence counts and TNS, item counts, types and lengths,
  CIP and PCCC errors, data of the wrong length, truncated, split and duplicated packets, stalls,
  resets), while the emulator goes to program mode, faults, drops its connections, hangs and
  restarts; two more `pccc` connectors talk to a processor that answers garbage
  (`ci/chaos/pccc_chaos.py`). They run routes and `pccc-to-opcua` bridges;
- sits between a `cip` connector and the Logix emulator, corrupting the controller's EtherNet/IP
  answers (encapsulation lengths, commands, sessions and status, sender contexts, item counts,
  CIP status, Multiple Service Packet offsets, type codes and handles, data of the wrong length,
  truncated, split and duplicated frames, stalls, resets), while the emulator switches to PROGRAM
  mode, reports major faults, refuses Multiple Service Packets, closes its connections, hangs and
  restarts; a second `cip` connector talks to a controller that answers garbage
  (`ci/chaos/cip_chaos.py`). Both run routes and `cip-to-opcua` bridges with structures, arrays,
  strings and bits;
- runs an [edge fleet](edge-fleet.md) in the same process: the registry (`hub.fleet`) publishes
  the config of edge `chaos-edge` (`hub.edge`, an ADS PLC behind the corrupting proxy), whose points
  change every few seconds, while forged, unsigned, replayed and broken configs and status
  messages are published on the `uns/$edge/...` topics and the API gets broken edge entries;
- deploys that edge on click to a Kubernetes API that answers wrong, late, huge, truncated or not at
  all (`ci/chaos/kube_chaos.py`), while the API is asked to deploy, undeploy and render edges;
- points one OPC UA client connector at an endpoint that never exists.

The run fails when the server exits, `/healthz` stops answering, or the sanitizers report anything,
including leaks at shutdown. A connector that loses its peer reports `reconnecting`/`degraded`, the tags it feeds go to
`uncertain` or `bad` quality with a `status_detail` (routes: `source_loss`, see
[REST API](rest-api.md#routes)), and it never takes the process down.

### PLC faults

Chaos attacks the gateway with garbage. `ci/plc_faults.py` asks something else: do the PLC
connectors behave as a shop floor needs, when a PLC fails the ways real ones do?

**Setup.**
- It starts one PLC of each kind: s7, a python-snap7 server; modbus, a small in-process server;
  s7plus, ads, fins, cip, melsec, keyence, panasonic, saia, unitronics, bacnet and pccc, the emulators.
- Each PLC sits behind a proxy (for BACnet and Saia, a UDP one) that can pass traffic, drop it (a pulled cable), slow it, or refuse
  connections.
- The gateway runs one connector and one bridge per PLC, reconnecting with 1 s to 60 s backoff.
- A counter in every PLC ticks every 100 ms.

**Faults**, one PLC at a time:

| Fault | What happens |
|---|---|
| `cable` | traffic stops, connections stay open (6 s) |
| `reset` | every connection is reset |
| `off` | connections are reset and new ones refused (6 s) |
| `slow` | 200 ms more latency in each direction (6 s) |
| `restart` | the PLC process is stopped and started again, its memory and sessions lost |
| `mode` | the PLC leaves RUN (ADS state, FINS mode, CIP program mode, MELSEC STOP, Keyence PROGRAM, Panasonic PROG, Saia STOP, S7 CPU stop, BACnet non-operational, PCCC program mode) |
| `fault` | a major fault (CIP, PCCC) |

BACnet/IP runs over UDP: under `cable` and `off` its proxy drops datagrams, and `reset` has no
connection to reset.

**Checks**, for each fault:

- The connector notices within 6 s: its tags are no longer `good`, never a stale good value. Under
  `slow` and `reset` it may stay up, but values must keep coming under `slow`.
- The other PLCs' counters keep moving.
- A write issued during the fault ends `applied` or `failed` (a `write_failed` warning on the
  bridge), never stale or lost.
- The tags are `good` again within 12 s after the fault ends.
- The REST API answers within 1 s throughout.

```bash
ci/plc_faults.py server/build/opcua-server /tmp/faults            # every PLC
ci/plc_faults.py server/build/opcua-server /tmp/faults ads cip    # some
```

It needs python-snap7 3.8 and s7commplus 0.9 and uses ports 15500–15599. It is not part of CI because it runs for several minutes
and needs those packages.

## Continuous integration

| Workflow | Runs | Does |
|---|---|---|
| `build.yml` | pushes to `main`, pull requests | `ci/module_size.py` (no source file over 500 lines), `ci/connector_modules.py` and `ci/connector_schemas.py --check` ([connector modules](connector-modules.md#the-rules-and-what-checks-them) stay separate), `lab/tools/gen_lab.py --check` (the lab's generated files match `lab/line.json`), builds the image |
| `e2e.yml` | pushes to `main`, pull requests | `ci/e2e.sh` (30 s throughput), `ci/pod-smoke.sh`, `ci/k8s-check.sh`, `ci/kind-e2e.sh` |
| `release.yml` | pushes to `main`, tags `v*.*.*` | pushes the image to GHCR; on tags also the Helm chart |
| `robustness.yml` | pushes to `main`, pull requests that change `server/`, `config/` or `ci/`, weekly | `ci/sanitize.sh`, `ci/connector_modules.sh` (the server without connector modules, and with one from outside the tree), `ci/chaos.sh` (120 s; 15 min weekly), `ci/fuzz.sh` (60 s per target; 30 min weekly) |
| `docs.yml` | pushes to `main`, pull requests that change `docs/`, `website/` or the connector schemas | builds the site (fails on broken links and an out-of-date connector reference); on `main` deploys it to GitHub Pages |

### Module size

No C file of the server (`server/src`, `server/api`, `server/connectors`) has more than 500 lines. `python3 ci/module_size.py` checks it; CI
runs it on every pull request. Split a module that would grow past the limit into files by
concern (for example the S7comm client: connection, read/write, user data) with an internal
header `<module>_int.h` for the types and functions they share, and add the files to `GW_SRC` in
`server/CMakeLists.txt` or, in a connector module, to its `connector.cmake`. Files that were larger before the rule are listed with their size in
`ci/module_size.allow`: they may shrink, never grow, and come off the list once split
(`python3 ci/module_size.py --update` lowers the entries).

## Documentation site

The site is [Docusaurus](https://docusaurus.io) in `website/`; its content is `docs/`.

```bash
cd website
npm ci
npm start          # live preview on http://localhost:3000/opcua-server/
npm run build      # fails on broken links, and runs ci/connector_docs.py --check first
```

[Connector reference](connector-reference.md) is generated from the connector kinds' JSON
Schemas (`server/connectors/<kind>/kind.json`, and `server/schema/connectors/*.json` for the core's own
kinds): after changing a schema, run
`python3 ci/connector_docs.py`. Every setting needs a `description`; `test_gw_core` and the
check both fail on one without.

Pages are plain Markdown (not MDX), so they read the same on GitHub. Links to other pages are
relative `.md` links; links to files outside `docs/` (configs, scripts) become links to GitHub.
Add a new page to `website/sidebars.js`. Mark a full configuration with
`<!-- config: name -->` before its `json` block, and a bridge with `<!-- example: name -->`:
`test_gw_core` validates them.

### Diagrams

Small flows and sequences are Mermaid blocks in the pages. The two large pictures are SVGs drawn
by scripts, so they can be changed like code:

| Image | Script |
|---|---|
| `docs/architecture.svg` (and `docs/architecture.png` for the README) | `docs/diagrams/architecture.py` |
| `docs/edge-fleet.svg` | `docs/diagrams/edge-fleet.py` |

```bash
python3 docs/diagrams/architecture.py docs/architecture.svg
python3 docs/diagrams/edge-fleet.py docs/edge-fleet.svg
node docs/diagrams/png.js "$PWD/docs/architecture.svg" "$PWD/docs/architecture.png" 2   # needs Playwright
```

## Specifications

Changes are planned with [OpenSpec](https://github.com/Fission-AI/OpenSpec) in `openspec/changes/`:
a proposal, a design, spec deltas with scenarios, and tasks. A task is ticked when it is
implemented and verified by an automated test.
