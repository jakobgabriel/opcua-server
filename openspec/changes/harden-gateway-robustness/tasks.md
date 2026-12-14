# Tasks

## 1. Crashes
- [x] 1.1 ASan + UBSan build of server and tests; run unit and e2e suites
- [x] 1.2 `gw_bytes_str` for every length-delimited byte string (UA_String, MQTT, WebSocket)
- [x] 1.3 HTTP: unlink a freed connection from the pending wake-up list
- [x] 1.4 cJSON NaN, timestamp clamp, `$replace` in identified arrays, WebSocket unsubscribe leak
- [x] 1.5 `test_fuzz_regressions`

## 2. Fuzzing and chaos
- [x] 2.1 Six libFuzzer targets with seed corpora; `OPCUA_SERVER_FUZZ`
- [x] 2.2 `ci/sanitize.sh`, `ci/fuzz.sh`, `ci/chaos.sh` with HTTP/WebSocket, MQTT/Sparkplug and Modbus chaos tools
- [x] 2.3 `robustness.yml` (pull requests, weekly long run)

## 3. Quality on source loss
- [x] 3.1 Routes listen to connector state; poll failures; `source_loss` validated
- [x] 3.2 e2e: Modbus server gone (uncertain, bad, keep), MQTT broker restart incl. deadband (`test_source_loss`)

## 4. Docs
- [x] 4.1 `docs/development.md` robustness testing, `docs/rest-api.md` `source_loss`, CHANGELOG

## 5. PLC faults
- [x] 5.1 `ci/plc_faults.py`: every PLC kind behind a fault proxy (cable, reset, off, slow, restart, mode, fault);
  detection, isolation, write outcome, recovery and API latency checked; full run passed with no connector fix needed
- [x] 5.2 `docs/development.md` (PLC faults), CHANGELOG
