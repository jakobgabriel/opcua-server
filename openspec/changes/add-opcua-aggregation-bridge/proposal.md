# Proposal

Priority: P3 (from the comparison with Kepware, Softing, Ignition and HighByte).

## Why

Softing's edgeAggregator exists because sites have many OPC UA servers (machines, PLCs with built-in servers, other gateways) and IT wants one endpoint. The gateway already has the `opcua` connector, browse, subscriptions and method forwarding, but no bridge that mirrors a remote server's tree into its own namespace. See `openspec/research/2026-12-connectivity-servers.md`.

## What Changes

- Bridge `opcua-to-opcua`: mirrors selected subtrees of a remote server (by browse path, not NodeId) under `Hub/<target root>`, with data types, units, access levels, and write-back and method forwarding where the source allows.
- Subscriptions on the remote side follow the local ones (sampling interval floor), so the aggregator does not pull everything.
- Namespaces: remote NodeIds are not reused; local NodeIds are derived from the browse path, so they survive a remote server restart that renumbers namespaces.
- Per-endpoint access remains the server's: the aggregated tree can be limited to roles.

## Impact

A new self-contained bridge module; docs `bridges.md`.
