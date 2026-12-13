# Proposal

## Why

The `ads` connector and the `ads-to-opcua` bridge shipped with structures and arrays as single
`json` variables. The S7 bridges have `expand`, which makes a struct, UDT or array a folder of
typed OPC UA variables, and TwinCAT programs are built from structures (function block
instances, `ST_*` types, arrays of them) far more than S7 programs. OPC UA clients, historians
and the MQTT side then see `Motor/speed` as a Float instead of a JSON string they must parse.

The S7 connectors also got a chaos run against misbehaving PLCs, which found real faults. ADS
reads lengths from the network in more places than S7 (AMS/TCP and AMS headers, read results,
notification stamps and samples, symbol and datatype tables) and had only a fuzzer.

## What Changes

- `expand: true` on `ads-to-opcua` points: the bridge browses the connector for the point's
  members (from the symbol and datatype tables already in memory), creates one typed variable
  per leaf, each its own device notification, and browses again after every reconnect, so
  online changes and downloads are followed. Writable per member. Refused with `scale`/`offset`
  or a raw `ig=` address. At most 10,000 members per bridge.
- A chaos peer for ADS (`ci/chaos/ads_chaos.py`): a proxy in front of the ADS emulator that
  corrupts answers, each connection with its own corruption rate, and a PLC that answers with
  random frames; the emulator goes through online changes, STOP/RUN and restarts during the run.
- Fixes what the chaos run found: a connection that broke while a connector was still starting
  was reported and dropped, leaving the connector `running` on a dead connection. The runtime
  now remembers such a loss and reconnects when the start completes.

## Impact

- `server/src/gw/gw_bridge_ads_in.c` (self-contained, no code shared with other bridges),
  `server/src/gw/gw_conns.c` (generic runtime), schemas and OpenAPI.
- `ci/chaos.sh`, `ci/chaos/chaos.json`, `ci/chaos/ads_chaos.py`; the emulator gains
  `--break-at-start` for a regression test.
- Docs: `beckhoff-ads.md`, `bridges.md`, `development.md`, CHANGELOG.
