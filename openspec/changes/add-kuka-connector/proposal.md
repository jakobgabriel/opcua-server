# KUKA connector

## Why

KUKA robots with KR C4 or KR C5 that lack the OPC UA option cannot be read today without code in the robot program. The program KUKAVARPROXY gives access to KRL variables with a small protocol. See `docs/robots.md`.

## What Changes

- Connector kind `kuka`: polls KRL variables over the KUKAVARPROXY protocol (TCP 7000), an own C module.
- Bridge `kuka-to-opcua`: declared points, structures read once and split into members.

Not part of it: KUKA's own OPC UA server (use the `opcua` connector), EthernetKRL, RSI, motion, starting programs, safety signals, and shipping KUKAVARPROXY itself.

## Impact

- Affected specs: kuka-connector (new)
- Affected code: new module `server/connectors/kuka/`, schemas, docs. No new library.
