# EUROMAP 63 connector

## Why

Injection moulding machines from before EUROMAP 77 exchange data with a central computer through text files in a shared folder (EUROMAP 63). Many makers offer it. An own connector brings these machines to OPC UA without a commercial driver. See `docs/files-and-euromap.md`.

## What Changes

- Connector kind `euromap63`: sessions, jobs, cyclic reports, the machine's parameter list as browse, optional writes.
- Bridge `euromap63-to-opcua`: parameters as variables.
- Optional: the machine as an instance of the EUROMAP 77 model (`IMM_MES_InterfaceType`) with an event per cycle, as far as the old interface has the data.

Before the start: the specification (version 1.05) at hand, and a machine or its real files. Without them only an own reading of the format would be tested.

Not part of it: production datasets (`UPLOAD`/`DOWNLOAD`), which need OPC UA file transfer; starting and stopping jobs.

## Impact

- Affected specs: euromap63-connector (new)
- Affected code: new modules `gw_e63*.c`, `gw_kind_euromap63.c`, `gw_bridge_euromap63_in.c`, schemas, docs. It shares no code with the `file` connector.
