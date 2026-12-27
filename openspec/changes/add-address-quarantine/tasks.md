# Tasks

## 1. Implementation
- [x] 1.1 Runtime: `gw_quarantine.c` around a kind's read: backoff, what ends it; `s7` marks refused addresses and clears on STOP to RUN
- [x] 1.2 The same marks in `s7plus`, `ads`, `modbus`, `fins`, `melsec`, `cip`, `pccc`, `bacnet`; `modbus` does not read across registers the device lacks
- [x] 1.3 `quarantined` and `quarantined_addresses` in the connector status (health nodes: `add-gateway-health-nodes`)
- [x] 1.4 Unit tests, a check in every kind's e2e scenario, and e2e: one bad address among 1000 adds no requests after the first poll; docs
