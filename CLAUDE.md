# Working on opcua-server

## Docs are part of every change

The documentation must always describe the code as it is. A change is not done until:

- the docs pages it affects under `docs/` are updated: the protocol page (`siemens-s7.md`,
  `beckhoff-ads.md`, …), `connectors.md`, `bridges.md`, `rest-api.md`, `features.md`,
  `config-reference.md`, `development.md` as relevant. New pages go into `website/sidebars.js`;
- config changes are in the JSON Schemas (`server/connectors/<kind>/kind.json` and `bridge.json`, then
  `python3 ci/connector_schemas.py` and `ci/connector_docs.py`; `server/schema/connectors/` for the core's kinds;
  `config/schema/`) and API
  changes in `server/schema/openapi.json`;
- user-visible changes are listed under *Unreleased* in `CHANGELOG.md`;
- the OpenSpec change's tasks and spec deltas match what was built (`openspec validate <change>`);
- `cd website && npm run build` passes (it fails on broken links).

## Design rules

- Connector kinds and bridges are self-contained modules in `server/connectors/<kind>/` and do not
  share code with each other. A module sees `server/api` only, and the core never names a module
  (`docs/connector-modules.md`, checked by `ci/connector_modules.py`). Generic hooks in the runtime
  are fine; one protocol's codec may be used by that protocol's kind and bridge.
- Browse must stay fast with 100,000 tags: paged, filtered, answered from memory where possible.
- Everything that reads outside input is fuzzed, and runs under ASan/UBSan and in the chaos run
  (`ci/sanitize.sh`, `ci/fuzz.sh`, `ci/chaos.sh`). Lengths from the network are never trusted,
  in our code or at a library boundary.
