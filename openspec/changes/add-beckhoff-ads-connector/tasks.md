# Tasks

## 1. Codec
- [x] 1.1 AMS/TCP and AMS header, ADS commands, sum read/write/readwrite, notification stream
- [x] 1.2 Symbol and datatype table parsers, symbol paths, value decode/encode by TwinCAT type
- [x] 1.3 Unit tests and a fuzz target

## 2. Connector kind `ads`
- [x] 2.1 Connection with a reader thread, invoke ids, timeouts, reconnect; device info and state
- [x] 2.2 Symbol resolution and cache, batched reads, writes, structures and arrays as JSON
- [x] 2.3 Device notifications for subscriptions, with polling above `max_notifications`
- [x] 2.4 Browse (paged) and describe; symbol-version changes
- [x] 2.5 Route registration over UDP 48899

## 3. Bridge and tests
- [x] 3.1 `ads-to-opcua` as a self-contained module
- [x] 3.2 ADS emulator fixture; e2e for the kind, routes with notifications, the bridge, and MQTT
- [x] 3.3 Browse measured with 100,000 symbols (load 124 ms, a page 6 ms; docs/beckhoff-ads.md)

## 4. Docs and CI
- [x] 4.1 `docs/beckhoff-ads.md`, cross-links, CHANGELOG, schemas
- [x] 4.2 CI: fuzz target in the robustness workflow
