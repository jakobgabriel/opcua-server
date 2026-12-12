# Proposal

## Why

A gateway sits between networks it does not control: brokers, PLCs, OPC UA servers and HTTP
clients can send anything and can disappear at any time. A crash stops every connection of the
plant at once, and a value that silently freezes while showing `good` quality is worse than no
value. Until now nothing tested the server against hostile or broken input, and the tests ran
without sanitizers. Running them showed crashes:

- a use after free in the HTTP layer under load (a closed connection still queued for a wake-up);
- undefined behaviour on every empty OPC UA string or empty MQTT/WebSocket payload
  (`strndup(NULL, 0)`), which aborted the opcua-to-mqtt and opcua-to-sparkplug bridges under
  UBSan;
- NaN doubles cast to `int` in cJSON, timestamp arithmetic overflowing on out-of-range epochs, a
  NULL dereference when config layering `$replace`d an identified array element, and a leak per
  WebSocket `unsubscribe` with a partly invalid list.

Tags fed by routes also kept `good` quality with their last value when the source connector lost
its connection or a poll failed.

## What Changes

- Fix every crash, undefined behaviour and leak above; regression tests in `test_gw_core`.
- libFuzzer targets for every parser of outside input (`server/tests/fuzz`, `OPCUA_SERVER_FUZZ`).
- `ci/sanitize.sh` (unit and e2e tests against an ASan + UBSan build), `ci/fuzz.sh`, and
  `ci/chaos.sh` (malformed HTTP/WebSocket/MQTT/Sparkplug/Modbus input, slow connections, broker
  restarts, an unreachable OPC UA endpoint); `robustness.yml` runs them on pull requests and,
  longer, weekly.
- Routes: `source_loss` (`uncertain` default, `bad`, `keep`). When the source connector is
  `reconnecting`, `failed` or `stopped`, or a poll fails, target tags keep the last value and
  source timestamp with quality `uncertain`/`UncertainLastUsableValue` or `bad`/
  `BadCommunicationError`; the next value restores `good`, also inside the deadband.

## Impact

- New: `server/tests/fuzz`, `ci/sanitize.sh`, `ci/fuzz.sh`, `ci/chaos.sh`, `ci/chaos/`,
  `ci/lsan.supp`, `.github/workflows/robustness.yml`.
- Changed behaviour: route target tags are no longer `good` while their source is lost. Clients
  that need the old behaviour set `source_loss: "keep"`.
- The vendored cJSON carries a two-line local patch for NaN.
