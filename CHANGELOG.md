# Changelog

Notable changes to opcua-server. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project uses
[Semantic Versioning](https://semver.org/) from its first release on.

## [Unreleased]

### Added

- **Scripts**: the method `Scripting/ExecuteScript` runs JavaScript on the server, which reads, writes, browses and
  calls methods in one go. It is there by default for signed-in users; a script may do what its caller may, and has
  limits for time, memory and its share of the server. The new config section `scripts` opens it to anonymous
  sessions, limits it to some users or removes it. The interpreter is own code. See `docs/scripting.md`.
- **OPC UA Studio guide**: describes the redesigned web UI (navigation, lists with details, forms for creating
  and editing, dark theme, charts, phone layout) and its accessibility, with new screenshots and a new tour video.
  It covers the data-flow picture of the overview, the search for nodes, the recent servers and the phone menu.
- **OPC UA Studio guide**: the new pages for scripts, the dashboard, device writes and the edge fleet, and the quick jump.
- **Connector modules**: each PLC and device connector (`ads`, `bacnet`, `cip`, `fins`, `keyence`, `melsec`,
  `modbus`, `panasonic`, `pccc`, `rest`, `s7`, `s7plus`, `saia`) is a directory of its own in `server/connectors` with
  its codec, kind, bridge, schemas, unit tests, fuzz targets and emulator, and sees the server only through the
  headers in `server/api`. `-DOPCUA_CONNECTORS=s7,modbus` (image: `--build-arg CONNECTORS=...`) builds a server
  with fewer connectors, `-DOPCUA_EXTRA_CONNECTORS=<dir>` one with connectors from outside this repository, so a
  connector can move to a repository of its own. A config that uses a kind the build does not have is refused
  with `connector kind '<kind>' is not in this build`. `examples/connector-memory` is a module to start from.
- **Saia PCD PLCs**: the `saia` connector kind and the `saia-to-opcua` bridge, an own implementation of
  Ether-S-Bus (UDP) for PCD1, PCD2, PCD3 and PCD7 and the stations behind an S-Bus gateway. Registers (int32,
  uint32, float32 and the PCD's own float `ffp`), flags, inputs, outputs, timers, counters and, read-only, data
  blocks. Also an edge PLC kind. Tested against an emulator, not yet on a real PLC.
- **Panasonic FP PLCs**: the `panasonic` connector kind and the `panasonic-to-opcua` bridge, an own
  implementation of MEWTOCOL-COM over TCP and UDP for FP7, FP0H, FP-XH and others, with standard and expansion
  frames. Also an edge PLC kind. Tested against an emulator, not yet on a real PLC.
- **Keyence KV PLCs**: the `keyence` connector kind and the `keyence-to-opcua` bridge, an own implementation
  of Host Link (upper link) over TCP and UDP for KV-8000, KV-7000, KV-5000/3000, KV-NANO and KV-X500. Also
  an edge PLC kind. Tested against an emulator, not yet on a real PLC.
- **Address quarantine** in all PLC connectors: an address the device refuses is left out of the polls
  for `quarantine_s` (default 60 s, doubling up to an hour) and no longer makes the connector read its
  whole batch address by address in every poll. Its value stays `bad` with the reason. The status has
  `quarantined` and `quarantined_addresses`; a read over the API asks the device at once.
- **Poll rates per point** in the PLC bridges: `source.rates` names intervals (`{"fast": 100, "slow":
  10000}`) and a point picks one with `rate`. Each rate is read on its own; slower ones are read in
  parts, so a large slow group does not hold up a fast one. In `ads-to-opcua` a rate is the notification
  cycle. The bridge's status has `polling`: points, polls, errors, overruns and duration per rate.
- After a write from OPC UA the PLC bridges read the written point back also when a poll is running.
  Before, it could show the old value until the next one.
- **Bursts of writes** to a PLC: with `writes.coalesce` a newer write replaces the one that still waits
  for the same address, so a slider ends with its last value instead of a queue. Booleans, 0 and 1,
  addresses in `writes.ordered` and method calls are always sent, and what was set before them is not
  dropped. `writes.priority: "writes"` sends writes before the next read. Off by default. The status
  counts `writes_coalesced`; the audit has the result `superseded`.
- The `modbus` connector learns which unused registers a device does not have and no longer reads
  across them (`max_gap`).
- **Write policy for PLC connectors**: `write_policy` in the config of `modbus`, `s7`, `s7plus`,
  `ads`, `fins`, `melsec`, `keyence`, `panasonic`, `saia`, `cip`, `pccc` and `bacnet` connectors, checked for every write whatever
  its way (REST, route, bridge, method).
  - `mode` (`read_only`, `allowlist`, `open`) with `allow` and `deny` address patterns; limits per
    address (`min`, `max`, `max_step`, `values`); rates; `refuse_when` the PLC is stopped or
    reports a fault, asked right before the write; `verify` reads the value back.
  - Methods that change a device need a `call:<method>` entry in `allow` once there is a policy.
  - A policy change applies without a reconnect; bridge points it forbids are read-only nodes.
  - Without a policy everything stays writable as before; the server names such connectors in a
    warning at start.
- **Four-eyes writes**: a limit with `four_eyes: true` holds a REST write (202 with a `hold_id`) until
  another token confirms it at `/api/v1/writes/holds/{hold_id}/confirm`, for `confirm_within_s` at most.
  Routes, bridges and OPC UA cannot write such an address. The audit names both tokens.
- **OPC UA write rights**: `auth.writes` (`anyone`, `authenticated`, `role`),
  `auth.writes_need_encryption`, the user role `operator` and `write_tags` per user decide who may
  write variables and call methods. The default stays `anyone`.
- **Token scopes**: `scopes` limits an operator token to connectors and tags, also for values that
  reach a PLC through a route or bridge.
- **Signed write commands to edges**: the central server signs each DCMD to a registered edge and the
  edge refuses unsigned, forged, changed, expired and replayed ones, so broker access alone no longer
  lets anybody write to an edge's PLC. Refusals are in the edge's status, log and audit.
  **Upgrade the central server before the edges**, or set `hub.edge.accept_unsigned_commands` meanwhile.
- **`hub.edge.writes: "off"`** switches writing to an edge's PLC off at the edge itself, and
  **`hub.edge.write_policy`** sets limits there that the central server can only tighten.
- **Write audit**: every attempt to change a device with its value, result and who made it (API
  token, OPC UA user, source address), at `GET /api/v1/audit/writes`, in the log and optionally in
  a rotated file (`hub.audit`).
- **Audit events**: `hub.audit.opcua_events` sends the write audit as OPC UA events
  (`AuditWriteUpdateEventType`) of the Server object as well. Off by default.
- **Write freeze**: `POST /api/v1/writes/freeze` and `/unfreeze` refuse and allow all writes to
  devices; kept over a restart with `hub.persist`. OPC UA clients get
  `BadUserAccessDenied` for a point of a device at once. See `docs/plc-writes.md`.
- **Allen-Bradley SLC 500 / MicroLogix (PCCC)**: the `pccc` connector kind, an own C
  implementation of PCCC sent with Execute PCCC on EtherNet/IP, over a CIP connection (Forward
  Open, the default) or as unconnected messages (`connected: false`). For SLC 5/05, MicroLogix
  1100/1400, and older processors behind a 1761-NET-ENI.
  - Addresses are data files as in RSLogix 500: `N7:0`, `N7:0/3`, `B3/28`, `F8:2`, `L9:0`,
    `ST10:1`, `A11:0`, `S:1`, `O:0/2`, `I:1.2/3`, `T4:0.ACC`, `T4:0/DN`, `C5:0.PRE`, `R6:0.POS`.
  - Reads are batched into protected typed logical reads per file of up to 236 bytes
    (`max_bytes`, `max_gap`); a refused batch is read address by address. Bits are written with
    a masked write that leaves the other bits of the word alone.
  - The status word S:1 sets the state: program and test mode and major faults make the
    connector degraded and values uncertain. Closed connections are reopened without a gap.
  - Also the `pccc-to-opcua` bridge, `pccc` as an edge PLC kind, a stdlib PCCC emulator for the
    tests, `fuzz_pccc`, a PCCC chaos run (`ci/chaos/pccc_chaos.py`) and pccc in
    `ci/plc_faults.py`. See `docs/allen-bradley-pccc.md`.
- **BACnet/IP**: the `bacnet` connector kind, an own C implementation of BACnet/IP for building
  automation devices (HVAC controllers, chillers, meters), directly or behind a BACnet router.
  - Addresses are objects and properties: `analog-input:3`, `av:12`, `bo:1`,
    `msv:2.state-text[1]`, `device:1234.object-name`; present-value by default.
  - Reads are batched into ReadPropertyMultiple per object, with fallbacks for small APDUs and
    devices without it. Status flags and the device's system-status set the quality.
  - Writes use WriteProperty at a priority (`write_priority`, `options.priority`); `null`
    relinquishes.
  - Who-Is finds the device instance; browse lists the object-list with names.
  - Also the `bacnet-to-opcua` bridge, `bacnet` as an edge PLC kind, a stdlib BACnet emulator
    for the tests, `fuzz_bacnet`, a BACnet chaos run (`ci/chaos/bacnet_chaos.py`) and bacnet in
    `ci/plc_faults.py`, with a UDP proxy. See `docs/bacnet.md`.
- **Mitsubishi MELSEC**: the `melsec` connector kind, an own C implementation of the MC protocol
  (SLMP) with binary 3E and 4E frames over TCP and UDP, for the Q/L, iQ-R and iQ-F (FX5) series.
  - Addresses are devices: `D100`, `D100:float32`, `M10`, `X1F`, `W1A:int32`, `ZR1000`, `D10.A`,
    `D300:string20`. Words are int16 by default and in `cdab` order (low word first, as the CPU stores them).
  - Reads are batched into Batch Read requests of up to 960 words; writes use Batch Write.
  - The CPU model is logged at start. SD203 reports the run state: STOP and PAUSE make the
    connector degraded and values uncertain.
  - Late answers never reach the values: 4E matches the serial number, a 3E TCP connection is
    reopened after a timeout, and late UDP datagrams are dropped.
  - Also the `melsec-to-opcua` bridge, `melsec` as an edge PLC kind, a stdlib MC emulator for the
    tests, `fuzz_melsec`, a MELSEC chaos run (`ci/chaos/melsec_chaos.py`) and melsec in
    `ci/plc_faults.py`. See `docs/mitsubishi-melsec.md`.
- **Laptop lab** (`lab/`): `docker compose up -d --build` starts an extrusion line.
  - **PLCs**: a Beckhoff head PLC (ADS) and eight machine PLCs over S7comm, S7CommPlus, FINS,
    Modbus TCP and EtherNet/IP (two extruders, vacuum tank, cooling bath, puller, online lamination,
    cutter, packaging).
  - **UNS**: the gateway puts every PLC variable into the UNS `acme/Werk1/Extrusion/Line3` in OPC UA
    and on MQTT.
  - **Node-RED 5** simulates each machine in its own flow and runs the head PLC's program, which
    commands the machines through the UNS.
  - **Leitstand**: a second Node-RED (Dashboard 2.0, port 1881) is the Leitstand. It starts, stops
    and resets the line and sends setpoints and orders, all through the head PLC only. A line
    dashboard shows KPIs and OEE, and a simulation page injects faults and switches PLCs off.
  - **One source**: the line is one file, `lab/line.json`. `lab/tools/gen_lab.py` generates the
    gateway config and the flows from it.
  - **Studio**: `--profile studio` adds the OPC UA Studio web app, built from an opcua-studio
    checkout.
  - **Emulators**: the protocol emulators in `server/tests/fixtures` listen on `$EMU_HOST` when it
    is set. The ADS emulator takes extra symbols (`--symbols`), the CIP emulator extra tags
    (`--tags`).
  - See `docs/deployment/laptop-lab.md`.

- **PLC fault harness** (`ci/plc_faults.py`): puts every PLC kind (s7, s7plus, ads, fins, cip,
  modbus) behind a fault proxy and checks how the gateway copes with each fault.
  - **Faults**: a pulled cable, a connection reset, a PLC switched off, a slow network, a PLC
    restart, a PLC out of RUN and a CIP fault.
  - **Checks**:
    - the connector notices within seconds;
    - the other PLCs keep updating;
    - a write during the fault ends applied or failed, never stale or lost;
    - the connector recovers;
    - the API stays fast.

  See `docs/development.md`.

- **S7 PLC services as methods**: the own S7comm client now has every client service of snap7,
  and the `s7` connector offers them on `POST /connectors/{id}/call`: `get_clock`, `read_szl`,
  `szl_list`, `list_blocks`, `block_info`, `upload_block`, `db_get`, `get_protection`,
  `get_cp_info` and the session password always; `set_clock`, `plc_stop`, `plc_hot_start`,
  `plc_cold_start`, `copy_ram_to_rom`, `compress`, `download_block`, `delete_block`, `db_fill` and
  `exchange` (a raw PDU) only with the new setting `allow_plc_control`. Several items are written
  in one request where the PDU allows. See `docs/siemens-s7.md`.

- **Modbus**: the own client has every master function of libmodbus and more: report server id
  (17), mask write register (22), read/write multiple registers (23), read device identification
  (43/14) and raw requests, as `modbus` methods (`report_server_id`, `mask_write_register`,
  `read_write_registers`, `read_device_identification`, `in_flight`, and `raw_request` with the
  new `allow_raw_requests`). Register bits are addresses (`hr/40.3`) and are written with function
  22 (`mask_write`; read, change, write for devices without it). `max_in_flight: "auto"` finds how
  many requests in flight a device copes with and keeps the ceiling across restarts. `rts` and
  `rts_delay_us` switch an RS-485 driver by RTS; `trace` logs every frame at debug level.

- **Allen-Bradley EtherNet/IP**: the `cip` connector kind, an own C implementation of
  EtherNet/IP and CIP explicit messaging for ControlLogix, CompactLogix, Micro800 and other
  controllers with CIP symbolic tags. Addresses are tag names (`Motor1.Speed`,
  `Program:Main.Count`, `Grid[1,2]`, `Status.3`, `Speeds[0]{10}`, optional `:DINT` types), routed
  through the chassis with `path` (`1,0`). Reads are packed into Multiple Service Packets
  (`max_packet`), large values are read with Read Tag Fragmented, and structures (UDTs) are
  decoded to JSON with the controller's templates. Writes take the type the controller reported;
  bits use Read-Modify-Write, strings are written as STRING structures. Browse lists controller
  and program tags, members and elements from the controller's tag list, without system and
  module tags. PROGRAM mode and major faults make the connector degraded and values uncertain; a
  session the controller closed is registered again without a gap in the values. Also the
  `cip-to-opcua` bridge, `cip` as an edge PLC kind, a stdlib Logix emulator for the tests,
  `fuzz_cip` and an EtherNet/IP chaos run (`ci/chaos/cip_chaos.py`). See
  `docs/allen-bradley-cip.md`.

- **Connector reference**: `docs/connector-reference.md` lists every setting of every connector
  kind with its type, limits, default and meaning, generated from the kinds' JSON Schemas by
  `ci/connector_docs.py`; the docs build fails when it is out of date. Every setting in the
  schemas now has a description, so `GET /api/v1/connector-kinds` explains them too.
  `connectors.md` gained an overview of what each kind can do and fuller descriptions of the
  MQTT, REST and Sparkplug kinds.

- **Omron FINS**: the `fins` connector kind, an own C implementation of FINS/TCP (with the node
  address handshake) and FINS/UDP for Omron CS/CJ/CP and NJ/NX controllers. Addresses are memory
  areas (`D100:float32`, `CIO0.05`, `W10.3`, `E0_100`, `T0`, `TF0`) with 16/32/64-bit integers,
  REAL/LREAL, BCD and strings, low word first by default. Reads are batched into Memory Area Reads
  per area (`max_words`, `max_gap`), with a one-by-one fallback when the PLC refuses a batch; bits
  are written with the area's bit code. The CPU model is logged at connect, and PROGRAM mode
  makes the connector degraded and values uncertain, as does a CPU fatal error. A FINS/TCP
  connection the PLC closed while idle is opened again and the request repeated, without a gap
  in the values; over UDP late datagrams and answers from other nodes are dropped. Also the `fins-to-opcua` bridge, `fins` as
  an edge PLC kind, a stdlib FINS emulator for the tests, `fuzz_fins` and a FINS chaos run
  (`ci/chaos/fins_chaos.py`). See `docs/omron-fins.md`.
- **Architecture diagrams**: a layered overview (field, edge, transport, this server, north)
  (`docs/architecture.svg`, also the README image), a picture of the edge fleet, and sequence
  diagrams for a value's way through the gateway, an edge's config rollout and deploy on click.
  The two large images are drawn by scripts in `docs/diagrams`.
- **Machine folder properties**: an edge's folder at its UNS path in the central namespace shows
  `EdgeId`, `Kind`, `ConfigVersion`, `AppliedVersion`, `State`, `Online`, `PlcState`, `LastSeen`
  and `Deployment` as OPC UA properties. Two edges at one UNS path are refused
  (`409 uns_path_in_use`).
- **Deploy on click** ([docs](docs/edge-fleet.md#deploy-on-click)): with `hub.fleet.kubernetes`
  the central server creates each edge's Deployment, ConfigMap and PersistentVolumeClaim
  (`POST`/`DELETE /api/v1/edges/{id}/deploy`, `GET .../manifests`), shows their state
  (`status.deployment`: running, failed with `ImagePullBackOff`, `CrashLoopBackOff`, ...) and
  prunes orphans. PLC secrets reach the pods as `secretKeyRef`s. The Helm chart grants the Role
  with `fleet.kubernetes.enabled`. Fuzz target `kube`; a misbehaving Kubernetes API in the chaos
  run.
- **Fleet load test** (`ci/load-fleet.sh`, `fleet_load`): edges, tags, change rate; reports the
  central server's memory, CPU, delivered changes, OPC UA latency and browse times. Measured
  numbers are in [Edge fleet](docs/edge-fleet.md#sizing).
- **Fleet scale**: adding, moving or deleting an edge places only that edge's tags again; other
  edges' OPC UA nodes stay (before, every `{uns}` bridge was rebuilt). A Sparkplug BIRTH no longer
  costs time proportional to all tags of the bridge, so 100,000 tags from 1,000 edges are placed in
  seconds. Value updates and folder lookups in the OPC UA projection no longer search lists. The
  image sets `MALLOC_ARENA_MAX=2` (about 30% less memory at 100,000 tags).
- **Edge fleet: one container per PLC** ([docs](docs/edge-fleet.md)). `hub.fleet` makes a server
  the central registry of edges (PLC connection, points, UNS path) under `/api/v1/edges`. It
  signs each edge's config with Ed25519 and publishes it retained on `uns/$edge/<id>/config`.
  `hub.edge` makes a server an edge: it checks signature, id and version, keeps the config in a
  local file, runs the PLC connector and publishes it as Sparkplug B. It reports its state on
  `uns/$edge/<id>/status`. Secrets stay on the edge (`${secret:<name>}`). The registry shows
  wanted and applied versions, online state and drift between the edge's BIRTH and its points.
  Objects an edge got from the registry answer `409 managed`.
- **`{uns}` in `sparkplug-to-opcua` templates**: places each registered edge at its UNS path in
  one namespace; unknown Sparkplug nodes go below `target.unregistered` (default `Unregistered`).
- **`write_back.confirm`** on `sparkplug-to-opcua`: an OPC UA write completes when DATA brings
  the metric back, else it fails after `timeout_ms` and the old value is restored.
- **Fuzz target `edge`** (config envelopes, configs, status messages) and edge-fleet traffic in
  the chaos run (forged, replayed and broken configs; points changed while running).
- **S7 arrays and UDTs** (`s7` kind): `DB1.DBB0:real[10]` reads an array, `DB10.DBB0:UDT_Motor[4]`
  UDTs, each in one range, as JSON. UDT layouts come from TIA Portal `.udt` sources
  (`udts.files`, offsets computed by the rules for non-optimized blocks) or explicit members
  (`udts.types`). Describe lists a UDT's members with their absolute addresses. Bridge points with
  such addresses become `json` tags (OPC UA String variables holding JSON).
- **S7 UDTs over REST**: `GET/PUT/DELETE /api/v1/connectors/{id}/udts[/{name}]` declares UDTs from
  TIA Portal source text or explicit members. Changes apply to the running connection without a
  reconnect. A change that would break a route or bridge is refused with 409.
- **Connector config resources**: connector kinds can expose parts of their config as REST
  resources (`/connectors/{id}/{resource}[/{item}]`) and mark config keys as live, so changing
  them reconfigures the connector in place instead of restarting it.
- **`expand: true`** on `s7-to-opcua` and `s7plus-to-opcua` points: a struct, UDT or array point
  becomes a folder of typed OPC UA variables, one per member (`Motor1/speed`, `Grid/0/1`),
  each writable on its own. s7 takes the members from the UDT layouts; s7plus browses them
  from the PLC after each connect.
- **`expand: true`** on `ads-to-opcua` points: a TwinCAT structure or array symbol becomes one
  typed variable per member, each its own device notification. The members are browsed from the
  PLC's symbol and datatype tables after each connect, so they follow online changes.
- **ADS chaos run**: `ci/chaos/ads_chaos.py` corrupts an ADS PLC's answers through a proxy and
  plays a PLC that answers with random frames, in `ci/chaos.sh`.
- **Runtime nodesets**: upload, replace and delete NodeSet2 documents through `/api/v1/nodesets`
  without a restart; uploads are kept across restarts.
- **Method bindings** (`/api/v1/method-bindings`): implement nodeset methods with a connector
  call, a write to a connector address, or tags in and tags out.
- **Modbus TCP/RTU**: the `modbus` connector kind and the `modbus-to-opcua` bridge, with batched
  polling and write-back.
- **Siemens S7**: the `s7` connector kind (S7comm over snap7, loaded at run time) for
  S7-300/400, ET 200, LOGO! and S7-1200/1500 with PUT/GET, with Siemens addresses and types
  (STRING, WSTRING, S5TIME, DT, DTL), batched multi-variable reads, CPU STOP as uncertain
  values, data block browsing and CPU identification; the `s7-to-opcua` bridge.
- **Siemens S7CommPlus**: the `s7plus` connector kind, an own C implementation for S7-1200/1500
  with symbolic access to optimized data blocks, TLS 1.3 and access-level passwords, symbol
  browsing and batched reads; the `s7plus-to-opcua` bridge.
- **S7CommPlus structs and arrays**: a whole struct reads as a JSON object and a whole array as a
  JSON array (nested per dimension; arrays of structs as arrays of objects), batched, for reads,
  routes and bridge points. Before, they gave a bad value.
- **Beckhoff ADS**: the `ads` connector kind, an own C implementation of ADS over AMS/TCP for
  TwinCAT 2 and 3, with no TwinCAT installation on the gateway. It covers:
  - symbolic addresses with members and array indexes, and raw `ig=…,io=…:TYPE` addresses;
  - every IEC elementary type, with enums, aliases, and structures and arrays as JSON;
  - sum reads, writes and symbol resolution in batches;
  - device notifications on change, with sum-read polling above `max_notifications`;
  - RUN/STOP as quality, and a reconnect when the symbol version changes (online change);
  - route registration over UDP;
  - paged browse from the uploaded symbol table (100,000 symbols: loaded in 124 ms, a page in
    6 ms).

  Also the `ads-to-opcua` bridge on notifications, and a stdlib TwinCAT emulator for the tests.
- **Browse pages**: `GET /connectors/{id}/browse` takes `limit` (default 1000, at most 10,000),
  `offset` and `filter`, and returns `total` and `next_offset` (before, it returned all items). The page is cut on the
  connector's thread, so PLCs with 100,000 symbols list quickly. The `s7` root lists all data
  blocks in one request (a block's size moved to `describe`), and the `s7plus` catalog reloads
  back off to 10 minutes while they find nothing new.
- **OPC UA Studio** documentation: a guide to the web and desktop client, with a demo video.
- **Quality on source loss**: tags fed by a route go to `uncertain`
  (`UncertainLastUsableValue`) when the source connector disconnects or a poll fails, keeping
  the last value and its source timestamp; `source_loss: "bad"` or `"keep"` per route. Before,
  they stayed `good` with a frozen value.
- **Robustness testing**: libFuzzer targets for every parser of outside input
  (`server/tests/fuzz`), an AddressSanitizer + UBSan run of the unit and end-to-end tests
  (`ci/sanitize.sh`) and a chaos run against the live server (`ci/chaos.sh`), in CI on every
  pull request (`robustness.yml`).
- Community files: contributing guide, code of conduct, security policy, issue and pull request
  templates, this changelog.

### Changed

- The emulators moved from `server/tests/fixtures` to `server/connectors/<kind>/tests`, the connector schemas
  from `server/schema/connectors` to `server/connectors/<kind>/kind.json` (those of `opcua`, `mqtt`, `sparkplug`
  and `websocket` stay). `s7plus` no longer uses code of `s7`.
- **MQTT without libmosquitto**: the `mqtt` and `sparkplug` connectors, the MQTT bridges and the
  edge link use the server's own MQTT 3.1.1/5 client, written from the OASIS specifications, with
  TLS through OpenSSL. The image no longer contains libmosquitto (EPL-2.0); configs are unchanged.
  It honours what an MQTT 5 broker announces (Receive Maximum, Maximum QoS, Retain Available,
  Maximum Packet Size, Server Keep Alive) and refuses packets over 64 MiB, malformed lengths,
  topics with wildcards or invalid UTF-8 and topic aliases, dropping the connection with the
  reason in the connector's status. Against Mosquitto on the same host it publishes about 1.5x and
  receives about 1.2x as many QoS 0 messages per second as libmosquitto did, and about twice as
  many QoS 1 messages. Unit tests against a scripted broker, a `fuzz_mqtt` target, an e2e scenario
  over TLS (MQTT 5 and 3.1.1, a certificate from the wrong CA) and a chaos peer that corrupts what
  the broker sends cover it. libmosquitto stays a test dependency: its client checks that ours
  interoperates.

- **Sparkplug B without protobuf-c and the Tahu `.proto`**: Sparkplug payloads are encoded and
  decoded by the server's own protobuf code, written from the Sparkplug B 3.0 specification. The
  EPL-2.0 `.proto`, the code generated from it and protobuf-c are gone from the source tree, the
  image and `LICENSE-THIRD-PARTY`. Payloads are byte-for-byte the same, and coding them is faster
  (a 200-metric NDATA: encode about 3x, decode about 2x faster). Decoding now follows
  Google's protobuf: a known field sent with the wrong wire type is skipped instead of failing the
  payload, and keys longer than 32 bits are refused. An integer metric value that does not fit 64
  bits is refused with "out of range" instead of being cast (undefined behaviour before).

- **Modbus without libmodbus**: the `modbus` connector speaks Modbus TCP and RTU with its own
  client instead of libmodbus (LGPL-2.1); the image no longer contains libmodbus. Configs,
  addresses and the REST API are unchanged. New `max_in_flight` (TCP, default 1): that many
  requests go out before the first reply, matched by transaction id, so polling many ranges
  costs one round trip per `max_in_flight` requests (100 reads with 1 ms latency each way:
  228 ms before, 16 ms with 16 in flight). Every reply is checked against its request
  (function, counts, echoed address and value, transaction id; unit and CRC on RTU); a late
  reply to a timed-out request is dropped instead of being taken for the next one; RTU keeps
  the 3.5-character silence between frames and a broadcast no longer waits for a reply that
  never comes. Unit tests on exact bytes, a `fuzz_modbus` target and a chaos run with
  pipelined requests cover it.

- **Smaller modules**: no source file of the S7 connectors has more than 500 lines. The S7comm
  client, the S7CommPlus codec and transport, both kinds and the `s7plus-to-opcua` bridge are
  split into files by concern, each group with an internal header (see the source files in
  `docs/siemens-s7.md`). `ci/module_size.py` holds every C file under `server/src` to 500 lines;
  the files that were already larger are listed in `ci/module_size.allow` and may only shrink.

- **Siemens S7 without snap7**: the `s7` connector speaks S7comm with its own client instead of
  snap7 (LGPL-3.0). Nothing changes in configs, addresses or the REST API; `OPCUA_SNAP7_LIB` is no
  longer read, and the image no longer contains snap7. Reads are pipelined up to the parallel
  jobs the CPU grants (the log names them when connecting), and so are the parts of a write
  larger than one PDU (8 KB with 1 ms latency each way: 29.5 ms with snap7, 4.7 ms now); every
  reply is checked against its request before use, and late replies are dropped by PDU
  reference. The S7comm client has its own fuzz target (`fuzz_s7comm`). snap7 is still built for the tests, as an independent S7 PLC.
- **Repository**: two files written by the test emulators at the repository root are removed and
  ignored.

### Fixed

- **History of an edited tag**: after a tag was edited (`PUT /tags/{name}`), its history got a value nobody had written
  (`0` or an empty text), and reading it could fail with `BadTimestampNotSupported`. A value written without
  a source time now gets the time of the server in the history.
- **OPC UA connector: a first value could get lost.** When a server sent the first value together with
  the answer to the subscription, it was dropped, and routes and bridges had no value until the next change.
- **OPC UA connectors with different security policies** that started at the same moment could mix them up.
- **Sparkplug edge nodes could stay without their devices after a reconnect** to the broker: the
  `opcua-to-sparkplug` bridge recognised a new session by a memory address, which can come again, and
  then sent no DBIRTH. The values were missing at the host until a restart.
- **REST: a POST without `Content-Length`** (as `curl -X POST …/stop` sends it) left the connection
  open in a state in which the next request on it was never answered. The connection is now closed
  after the response.
- **MQTT 5 confirmed publishes** (Sparkplug and edge-link writes that wait for the broker's
  acknowledgement) no longer fail when the broker answers "no matching subscribers" (reason
  0x10): reason codes below 0x80 are success.
- **Docs site on phones and tablets**: 28 of 31 pages were wider than a phone screen (up to 1061
  px on 390 px) because tables were forced to the page width. Wide tables, diagrams and commands
  now scroll inside their own box. Checked on iPhone SE, iPhone 13, Galaxy S9+ and iPad Mini.
- **The image starts from a Windows checkout**: the container scripts are stripped of CRLF line
  endings when the image is built (before, `exec /usr/local/bin/entrypoint.sh failed: No such file
  or directory`), and `.gitattributes` checks text files out with LF on every OS.
- Array tags (`double[]`, `int32[]`, …) now get their OPC UA variable: the node was refused
  before because a value rank of 1 needs one array dimension.
- **A connector could stay `running` on a dead connection** when the connection broke while the
  connector was still starting (for `ads`: a bad frame right after the last start request). The
  runtime dropped that report; it now reconnects. Found by the ADS chaos run.
- **ADS datatype tables with zero-size or huge arrays**: a PLC's datatype table could make the
  decoder build millions of JSON nodes from a few bytes (an array dimension of 0, an overflowing
  product, zero-size nested structures), running out of memory. Dimensions are checked against
  the value's size and a decode creates at most a number of nodes proportional to it. Found by
  `fuzz_ads`.
- **Docker builds** failed because the build context left out `ci/build-snap7.sh`.
- **S7 replies that claim more data than asked for** count as invalid answers and make the `s7`
  connector reconnect; nothing past the bytes asked for is used. A negotiated PDU below 240 bytes
  is refused. Found by the new S7 chaos run (`ci/chaos/s7_chaos.py`).
- **Out-of-range timestamps** (`"ts": 1e300`, Sparkplug timestamps above year 9999) no longer
  overflow on their way to OPC UA. Timestamps outside years 1 to 9999 are ignored.
- A crash (use after free) when an HTTP connection closed while its response was queued.
- A crash (undefined behaviour) when an OPC UA, MQTT, Sparkplug or WebSocket peer sent an empty
  string or payload: empty values are now handled everywhere.
- NaN values from Sparkplug or OPC UA no longer hit undefined behaviour; they are sent as `null`.
- Timestamps out of the RFC 3339 range (from epoch numbers sent by peers) are clamped instead of
  overflowing.
- A crash when a config layer `$replace`d an element of an identified array (`connectors`, `tags`,
  ...) and a later layer merged into it.
- A memory leak per WebSocket `unsubscribe` with a partly invalid `tags` list.
- `nodeset_files` are loaded: the nodeset loader of open62541 is now detected at build time.
- The OPC UA client connector resolves `nsu=` addresses in namespaces the server added after
  the connection was made.
- The documentation site is deployed on every push to `main`.
- The container test stage contains the repository files the tests validate.

## 2026-12-12: the C gateway

### Added

- The gateway in C, inside the server process: tags, connectors (`opcua`, `mqtt`, `sparkplug`,
  `websocket`, `rest`), routes and bridges in six directions, with write-back, methods, events
  and quality.
- REST API with OpenAPI, WebSocket API, Server-Sent Events, health checks; tokens with `viewer`,
  `operator` and `admin` roles.
- Configuration layers: files, a `conf.d` directory, `OPCUA__*` variables and `--set`; validated
  by a JSON Schema.
- Documentation site, Kubernetes manifests (Kustomize) and a Helm chart.

### Removed

- The Python hub, CLI and examples (replaced by the C gateway).

## 2026-05-15: first version

- open62541 OPC UA server with demo content, Docker image and a Python CLI.
