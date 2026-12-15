# Tasks

## 0. Repository
- [x] 0.1 Remove emulator outputs committed at the root and ignore them

## 1. S7comm (snap7, LGPL-3.0)
- [x] 1.1 Own S7comm client: ISO-on-TCP, setup communication, read/write var, SZL CPU state
- [x] 1.2 `s7` kind on the own client; snap7 loading, `OPCUA_SNAP7_LIB`, build script and patch removed from the server image
- [x] 1.3 Unit tests, fuzz target and corpus for replies; e2e against an independent S7 server; chaos
- [x] 1.4 S7 code split into modules of at most 500 lines with internal headers; `ci/module_size.py` enforces the limit in CI
- [x] 1.5 Parts of large writes pipelined like reads; benchmark against snap7
- [x] 1.6 Every snap7 client service in the own client (multi-item write, raw PDU, SZL list, protection, CP info, clock, start/stop, copy RAM to ROM, compress, block list/info, upload, download, delete, DB get/fill, clear password), with unit tests, fuzz modes and seeds
- [x] 1.7 The services as `s7` methods; those that change the PLC behind `allow_plc_control`; method names validated by the runtime (`GW_ADDR_METHOD`); e2e

## 2. Modbus (libmodbus, LGPL-2.1)
- [x] 2.1 Own Modbus TCP and RTU client in the `modbus` kind; libmodbus not linked by the server
- [x] 2.2 Unit tests, fuzz target for replies; e2e and chaos passing
- [x] 2.3 TCP requests in flight (`max_in_flight`), replies matched by transaction id; benchmark against libmodbus
- [x] 2.4 Every libmodbus master function in the own client: 17, 22, 23, raw requests, RTS switching, frame tracing; plus read device identification (43/14) and RTU reply lengths of every defined function
- [x] 2.5 `max_in_flight: "auto"` with the learned ceiling kept in the connector's store; register-bit addresses written with function 22; `modbus` methods; unit, fuzz and e2e tests

## 3. MQTT and Sparkplug (libmosquitto, Tahu proto, protobuf-c)
- [x] 3.1 Own Sparkplug B payload codec (`gw_sp_pb.c`, `gw_sp_msg.c`, `gw_sp_value.c`, `gw_sp_array.c`) behind `gw_sp_codec.h`; generated code, `.proto` and protobuf-c removed from the build, image, CI and `LICENSE-THIRD-PARTY`
- [x] 3.2 Sparkplug: differential fuzzing against the protobuf-c codec (identical decodes of well-typed payloads, byte-identical encodings); unit tests of the wire rules; `fuzz_sp_decode`, sanitizers and the Sparkplug e2e tests pass
- [x] 3.3 MQTT packet codec and own property list (`gw_mqtt_pkt.c`, `gw_mqtt_props.c`) with unit tests and a `fuzz_mqtt` target
- [x] 3.4 MQTT transport (`gw_mqtt_io.c`: TCP, TLS through OpenSSL) and session (`gw_mqtt.c`, `gw_mqtt_out.c`: keepalive, QoS 1/2 in flight within Receive Maximum, will, publish acknowledgements; reconnect and resubscribe stay with the runtime) behind `gw_mqtt.h`; libmosquitto removed from the server, image and `LICENSE-THIRD-PARTY` (kept as a test peer)
- [x] 3.5 MQTT: e2e against Mosquitto (plain, TLS, v3.1.1 and v5), chaos with the MQTT garbage peer, sanitizers

## 4. Permissive libraries (optional)
- [ ] 4.1 Own HTTP/1.1 client for the `rest` kind and the Kubernetes API (on the TLS code of 3.4); libcurl and its transitive libraries removed
- [ ] 4.2 Own HTTP/WebSocket server and WebSocket client; libwebsockets removed

## 5. Docs and checks
- [ ] 5.1 Protocol pages, development.md, CHANGELOG, LICENSE-THIRD-PARTY per phase; docs build (phases 1, 2 and 3 done)
