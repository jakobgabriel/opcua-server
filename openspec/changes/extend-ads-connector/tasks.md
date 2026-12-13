## 1. expand on ads-to-opcua points
- [x] 1.1 Browse the members of expanded points after each connect, one typed point per leaf
- [x] 1.2 Validation: no `scale`/`offset`, no raw `ig=` address; at most 10,000 members
- [x] 1.3 Members that change type are subscribed again (`update_item`); gone members are deleted
- [x] 1.4 Schema and OpenAPI; e2e: struct, 2-D array, array of structs, a write, an online change

## 2. Chaos run against misbehaving ADS peers
- [x] 2.1 `ci/chaos/ads_chaos.py`: corrupting proxy (per-connection rate) and a random-frame PLC
- [x] 2.2 `ci/chaos.sh` and `chaos.json`: two `ads` connectors, routes, bridges with `expand`;
      online changes, STOP/RUN and restarts of the emulator during the run
- [x] 2.3 Fix: a loss reported while a connector is still starting makes it reconnect
      (`gw_conns.c`); e2e regression with the emulator's `--break-at-start`

- [x] 2.4 Fix: datatype tables with zero-size, overflowing or fanned-out arrays and structures
      no longer exhaust memory when decoding (found by `fuzz_ads`); unit regression
- [x] 2.5 `ci/chaos.sh` reports the server log and sanitizer output when the server does not start

## 3. Docs
- [x] 3.1 `beckhoff-ads.md` (expand, robustness), `bridges.md`, `development.md`, CHANGELOG
