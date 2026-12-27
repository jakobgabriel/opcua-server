# Omron FINS

The gateway talks to Omron controllers over FINS (Factory Interface Network Service), the
protocol of Omron's engineering tools and HMIs. The `fins` connector kind and the
`fins-to-opcua` bridge do this. The gateway has its own implementation of FINS in C. It needs
no Omron software or library, so it runs on Linux, in a container or in Kubernetes.

| | |
|---|---|
| Protocol | FINS/TCP or FINS/UDP, port 9600 |
| Controllers | CS1, CJ1, CJ2, CP1 (with an Ethernet port or unit), NJ/NX/NY with FINS enabled |
| Addressing | memory areas: `D100`, `D100:float32`, `CIO0.05`, `W10.3`, `H5`, `A960`, `E0_100`, `T0`, `C2`, `TF0` |
| Values | polled; neighbouring words are read with one request |
| Types | bool, 16/32/64-bit integers, REAL and LREAL, BCD, strings |

**When to use it.** NJ/NX controllers have an OPC UA server, which you can use with the
`opcua` kind. Older CPUs (CS, CJ, CP) have none, and on NJ/NX the OPC UA server has to be set
up first. FINS needs nothing on the controller except an Ethernet port. On NJ/NX, FINS reaches
the variables that are mapped to a memory area (`AT %D100` or a memory-used-for-CJ-mode
variable); it does not address variables by name.

## The `fins` connector

```json
{"id": "press1", "kind": "fins", "config": {"host": "192.168.250.1"}}
```

| Key | Default | Meaning |
|---|---|---|
| `host` | — | The controller or its Ethernet unit. |
| `port` | 9600 | The FINS port. |
| `transport` | `tcp` | `tcp` or `udp`. Use TCP where you can: see below. |
| `dest_network` | 0 | FINS network of the PLC; 0 is the local network. |
| `dest_node` | tcp: as reported, udp: last octet of `host` | FINS node of the PLC. |
| `dest_unit` | 0 | Unit address; 0 is the CPU. |
| `src_network` | 0 | FINS network of the gateway. |
| `src_node` | tcp: 0, udp: last octet of the gateway's IP | FINS node of the gateway. With TCP, 0 asks the PLC to assign one. |
| `src_unit` | 0 | Unit address of the gateway. |
| `byte_order` | `cdab` | Word order of 32- and 64-bit values (see *Types*). |
| `timeout_ms` | 1000 | Connect and reply timeout. |
| `reconnect_after_timeouts` | 3 | Reconnect after this many timeouts in a row; 0 never. |
| `status_interval_ms` | 5000 | How often the CPU's operating mode is read; 0 never. |
| `poll_interval_ms` | 1000 | Poll interval of routes and bridges from this connector that set none. |
| `quarantine_s` | 60 | How long an address the device refuses is left out of the polls; doubles up to an hour. 0: never. See [Addresses a device refuses](connectors.md#addresses-a-device-refuses). |
| `max_words` | 500 | Words per Memory Area Read, at most 999. |
| `max_gap` | 0 | Unused words a read may span to join two addresses. |
| `max_queue` | 0 | Writes held while reconnecting; with 0 they fail with 503. |

### TCP or UDP

**FINS/TCP** opens a connection and starts with a node address handshake. The gateway asks for
a node (`src_node`, 0 for any) and the PLC answers with the node it gave the gateway and its
own node. Nothing else needs to match. A PLC accepts a limited number of FINS/TCP connections,
usually 16. When all are in use the connector reports "all FINS/TCP connections of the PLC are
in use" and retries with backoff.

**FINS/UDP** sends each request as a datagram. Many Ethernet units send the reply to an IP
address they derive from the source node: the network part of their own address and the node
as the last octet. Then `src_node` must be the last octet of the gateway's IP address, and
replies cannot reach a gateway behind NAT, for example in a container with a bridged network.
The connector's default `src_node` is the last octet of its own address. If the PLC does not
answer, the connector says so and names `src_node` and `dest_node`. Use UDP only for CPUs
without FINS/TCP, such as some CP1 models.

### Addresses

`<area><word>[.<bit>][:<type>[:<order>]]`

| Area | Address | Read code | Note |
|---|---|---|---|
| CIO | `CIO0`, `CIO0.05` | 0xB0 | bits with 0x30 |
| Work | `W10`, `W10.3` (`WR`) | 0xB1 | bits with 0x31 |
| Holding | `H5` (`HR`) | 0xB2 | bits with 0x32 |
| Auxiliary | `A960` (`AR`) | 0xB3 | bits with 0x33 |
| DM | `D100` (`DM`) | 0x82 | bits with 0x02 |
| EM | `E0_100`: bank 0 (hex, up to `E18_`), word 100 | 0xA0–0xAF, 0x60–0x68 | bits with 0x20–0x2F, 0xE0–0xE8 |
| Timer PV | `T0` … `T4095` | 0x89 | read-only |
| Counter PV | `C0` … `C4095` | 0x89 (+0x8000) | read-only |
| Completion flag | `TF0`, `CF0` | 0x09 | read-only, bool |

A bit is 0 to 15 (`CIO0.05` and `CIO0.5` are the same). The default type of a word is `uint16`,
of a bit and a flag `bool`.

Types: `bool`, `int16`, `uint16`, `int32`, `uint32`, `int64`, `uint64`, `float32` (REAL),
`float64` (LREAL), `bcd16`, `bcd32` (4 and 8 BCD digits), `string<n>` (n bytes, high byte of
each word first). A value that is not valid BCD is `bad`. A timer or counter present value is
one word, `uint16`, `int16` or `bcd16`. CPUs in BCD mode keep it in BCD.

**Word order.** Omron stores 32- and 64-bit values with the low word first. That is the default,
`cdab`. `abcd` takes the high word first, and `badc` and `dcba` also swap the bytes of each
word. The order is set for the connector with `byte_order` or for one address as its third
part: `D100:int32:abcd`.

```bash
curl -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
  http://localhost:8080/connectors/press1/read \
  -d '{"addresses": ["D100:float32", "CIO0.05", "T0:bcd16", "E0_100", "D300:string20"]}'
```

### How it works

- **Batched reads.** A read of several addresses is grouped by memory area and sorted. Addresses
  up to `max_gap` words apart are read with one Memory Area Read (01 01) of at most `max_words`
  words. When the PLC refuses a request for several addresses, they are read one by one, so only
  the address the PLC refuses is `bad`, with its end code, e.g. "address range error (end code
  1103)".
- **Writes** use Memory Area Write (01 02). A bit is written with the area's bit code. The other
  bits of the word stay as they are, and nothing is read first. Timers, counters and completion
  flags cannot be written.
- **CPU model and mode.** At connect the connector reads the CPU model (Controller Data Read,
  05 01) and logs it, e.g. "CPU CJ2M-CPU31 version 02.00". Every `status_interval_ms` it reads
  the operating mode (Controller Status Read, 06 01). In PROGRAM mode the connector is
  `degraded` and values are `uncertain` ("the PLC is in PROGRAM mode"). In MONITOR and RUN it is
  `running`. A CPU that does not answer 06 01 is taken as running. The same answer carries the
  CPU's fatal error flags (memory error, I/O bus error, cycle time over, …): while one is set
  the connector is `degraded` and values are `uncertain` ("the PLC reports a fatal error"), and
  the flags are logged once, e.g. "the PLC reports a fatal error (flags 0040)".
- **Timeouts.** Each request waits up to `timeout_ms`. Requests and responses are matched by the
  service id (SID), and a late response to a request that timed out is dropped. While requests
  time out the connector is `degraded`. After `reconnect_after_timeouts` timeouts in a row it
  reconnects.
- **Closed connections.** Ethernet units close FINS/TCP connections that were idle for a while,
  and a PLC may close them when it restarts its Ethernet unit. When a request finds the
  connection closed (reset, end of stream, or a FINS/TCP error frame), the connector opens it
  again, repeats the node handshake and sends the request once more, without going through
  the connector's reconnect back-off: values stay `good`. The log says "the FINS/TCP connection
  broke (…); reconnected". This happens at most once every 5 seconds; a connection that breaks
  more often is lost and the connector reconnects with its `reconnect` back-off.
- **UDP.** Before a request, datagrams that arrived late for an earlier request are dropped.
  A response is taken only if it carries the request's service id and comes from the
  destination node (`dest_node`), so a FINS answer from another node on the same port is
  ignored.
- FINS has no subscriptions. Routes from a `fins` source poll it at their `poll_interval_ms`.

## The `fins-to-opcua` bridge

This bridge declares a list of FINS addresses and turns each one into an OPC UA variable. It is
a module of its own, like every connector and bridge. Every `poll_interval_ms` it reads all
points with one connector read, which the connector batches. Points can have an optional linear
`scale`/`offset`, and points with `writable: true` are written back to the PLC.

<!-- example: fins-to-opcua -->
```json
{
  "id": "press1-points",
  "type": "fins-to-opcua",
  "source": {
    "connector": "press1",
    "poll_interval_ms": 500,
    "points": [
      {"name": "Zone1/Temp", "address": "D100:float32", "unit": "°C"},
      {"name": "Zone1/Setpoint", "address": "D102:int16", "scale": 0.1, "unit": "°C", "writable": true},
      {"name": "Running", "address": "CIO0.05"},
      {"name": "Door", "address": "W10.3", "writable": true},
      {"name": "Cycles", "address": "D200:uint32"},
      {"name": "Recipe", "address": "D300:string20", "writable": true},
      {"name": "Dwell", "address": "T5:bcd16", "scale": 0.1, "unit": "s"}
    ]
  },
  "target": {"root": "FINS"},
  "options": {"deadband": {"absolute": 0.1}}
}
```

Points can have rates of their own: see [Poll rates](bridges.md#poll-rates).

- **Datatype** defaults to the address's type (`D100:float32` → `float`, `bcd16` → `uint16`, a
  bit → `bool`), and to `double` for scaled points.
- **Writes.** A write to a scaled point is transformed back and rounded for integer types. After
  a write the bridge reads its points again, so the new value shows at once. Timers, counters
  and completion flags cannot be writable.
- **Quality** follows the connector: `Uncertain` in PROGRAM mode, `UncertainLastUsableValue`
  while reconnecting, `Bad` for an address the PLC refuses.

An [edge](edge-fleet.md) can run next to an Omron PLC: give its connector kind `fins`, and its
points are published with this bridge.

## Robustness

The connector checks every length it reads from the network:

- a FINS/TCP frame longer than 2048 bytes or shorter than its header ends the connection;
- a response must carry the command it answers and exactly the number of words or bytes
  requested, or the values are `bad`.

The codec is fuzzed (`ci/fuzz.sh fins`). The chaos run (`ci/chaos.sh`) puts misbehaving PLCs in
front of the TCP and UDP connectors and the bridge, under the sanitizers:

- a proxy in front of the FINS emulator that corrupts the PLC's answers: lengths that lie, other
  FINS/TCP commands and error codes, foreign service ids, end codes, data of the wrong length,
  truncated, split and duplicated frames, stalls and resets. At the same time the PLC switches
  to PROGRAM mode, reports fatal errors, hangs, refuses reads, closes its connections and
  restarts;
- a PLC that answers garbage over TCP and UDP.

## Testing without a controller

`server/connectors/fins/tests/fins_emulator.py` emulates a CJ2 CPU with the Python standard library
only:

- FINS/TCP, with the node address handshake and a limit on connections, and FINS/UDP on the
  same port;
- Memory Area Read and Write (words and bits) for CIO, W, H, A, DM, EM banks 0 to 2, timers,
  counters and completion flags;
- Controller Data Read and Controller Status Read, PROGRAM/RUN and fatal error flags;
- closing every FINS/TCP connection on request, as an Ethernet unit closes idle connections.

Its framing and area codes were checked against the source code of two independent FINS
clients, libfins (C) and the Python `fins` package.

The end-to-end scenario `test_fins` in `server/tests/test_e2e.c` covers:

- TCP and UDP, routes in both directions and the bridge with OPC UA writes;
- batching, the one-by-one fallback, bits, BCD, strings, timers and flags;
- PROGRAM mode, a CPU fatal error, a connection the PLC closes (reconnected without a gap), a
  PLC that hangs, and a PLC with all connections in use.

`test_edge_fleet` runs an edge for an Omron PLC.

To try the connector by hand:

```bash
python3 server/connectors/fins/tests/fins_emulator.py 9600 /tmp/fins
# switch the CPU to PROGRAM mode and back
echo 0 > /tmp/fins/mode; rm /tmp/fins/mode
```
