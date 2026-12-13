# Proposal

Priority: P3 (from the comparison with Kepware, Softing, Ignition and HighByte).

## Why

Some sites require a redundant OPC UA server. Commercial servers offer it (Kepware through add-ons). It doubles the connections and load on every PLC, so it is only worth building when a site asks for it; this change records the design so the decision is quick. See `openspec/research/2026-12-connectivity-servers.md`.

## What Changes

- Non-transparent redundancy (OPC UA Part 4, warm or hot): two instances advertise each other in `ServerRedundancy` (`ServerUriArray`) and report `ServiceLevel`; clients fail over.
- Only one instance writes to devices at a time (lease through a shared lock: Kubernetes Lease or a file lock); both may read, configurable.
- Health and docs make the doubled PLC connections explicit (see `add-plc-connection-budget`).

## Impact

Server configuration, `ServerRedundancy` nodes, a leader lease in the gateway, Helm (two replicas, a Lease), docs.
