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

The Sparkplug `Payload` uses a small subset of protobuf: varints, fixed32/fixed64,
length-delimited strings, bytes and nested messages. The codec is written from the field numbers
of the Sparkplug B 3.0 specification, in four modules behind the unchanged `gw_sp_codec.h`:

| Module | Concern |
|---|---|
| `gw_sp_pb.c` | protobuf wire format: field reader on a bounded buffer, growing writer |
| `gw_sp_msg.c` | Payload, Metric, PropertySet/Value/List, DataSet/Row/Value, Template as structs; decode and encode |
| `gw_sp_value.c` | metric values and properties to and from tag values (cJSON) |
| `gw_sp_array.c` | the array datatypes carried in `bytes_value` |

Wire rules, chosen to match Google's protobuf (the implementation Tahu and Ignition use):

- Every length is checked against the bytes left; a truncated field fails the payload.
- A key is a 32-bit varint of at most 5 bytes; field number 0 and the group wire types (3, 4)
  fail the payload. Other varints may be 10 bytes, and bits past 64 are dropped.
- Unknown fields are skipped, and so are known fields sent with the wrong wire type (protobuf-c
  read a bool from any wire type, and failed the payload for other types).
- Nesting deeper than 32 messages fails the payload (templates and property sets nest).
- Repeated fields are counted before they are filled, so memory is bounded by the payload size.
  A decode or an encode allocates from one arena that is freed at once.
- A singular message field sent twice: the last one counts (protobuf would merge the two).

Encoding writes fields in field-number order, as protobuf-c did; the bytes are identical for
every value the old codec could encode. Integers that do not fit 64 bits are refused with a
reason (the old code cast them, which is undefined behaviour in C).

Checked by a differential libFuzzer run of the new codec against the protobuf-c codec (built
from the Tahu `.proto`, outside the repository): 19 million inputs in the final run, with
identical decode results for every payload that is well typed for the schema, byte-identical
encodings, and only the differences above for the rest.

Speed, an NDATA of 200 metrics (7 KB), same machine and compiler flags: encode 8-14 µs against
30-37 µs with protobuf-c, decode 21-27 µs against 47-53 µs. The arena replaces one allocation
per message and string.

## Modbus

Requests and replies are built and parsed by our code: function codes 1-6, 15, 16, exception
replies. TCP uses MBAP with transaction ids (late replies are dropped by id). RTU uses CRC-16,
the 3.5-character silent interval, termios and the Linux RS-485 ioctl. Timeouts as today.

## MQTT

One client behind the unchanged `gw_mqtt.h` (shared by the `mqtt` and `sparkplug` kinds, the
`opcua-to-mqtt` bridge and the edge link), split by concern:

| Module | Concern |
|---|---|
| `gw_mqtt_pkt.c` | packet codec: CONNECT/CONNACK, PUBLISH, PUBACK/PUBREC/PUBREL/PUBCOMP, SUBSCRIBE/SUBACK, UNSUBSCRIBE/UNSUBACK, PINGREQ/PINGRESP, DISCONNECT; remaining length, v5 properties |
| `gw_mqtt_props.c` | own property list (`gw_mqtt_props`) replacing `mosquitto_property`: add/read string, string pair, binary, integers |
| `gw_mqtt_io.c` | non-blocking TCP connect with a deadline, TLS through OpenSSL (TLS 1.2+, CA file or the system's certificates, client certificate and key, host name or IP verification, SNI, verification off with `insecure_skip_verify`); a socket BIO that writes with `MSG_NOSIGNAL` |
| `gw_mqtt.c` | connect (CONNECT/CONNACK on the caller's thread within `connect_timeout_s`), the network thread (framing, inbound QoS 1/2, keepalive), close |
| `gw_mqtt_out.c` | publish and subscribe: packet identifiers, QoS 1/2 in flight within the broker's Receive Maximum (20 for 3.1.1), messages beyond it queued, `gw_mqtt_publish_wait` on the acknowledgement |
| `gw_mqtt_topic.c` | topic checks and matching, broker settings, the `json`/`raw` payload formats (moved from `gw_mqtt.c`) |

What the server used of libmosquitto, and so what the client does: MQTT 3.1.1 and 5, will,
username/password, TLS options and "insecure", publish with v5 properties and the
acknowledgement, subscribe/unsubscribe, message properties (user properties, content type,
correlation data, response topic), disconnect and CONNACK reason strings. libmosquitto's own
reconnect was switched off (the runtime reconnects with the connector's backoff and resubscribes)
and no bind address was set, so the client has neither: on a lost connection it reports
`on_lost` once and the runtime opens a new one.

One network thread per session owns the socket; other threads append packets to an output
buffer under the session's mutex and wake it through a pipe (one wake-up until the thread has
run). It reads once per wake-up and, while messages stream in, pauses 20 µs after a large read
with nothing to send: the broker's writes then fill large segments instead of one per few
messages. Against Mosquitto on the same host (100-byte messages, separate publisher and
subscriber processes) that gives, compared with libmosquitto: QoS 0 publish 0.6–1.05 M/s
(libmosquitto 0.42–0.55 M/s), QoS 0 receive 0.34–0.41 M/s (0.18–0.37 M/s), QoS 1 pipelined
59–78 k/s (26–37 k/s), and a QoS 1 `publish_wait` round trip of 79–84 µs (85–94 µs; with MQTT 5
libmosquitto's path failed it whenever the broker answered "no matching subscribers").

Packets from the broker are refused when they are larger than 64 MiB (announced as Maximum
Packet Size), have a remaining length over 4 bytes, reserved flags, QoS 3, a topic with
wildcards, NUL or invalid UTF-8, a topic alias (not enabled), or are packets a broker may not
send; a property list must use known identifiers with the right types. Publishing fails at once
above the broker's Maximum QoS, Maximum Packet Size, without Retain Available, or with more than
128 MiB waiting to be sent.

Every packet read from the broker is checked against the remaining length and the maximum
packet size; the packet codec has a fuzz target (`fuzz_mqtt`), unit tests drive the session
against a scripted broker (flow control, QoS 2, keepalive, malformed lengths, refused CONNACK),
and the chaos run corrupts what Mosquitto sends (`ci/chaos/mqtt_broker_chaos.py`). End-to-end
tests keep the Mosquitto broker and libmosquitto's client as independent peers, plain and TLS.

## HTTP client (phase 4)

The `rest` kind and the Kubernetes API (`gw_kube.c`) make one blocking request at a time with
libcurl: method, URL, headers, body, basic or other auth, timeouts, a CA file, a client
certificate and key, peer/host verification switchable, `http` and `https` only. An own
HTTP/1.1 client over the TLS code above covers that (Content-Length and chunked bodies, no
redirects, no proxies). On Debian libcurl alone pulls in about 30 shared libraries (GnuTLS,
nettle, GMP, libssh, librtmp, Kerberos, LDAP, libidn2, ...), several under the LGPL.

## HTTP/WebSocket server (phase 4)

libwebsockets runs the REST/WebSocket API (`gw_http.c`) and the `websocket` kind's client
(`gw_kind_ws.c`). It is MIT-licensed; replacing it is the largest item (HTTP/1.1 server with
keep-alive and bodies, WebSocket framing and upgrade on both sides, TLS, timers on the event
loop) and comes last, if at all.
