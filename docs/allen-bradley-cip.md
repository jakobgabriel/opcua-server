# Allen-Bradley / EtherNet/IP

The gateway talks to Rockwell Logix controllers over EtherNet/IP with CIP explicit messages, the
way Studio 5000, FactoryTalk and most HMIs read tags by name. The `cip` connector kind and the
`cip-to-opcua` bridge do this. The gateway has its own implementation of EtherNet/IP and CIP in
C. It needs no Rockwell software, RSLinx or library, so it runs on Linux, in a container or in
Kubernetes.

| | |
|---|---|
| Protocol | EtherNet/IP (encapsulation over TCP, port 44818), CIP unconnected explicit messages |
| Controllers | ControlLogix 1756-L6x/L7x/L8x, CompactLogix 5370/5380/5480, GuardLogix; Micro800 (path `""`); other controllers with CIP symbolic tag access, such as Omron NJ/NX |
| Addressing | tag names: `Speed`, `Motor1.Speed`, `Program:Main.Count`, `Grid[1,2]`, `Status.3`, `Speeds[0]{10}` |
| Values | polled; many tags in one Multiple Service Packet, large values in fragments |
| Types | BOOL, SINT, INT, DINT, LINT, USINT, UINT, UDINT, ULINT, REAL, LREAL, STRING, structures (UDTs) and arrays |

**When to use it.** Logix controllers have no OPC UA server of their own unless you add a
module or FactoryTalk Linx Gateway. EtherNet/IP needs nothing on the controller: every Logix
CPU and every 1756-EN2T/EN3T/EN4TR or built-in port answers it. For PLC-5, SLC 500 and
MicroLogix (PCCC, file addresses like `N7:0`) this kind is not the right one: it addresses
tags by name. SLC 500 and MicroLogix have the [`pccc` kind](allen-bradley-pccc.md).

## The `cip` connector

```json
{"id": "line1", "kind": "cip", "config": {"host": "192.168.1.10", "path": "1,0"}}
```

| Key | Default | Meaning |
|---|---|---|
| `host` | — | The controller's Ethernet port or the Ethernet module in its chassis. |
| `port` | 44818 | The EtherNet/IP port. |
| `path` | `"1,0"` | Route path from the Ethernet module to the CPU (see below). `""` sends to the device itself. |
| `timeout_ms` | 2000 | Connect and reply timeout. |
| `max_packet` | 500 | Largest request and reply in bytes (100–4000). |
| `reconnect_after_timeouts` | 3 | Reconnect after this many timeouts in a row; 0 never. |
| `status_interval_ms` | 5000 | How often the identity status (mode, faults) is read; 0 never. |
| `poll_interval_ms` | 1000 | Poll interval of routes and bridges from this connector that set none. |
| `quarantine_s` | 60 | How long an address the device refuses is left out of the polls; doubles up to an hour. 0: never. See [Addresses a device refuses](connectors.md#addresses-a-device-refuses). |
| `max_queue` | 0 | Writes held while reconnecting; with 0 they fail with 503. |

All settings with their types: [connector reference](connector-reference.md#cip).

### The route path

A request reaches the Ethernet module at `host` first. The path says how it gets from there to
the CPU, as pairs of *port, link*:

| Setup | `path` |
|---|---|
| CPU in slot 0 of the module's chassis (ControlLogix) | `1,0` |
| CPU in slot 3 | `1,3` |
| CompactLogix with a built-in port | `1,0` |
| Micro800, or a device that is its own target | `""` |
| Through a second Ethernet module (slot 2) to another chassis at 192.168.2.20, CPU in slot 0 | `1,2,2,192.168.2.20,1,0` |

Port 1 is the backplane, port 2 the Ethernet port of a module. A link is a slot number (0–255)
or an IPv4 address. A wrong path is reported when the connector starts, e.g. "reading the
controller's identity: link address not available (check the path)" when no module answers in
that slot, and the connector retries with its `reconnect` back-off. When `path` is `""` the requests go to the device itself, unwrapped,
which Micro800 controllers need.

### Addresses

```
<tag>[.<member>][[i[,j[,k]]]][.<bit>][{<count>}][:<type>]
```

| Address | Meaning |
|---|---|
| `Speed` | a controller-scoped tag |
| `Program:Main.Count` | the tag `Count` of the program `Main` |
| `Motor1.Speed`, `Motors[1].Drive.Amps` | a member of a structure, nested as deep as the UDT |
| `Speeds[3]`, `Grid[1,2]`, `Cube[0,1,2]` | an element of an array of one, two or three dimensions |
| `Speeds[0]{10}` | ten elements from `Speeds[0]`: the value is a JSON array |
| `Status.3` | bit 3 of an integer tag (SINT, INT, DINT, LINT) |
| `Setpoint:DINT`, `Name:STRING` | with a type: checked on writes and used by the bridge for the datatype |

Names are not case-sensitive, at most 40 characters, letters, digits and `_`. An address is at
most 512 characters, with at most three indexes and at most 10000 elements.

The types are those of Logix: `BOOL`, `SINT`, `INT`, `DINT`, `LINT`, `USINT`, `UINT`, `UDINT`,
`ULINT`, `REAL`, `LREAL`, `STRING`. Without a type, the connector uses the type the controller
reports in its reply.

```bash
curl -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
  http://localhost:8080/api/v1/connectors/line1/read \
  -d '{"addresses": ["Speed", "Motor1", "Program:Main.Count", "Grid[1,2]", "Status.3", "Trend[0]{200}"]}'
```

### Values

| CIP type | JSON |
|---|---|
| BOOL | `true` / `false` |
| SINT … ULINT, REAL, LREAL | number |
| STRING (and string UDTs with `LEN` and `DATA`) | string |
| structure | object with the visible members, e.g. `{"Speed": 1450, "Running": true, "Name": "Conveyor"}` |
| `{n}` elements | array |

A structure is decoded with the controller's template for it: its members, their offsets, the
bits that BOOL members use, nested structures and arrays. Hidden members (`ZZZZZZZZZZ…`, the
bytes that hold BOOL members, and members starting with `__`) are left out. A STRING shows
printable ASCII; other bytes read as `?`.

### Writes

```bash
curl -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
  http://localhost:8080/api/v1/connectors/line1/write -d '{"address": "Motor1.Speed", "value": 1500}'
```

- **Type.** The Write Tag service needs the tag's type. The connector takes the one the
  controller reported for the address in an earlier read, else the address's type suffix, else
  it reads the address once first. When the controller answers "type mismatch" the cached type
  is forgotten, so the next write reads it again.
- **Atomic values and arrays** are written with Write Tag: `Ratio` with `2.5`, `Speeds[2]{3}`
  with `[7, 8, 9]`. A number that does not fit the type is refused with 422 before anything is
  sent, e.g. 300 for a SINT.
- **Bits** (`Status.3`) are written with Read-Modify-Write, which changes the one bit in the
  controller: the other bits stay as they are, even if the program writes them at the same
  time.
- **BOOL members** of a structure (`Motor1.Running`) are written as BOOL.
- **Strings** are written as a whole STRING structure: `LEN` and the characters, printable ASCII
  up to the STRING's length (82 for the built-in STRING).
- **Structures** are written member by member: a write of a whole UDT is refused.

### How it works

- **Sessions.** The connector opens a TCP connection, registers an EtherNet/IP session and sends
  every request as an unconnected message (SendRRData), wrapped in an Unconnected Send to the
  Connection Manager with the route path. It reads the controller's identity and logs it, e.g.
  "connected to 192.168.1.10:44818 (1756-L83E/B 33.11, path 1,0)".
- **Batched reads.** The addresses of one read are packed into Multiple Service Packets: as many
  Read Tag requests as fit `max_packet` in both directions, at most 200. A value that does not
  fit a reply (status 0x06) is read again with Read Tag Fragmented, piece by piece, up to 80000
  bytes. A tag the controller refuses is `bad` with its status, e.g. "the controller refused the
  read: path destination unknown (status 0x05)"; the other values of the packet are not
  affected. A controller that does not support Multiple Service Packet is read tag by tag.
- **Controller status.** Every `status_interval_ms` the connector reads the identity status
  (Get Attribute Single, attribute 5). With a major fault (recoverable or not) the connector is
  `degraded` and values are `uncertain` ("the controller has a major fault"). A Logix
  controller (vendor 1) in PROGRAM mode is `degraded` with `uncertain` values too ("the
  controller is in PROGRAM mode"). A device that does not answer is taken as running.
- **Timeouts.** Each request waits up to `timeout_ms`. Replies are matched by the sender context,
  and a late reply to a request that timed out is dropped. While requests time out the connector
  is `degraded`. After `reconnect_after_timeouts` timeouts in a row it reconnects.
- **Closed sessions.** When a request finds the connection closed or the session unknown
  (encapsulation status 0x64), the connector opens it again, registers a new session and sends
  the request once more, without going through the `reconnect` back-off: values stay `good`.
  The log says "the EtherNet/IP session broke (…); reconnected". This happens at most once every
  5 seconds; a connection that breaks more often is lost and the connector reconnects with its
  back-off.
- There are no subscriptions: routes from a `cip` source poll it at their `poll_interval_ms`.

### Browse

`GET /api/v1/connectors/{id}/browse` lists the tags the controller has:

- the root lists the controller-scoped tags and one folder per program (`Program:Main`);
- `?node=Program:Main` lists the program's tags;
- `?node=Motor1` lists a structure's members, `?node=Speeds` an array's elements, paged;
- system tags (`__…`, those the controller marks as system) and module tags (`Local:1:I`) are
  left out.

The tag list (Get Instance Attribute List on the Symbol object, paged) and the templates of
structures are read the first time they are needed and kept in memory for the connection. Each
page is then answered from memory, with `filter`, `offset` and `limit`, also with many thousands
of tags. Each item carries its Logix type, e.g. `"type": "REAL[3]"` or `"type": "Motor"`.

## The `cip-to-opcua` bridge

This bridge declares a list of tag addresses and turns each one into an OPC UA variable. It is
a module of its own, like every connector and bridge. Every `poll_interval_ms` it reads all
points with one connector read, which the connector batches. Points can have an optional linear
`scale`/`offset`, and points with `writable: true` are written back to the controller.

<!-- example: cip-to-opcua -->
```json
{
  "id": "line1-points",
  "type": "cip-to-opcua",
  "source": {
    "connector": "line1",
    "poll_interval_ms": 500,
    "points": [
      {"name": "Motor/Speed", "address": "Motor1.Speed:REAL", "unit": "rpm"},
      {"name": "Motor/Running", "address": "Motor1.Running:BOOL", "writable": true},
      {"name": "Count", "address": "Program:Main.Count:DINT"},
      {"name": "Setpoint", "address": "Setpoint:DINT", "scale": 0.1, "unit": "°C", "writable": true},
      {"name": "Alarm3", "address": "Status.3"},
      {"name": "Recipe", "address": "Recipe:STRING", "writable": true},
      {"name": "Trend", "address": "Trend[0]{10}:REAL"}
    ]
  },
  "target": {"root": "CIP"},
  "options": {"deadband": {"absolute": 0.1}}
}
```

Points can have rates of their own: see [Poll rates](bridges.md#poll-rates).

- **Datatype.** A point's tag datatype is fixed when the bridge starts, before anything is
  read. It is the point's `datatype`, else it follows the address: a bit → `bool`, a type
  suffix → its type (`:REAL` → `float`, `:DINT` → `int32`, `:STRING` → `string`, with `{n}` an
  array such as `float[]`), else `double`. So give non-numeric points a type suffix or a
  `datatype`: a BOOL member, a STRING, a structure (`"datatype": "json"`).
- **Scale and offset** apply to numeric points; they are refused for STRING, BOOL, bit and
  `{n}` points. A write to a scaled point is transformed back, and rounded when the suffix names
  an integer type.
- **Writes.** After a write the bridge reads its points again, so the new value shows at once.
- **Quality** follows the connector: `Uncertain` in PROGRAM mode or with a major fault,
  `UncertainLastUsableValue` while reconnecting, `Bad` for a tag the controller refuses.

An [edge](edge-fleet.md) can run next to a Logix controller: give its connector kind `cip`, and
its points are published with this bridge.

## Robustness

The connector checks every length it reads from the network:

- an encapsulation frame longer than 4064 bytes ends the connection;
- the SendRRData items, the CIP reply, its extended status and every Multiple Service Packet
  offset must lie inside what was received;
- a reply must carry the service it answers, and a value exactly the data of its type and
  element count; template data, tag list entries and string lengths are checked against their
  structures. Otherwise the value is `bad`.

The codec is fuzzed (`ci/fuzz.sh cip`): encapsulation streams, replies, Multiple Service
Packets, identity, tag lists, templates, decoding with templates, addresses, route paths and
encoding (what encodes must decode to the same value). The chaos run (`ci/chaos.sh`) puts
misbehaving controllers in front of the connectors and the bridge, under the sanitizers:

- a proxy in front of the Logix emulator that corrupts its answers: lengths that lie, other
  commands, sessions and status codes, foreign sender contexts, item counts, general and
  extended status, Multiple Service Packet offsets, type codes and handles, data of the wrong
  length, truncated, split and duplicated frames, stalls and resets. At the same time the
  controller switches to PROGRAM mode, reports major faults, refuses Multiple Service Packets,
  hangs, closes its connections and restarts;
- a controller that answers garbage.

## Testing without a controller

`server/connectors/cip/tests/cip_emulator.py` emulates a 1756-L83E behind an Ethernet module with the
Python standard library only:

- RegisterSession, SendRRData, Unconnected Send with a route path check (`--path`, default
  `1,0`);
- Read Tag, Read Tag Fragmented, Write Tag, Read-Modify-Write and Multiple Service Packet, with
  replies cut at `--reply-limit` bytes as an unconnected Logix message is;
- the identity (RUN/PROGRAM, major faults), the paged tag list with a program, a system tag and
  a module tag, and templates for a UDT `Motor` with a nested UDT, a STRING and an array;
- atomic tags of every type, arrays of one and two dimensions and an array larger than a reply.

Its framing and services were checked against the source code of pycomm3, an independent
Python EtherNet/IP client.

The end-to-end scenario `test_cip` in `server/tests/test_e2e.c` covers:

- routes in both directions and the bridge with OPC UA writes;
- every atomic type, structures, nested members, arrays of structures, program tags, two
  dimensions, a fragmented read, Multiple Service Packets and the fallback without them;
- bit writes with Read-Modify-Write, LREAL, array and STRING writes, range and type checks;
- browse with programs, members, elements, filter and pages;
- a wrong route path, PROGRAM mode, a major fault, a connection the controller closes
  (reconnected without a gap) and a controller that hangs.

`test_edge_fleet` runs an edge for a Logix controller.

To try the connector by hand:

```bash
python3 server/connectors/cip/tests/cip_emulator.py 44818 /tmp/cip
# switch the controller to PROGRAM mode and back
echo program > /tmp/cip/mode; rm /tmp/cip/mode
```
