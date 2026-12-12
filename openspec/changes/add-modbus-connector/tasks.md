# Tasks

## 1. Codec and kind
- [x] 1.1 `gw_modbus.[ch]`: address parser (unit default, address base, tables, types, orders, range) and register codec with range checks; unit tests in `test_gw_core`
- [x] 1.2 `gw_kind_modbus.c`: TCP and RTU start, batched read with one-by-one fallback, FC 5/6/15/16 writes, error classification (bad value vs. reconnect)
- [x] 1.3 `server/schema/connectors/modbus.json` (host/device required by mode) embedded; kind registered; kind count test updated
- [x] 1.4 Unit ids checked per mode (libmodbus refused 248–254 silently); RTU broadcast writes; `degraded` on timeouts and TCP reconnect after `reconnect_after_timeouts`; RTU `rs485`, `byte_timeout_ms`, `request_delay_ms`, `broadcast_delay_ms`; connector `poll_interval_ms` as the route default
- [x] 1.5 Runtime: a lost connection clears the old instance's `degraded` reason (e2e: degraded -> reconnecting -> running)

## 2. Build
- [x] 2.1 CMake: libmodbus via pkg-config, linked into `gw_core`
- [ ] 2.2 Dockerfile: `libmodbus-dev` in the builder, `libmodbus` in the runtime (edited; the Alpine image build is not run here because the package mirror is blocked; CI builds it)

## 3. Bridge
- [x] 3.1 `gw_bridge_mb_in.c` (`modbus-to-opcua`): points as tags, one batched read per poll, scale/offset, unit/description/EU range, writable points with write-back and re-poll, uncertain while disconnected; schema, OpenAPI, validation (422s)

## 4. Tests
- [x] 4.1 e2e `test_modbus` against a libmodbus TCP server: polled routes for every table and several types/orders, batched read with exception fallback, tag → FC16 write, API writes, 422 for range, read-only targets and unit ids, 502 for exceptions, a muted device (degraded → reconnect → running), reconnect with 503 in between
- [x] 4.2 e2e `test_modbus_bridge`: datatypes, units, bad point, four requests for six points, OPC UA write-back with scaling, REST write to a coil, 422s, uncertain while disconnected
- [x] 4.3 e2e `test_modbus_rtu` over a pseudo-terminal: read, FC16 write, broadcast write, a silent unit does not take the bus down, unit 0 not readable
- [x] 4.4 valgrind: no errors and nothing definitely lost on the server over the three Modbus scenarios

## 5. Docs and deployment
- [x] 5.1 `connectors.md`, `bridges.md` (validated example), `protocols.md` (validated example), `rest-api.md`, features, architecture, development deps, LICENSE-THIRD-PARTY, README, examples/bridges, website, industrial-protocols status
- [x] 5.2 Serial devices: Docker, Compose (commented override) and Helm (validated values block)
