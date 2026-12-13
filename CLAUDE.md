# Working on opcua-server

## Docs are part of every change

The documentation must always describe the code as it is. A change is not done until:

- the docs pages it affects under `docs/` are updated: the protocol page (`siemens-s7.md`,
  `beckhoff-ads.md`, …), `connectors.md`, `bridges.md`, `rest-api.md`, `features.md`,
  `config-reference.md`, `development.md` as relevant. New pages go into `website/sidebars.js`;
- config changes are in the JSON Schemas (`config/schema/`, `server/schema/connectors/`) and API
  changes in `server/schema/openapi.json`;
- user-visible changes are listed under *Unreleased* in `CHANGELOG.md`;
- the OpenSpec change's tasks and spec deltas match what was built (`openspec validate <change>`);
- `cd website && npm run build` passes (it fails on broken links).

## Design rules

- Connector kinds and bridges are self-contained modules and do not share code with each other.
  Generic hooks in the runtime (`gw_conn.h`, `gw_bridges.c`) are fine; one protocol's codec may
  be used by that protocol's kind and bridge.
- Browse must stay fast with 100,000 tags: paged, filtered, answered from memory where possible.
- Everything that reads outside input is fuzzed, and runs under ASan/UBSan and in the chaos run
  (`ci/sanitize.sh`, `ci/fuzz.sh`, `ci/chaos.sh`). Lengths from the network are never trusted,
  in our code or at a library boundary.
