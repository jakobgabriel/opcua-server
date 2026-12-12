# Tasks

## 1. Codec and kind
- [x] 1.1 `gw_modbus.[ch]`: address parser (unit default, address base, tables, types, orders, range) and register codec with range checks; unit tests in `test_gw_core`
- [x] 1.2 `gw_kind_modbus.c`: TCP and RTU start, batched read with one-by-one fallback, FC 5/6/15/16 writes, error classification (bad value vs. reconnect)
- [x] 1.3 `server/schema/connectors/modbus.json` (host/device required by mode) embedded; kind registered; kind count test updated

## 2. Build
- [x] 2.1 CMake: libmodbus via pkg-config, linked into `gw_core`
- [ ] 2.2 Dockerfile: `libmodbus-dev` in the builder, `libmodbus` in the runtime (edited; the Alpine image build is not run here, CI builds it)

## 3. Tests
- [x] 3.1 e2e `test_modbus` against a libmodbus TCP server: polled routes for every table and several types/orders, batched read with exception fallback, tag → FC16 write, API writes, 422 for range and read-only targets, 502 for exceptions, reconnect with 503 in between
- [ ] 3.2 RTU against a serial device or pty (no automated test; shares the code path except connection setup)

## 4. Docs
- [x] 4.1 `connectors.md`, `protocols.md` (validated `modbus-both-ways` example), features, architecture, development deps, LICENSE-THIRD-PARTY, README roadmap, industrial-protocols status
