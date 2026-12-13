# Proposal

Priority: P3 (from the comparison with Kepware, Softing, Ignition and HighByte).

## Why

Every connector kind is compiled into the one binary. A site that uses only S7 and MQTT still ships Modbus, ADS, Sparkplug and more, with their attack surface. Softing ships one container per protocol family, which keeps images small but multiplies deployments. Build-time selection gives the small footprint with one binary. See `openspec/research/2026-12-connectivity-servers.md`.

## What Changes

- CMake options `GW_KIND_<NAME>` (default ON) and `GW_BRIDGE_<NAME>`; a disabled kind or bridge is not compiled, not listed in `/connector-kinds`, and a config that uses it fails validation with a clear message.
- The image build takes the list as a build argument; CI builds the full set and a minimal set.
- Modules stay self-contained (they already share no code), so this is a build change.

## Impact

`server/CMakeLists.txt`, `gw_kinds.c`, bridge registry, Dockerfile, CI, docs `development.md`, `deployment`.
