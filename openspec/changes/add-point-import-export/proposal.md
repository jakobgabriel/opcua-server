# Proposal

Priority: P2 (from the comparison with Kepware, Softing, Ignition and HighByte).

## Why

Integrators build tag lists in spreadsheets: Kepware projects are edited as CSV far more than in the GUI. The gateway takes points and routes only as JSON. Engineering a 5,000-point PLC by hand-written JSON is slow and error-prone. See `openspec/research/2026-12-connectivity-servers.md`.

## What Changes

- `GET /bridges/{id}/points.csv` and `PUT /bridges/{id}/points.csv` (and `.xlsx` read-only export), with one row per point and columns for every point property; the same for routes (`/routes.csv`).
- Imports are validated row by row against the schema and the connector (address check); errors name the row and column, and nothing is applied unless every row is valid (or `?partial=true`).
- `PUT` replaces, `PATCH` merges by point name. Round trip: export, edit, import gives the same config.
- Studio gets download and upload buttons.

## Impact

`gw_api_bridges.c`, `gw_api_routes.c`, a small CSV reader/writer in `gw_util`, OpenAPI, Studio, docs `rest-api.md`, `bridges.md`.
