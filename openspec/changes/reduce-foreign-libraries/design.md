# Design

## Principles

- **The protocol lives in the module that speaks it.** The Modbus client is part of the `modbus`
  kind's sources (`gw_modbus.c` already holds its address parser); the Sparkplug wire codec is part
  of the Sparkplug codec; the MQTT client stays the one shared MQTT module (`gw_mqtt.c`) that the
  MQTT-based kinds and the edge link already share, as today. No module reaches into another
  protocol's code.
- **Same API to the rest of the code.** Each replacement keeps the interface its callers use
  today (`gw_mqtt_*`, `gw_sp_*`, the kind vtables), so the swap is local and the existing e2e
  tests prove behaviour did not change.
- **Lengths from the network are never trusted.** Every reader works on a bounded buffer with
  explicit remaining-length checks, has a libFuzzer target and a seed corpus, and runs under
  ASan/UBSan and in the chaos run.
- **Independent peers in tests.** End-to-end tests talk to real other implementations (Mosquitto
  broker, libmodbus or Python peers, snap7 server), never only to our own code.

## S7comm

The `s7` kind speaks S7comm over ISO-on-TCP itself, like `s7plus` already does for S7CommPlus:
TPKT (RFC 1006) and COTP connection request with the rack/slot TSAP, then setup communication
(PDU size, parallel jobs). Reads and writes use read/write var with any-pointer items; a request
is split so request and reply fit the negotiated PDU, as snap7's multi-read did. Every reply is
checked against what was asked: item count, return code, transport size and length, and the
bytes received. CPU state comes from SZL 0x0424. Connection types (PG, OP, basic) map to the
remote TSAP as before.

## Sparkplug B

The Tahu `Payload` uses a small subset of protobuf: varints, fixed32/fixed64, length-delimited
strings, bytes and nested messages. The codec is written from the Sparkplug specification's field
numbers, decodes into structs owned by the Sparkplug code and refuses lengths beyond the buffer,
nesting deeper than a limit and unknown wire types; unknown fields are skipped as protobuf requires.

## Modbus

Requests and replies are built and parsed by our code: function codes 1-6, 15, 16, exception
replies. TCP uses MBAP with transaction ids (late replies are dropped by id). RTU uses CRC-16,
the 3.5-character silent interval, termios and the Linux RS-485 ioctl. Timeouts as today.

## MQTT

One client module (`gw_mqtt.c`, already shared by the MQTT-based kinds and the edge link): a
network thread per connection, CONNECT with will and v5 properties, keepalive, QoS 0-2 with
in-flight tracking, SUBSCRIBE/UNSUBSCRIBE, TLS through OpenSSL. Property access replaces the
`mosquitto_property` calls of the `mqtt` kind with a small own property list.
