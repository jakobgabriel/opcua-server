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
- Embed the kind's config schema. It requires `host` for TCP and `device` for RTU, so
  `--validate` and the API refuse incomplete connectors.
- Build: libmodbus in CMake (pkg-config) and in the Docker builder and runtime images.
- Tests: unit tests for the address parser and codec; an end-to-end scenario against a
  libmodbus TCP server inside `test_e2e`.
- Docs: connectors, protocols (with a validated example), features, architecture, development
  dependencies, third-party licences, README roadmap.

## Impact

- New files: `server/src/gw/gw_modbus.[ch]`, `server/src/gw/gw_kind_modbus.c` and
  `server/schema/connectors/modbus.json`.
- New runtime dependency: libmodbus (the Alpine `libmodbus` package).
- No change to existing kinds, routes, bridges or the API. `GET /api/v1/connector-kinds` lists
  one more kind.
