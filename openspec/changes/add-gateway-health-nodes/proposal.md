# Proposal

Priority: P1 (from the comparison with Kepware, Softing, Ignition and HighByte).

## Why

Operators and SCADA systems watch OPC UA, not the REST API. Kepware's per-device `_System._Error`, `_Enabled` and statistics tags are what plants alarm on. The gateway reports connector and bridge state only through `/connectors/{id}/status`, `/bridges/{id}` and `/readyz`, so an OPC UA client cannot see that a PLC is unreachable except through bad quality on each value. See `openspec/research/2026-12-connectivity-servers.md`.

## What Changes

- Every connector and bridge appears in the address space as an object with its state: `State`, `LastError`, `Since`, `ValuesIn`, `ValuesOut`, `Errors`, `Reconnects`, and a writable `Enabled` (admin role, or a configured OPC UA role).
- Connectors are modelled on the OPC UA Devices companion specification (OPC 10000-100): instances under `DeviceSet` with `DeviceHealth` (NORMAL, FAILURE, CHECK_FUNCTION, OFF_SPEC, MAINTENANCE_REQUIRED). Where the kind knows them, `Manufacturer`, `Model`, `SerialNumber`, `SoftwareRevision` come from the device (S7 CPU identification, ADS device info).
- The values update when the state changes, not on a timer. A write to `Enabled` starts or stops the connector like `POST /connectors/{id}/start|stop`.
- The REST status gains the same counters (`reconnects`), so both views agree.

## Impact

`gw_ua.c` (or a new `gw_ua_health.c`), `gw_conns.c` and `gw_bridges.c` hooks, the DI nodeset (loaded from `nodeset_files` or bundled), docs `connectors.md`, `rest-api.md`, `features.md`.
