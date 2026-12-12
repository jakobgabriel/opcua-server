# Proposal

## Why

Modbus is the protocol most shop-floor auxiliaries still speak: temperature controllers, dosing
units, chillers, energy meters and VFDs. Many of them have no OPC UA server. The protocol
evaluation (`docs/industrial-protocols.md`) ranks Modbus TCP/RTU first. The connector interface
was designed so that a new protocol is a new kind, not a change to routes, bridges or the API.

## What Changes

- Add a `modbus` connector kind built on libmodbus (LGPL-2.1+, linked dynamically):
  - Modbus TCP (`host`, `port`) and RTU (`device`, `baud`, `parity`, `data_bits`, `stop_bits`);
  - capabilities `read` and `write`. Routes from a `modbus` source poll it, because Modbus
    has no subscriptions;
  - the address `[<unit>/]<table>/<offset>[:<type>[:<order>]]` covers coils, discrete inputs,
    input registers and holding registers, 16/32/64-bit integers, 32/64-bit floats and
    fixed-length strings, in four byte orders;
  - batched reads, with a one-at-a-time fallback when a batch draws an exception;
  - writes with FC 5/6/15/16 and range checks before sending;
  - exceptions, CRC errors and timeouts give `bad` values; connection errors reconnect.
- Add a `modbus-to-opcua` bridge: a declared point list becomes bridge-owned OPC UA variables,
  read with one batched connector read per poll interval. Each point can have
  `scale`/`offset`, a unit, a description and an EU range; `writable` points (coils and holding
  registers) write back.
- Harden the kind for real buses:
  - consecutive timeouts mark the connector `degraded`, and on TCP reconnect after
    `reconnect_after_timeouts`;
  - unit ids are checked per mode, so libmodbus no longer silently keeps the previous unit;
  - RTU broadcast (unit 0) writes don't wait for a reply that never comes;
  - RTU options: `rs485`, `byte_timeout_ms`, `request_delay_ms`, `broadcast_delay_ms`;
  - a connector-level `poll_interval_ms` sets the default for routes and bridges.
- Fix the connector runtime: a lost connection now clears the old instance's `degraded` reason.
  Before, a connector that had been degraded stayed `degraded` after reconnecting.
- Embed the kind's config schema. It requires `host` for TCP and `device` for RTU, so
  `--validate` and the API refuse incomplete connectors.
- Build: libmodbus in CMake (pkg-config) and in the Docker builder and runtime images.
- Tests: unit tests for the address parser, codec and unit rules. End-to-end scenarios in
  `test_e2e` run against libmodbus servers: the kind over TCP, the bridge over TCP, and RTU over
  a pseudo-terminal.
- Deployment: serial-device examples for Docker, Compose and Helm.
- Docs: connectors, protocols (with a validated example), features, architecture, development
  dependencies, third-party licences, README roadmap.

## Impact

- New files:
  - `server/src/gw/gw_modbus.[ch]`;
  - `server/src/gw/gw_kind_modbus.c`;
  - `server/src/gw/gw_bridge_mb_in.c`;
  - `server/schema/connectors/modbus.json`;
  - `examples/bridges/modbus-to-opcua.json`.
- New runtime dependency: libmodbus (the Alpine `libmodbus` package).
- Existing kinds and bridges are unchanged. Routes take their default poll interval from the
  connector's `poll_interval_ms` when it has one. The API lists one more connector kind and one
  more bridge type (schema and OpenAPI updated).
