# BACnet/IP

The gateway talks to building automation devices over BACnet/IP (ASHRAE 135, ISO 16484-5), the
protocol of HVAC controllers, room automation, chillers, boilers, meters and lighting
controllers. The `bacnet` connector kind and the `bacnet-to-opcua` bridge do this. The gateway
has its own implementation of BACnet/IP in C. It needs no BACnet stack or library, so it runs on
Linux, in a container or in Kubernetes.

| | |
|---|---|
| Protocol | BACnet/IP over UDP (BVLC, NPDU, confirmed and unconfirmed services), port 47808 |
| Devices | any BACnet/IP device; MS/TP and other networks through a BACnet router |
| Services | ReadProperty, ReadPropertyMultiple, WriteProperty (with priority and relinquish), Who-Is / I-Am |
| Addressing | objects and properties: `analog-input:3`, `av:12`, `bo:1`, `msv:2.state-text[1]`, `device:1234.object-name` |
| Values | polled; up to `max_per_request` properties per request; status flags turn into quality |
| Types | real, double, signed and unsigned integers, boolean, enumerated, character strings, bit strings, dates, times, object identifiers, arrays |

**When to use it.** Building automation and plant utilities (cooling water, compressed air, room
climate of clean rooms) usually speak BACnet, not OPC UA. With this connector their points sit
in the same OPC UA address space as the production PLCs.

## Setting up the device

BACnet/IP needs nothing on the device beyond its network settings: an IP address and the UDP
port (47808 unless changed). You need from the integrator or the device's tool:

- the **IP address** of the device, or of the BACnet router in front of an MS/TP trunk;
- for a device behind a router: its **network number** and **MAC address** (on MS/TP the station
  address, 0 to 127);
- optionally the **device instance**. Without it the connector asks the device with Who-Is.

The gateway is a BACnet client only. It does not answer Who-Is or serve objects of its own, so
it does not need a device instance or a BBMD registration. Each `bacnet` connector talks to one
device.

## The `bacnet` connector

```json
{"id": "ahu1", "kind": "bacnet", "config": {"host": "192.168.10.50", "device_instance": 1234}}
```

| Key | Default | Meaning |
|---|---|---|
| `host` | — | The device's IP address, or the BACnet router's. |
| `port` | 47808 | The device's UDP port. |
| `device_instance` | — | The instance of the device object. Without it the connector sends Who-Is and takes the I-Am. |
| `network` | — | The network number of a device behind a BACnet router (e.g. an MS/TP trunk). |
| `mac` | — | With `network`: the device's MAC address on that network, in hex (`"0a"` is MS/TP station 10). |
| `local_port` | 0 | The gateway's own UDP port; 0 picks a free one. Set 47808 for devices that answer only to that port. |
| `timeout_ms` | 2000 | How long a request waits for its answer. |
| `reconnect_after_timeouts` | 3 | The connection counts as lost after this many timeouts in a row; 0 never. |
| `max_per_request` | 16 | Properties per ReadPropertyMultiple, at most 200. |
| `status_flags` | true | Read the status flags of every object whose present-value is read; fault and out-of-service make the value `uncertain`. |
| `write_priority` | 16 | Priority of writes to present-value, 1 to 16 (6 is reserved). |
| `status_interval_ms` | 10000 | How often the device's system-status is read; 0 never. |
| `poll_interval_ms` | 1000 | Poll interval of routes and bridges from this connector that set none. |
| `quarantine_s` | 60 | How long an address the device refuses is left out of the polls; doubles up to an hour. 0: never. See [Addresses a device refuses](connectors.md#addresses-a-device-refuses). |
| `max_queue` | 0 | Writes held while the device is unreachable; with 0 they fail with 503. |

**Routed devices.** For a device on another BACnet network, `host` is the router and `network`
and `mac` name the device:

```json
{"id": "vav12", "kind": "bacnet", "config": {"host": "192.168.10.2", "network": 5, "mac": "0c", "device_instance": 5012}}
```

### Addresses

`<object>:<instance>[.<property>][[<index>]]`

- **Object**: the type's name (`analog-input`, `binary-output`, `multi-state-value`,
  `characterstring-value`, `device`, …), its short form (`ai`, `ao`, `av`, `bi`, `bo`, `bv`,
  `msi`, `mso`, `msv`, `dev`) or its number (0 to 1023, for vendor objects).
- **Instance**: 0 to 4194303.
- **Property**: its name (`present-value`, `object-name`, `description`, `units`,
  `status-flags`, `out-of-service`, `priority-array`, `state-text`, `high-limit`, …) or its
  number. Without one the address is the present-value.
- **Index**: an element of an array property, `[0]` being its length:
  `msv:2.state-text[1]`, `av:0.priority-array[8]`.

```bash
curl -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
  http://localhost:8080/connectors/ahu1/read \
  -d '{"addresses": ["ai:0", "ai:0.units", "bo:1", "msv:0", "msv:0.state-text", "device:1234.model-name"]}'
```

### Values

| BACnet type | Value |
|---|---|
| REAL, Double | number (NaN and infinities are `bad`) |
| Unsigned, Signed, Enumerated | number; the present-value of binary objects is a `bool` |
| Boolean | `bool` |
| CharacterString | string; ISO 8859-1 and UCS-2 are converted to UTF-8 |
| BitString | array of `bool` (status-flags: in-alarm, fault, overridden, out-of-service) |
| Date, Time | `"2026-12-16"`, `"14:30:05.00"`; unspecified parts are `*` |
| BACnetObjectIdentifier | `"analog-input:3"` |
| list or array | array (object-list, priority-array, state-text always); constructed values are nested arrays |

### Writes

Writes use WriteProperty. The connector encodes the value in the type the property needs:

| Property | Objects | Type |
|---|---|---|
| present-value | analog output and value | REAL |
| present-value | binary output and value | enumerated (`true` is active) |
| present-value | multi-state output and value, positive-integer-value | Unsigned (multi-state ≥ 1) |
| present-value | integer-value | Signed |
| present-value | characterstring-value | CharacterString |
| object-name, description, location | any | CharacterString |
| out-of-service | any | Boolean |
| cov-increment, high-limit, low-limit | any | REAL |

Input objects and array elements are read-only. A write to present-value carries a priority:
`write_priority`, or the write's `options.priority`. Writing `null` relinquishes the
connector's priority, so the next lower priority or the relinquish-default takes over:

```bash
curl -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
  http://localhost:8080/connectors/ahu1/write \
  -d '{"address": "av:0", "value": 21.5, "options": {"priority": 8}}'
curl -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
  http://localhost:8080/connectors/ahu1/write \
  -d '{"address": "av:0", "value": null, "options": {"priority": 8}}'
```

### Browse

Browse lists the device's objects from its object-list, with their object-names, as variables
with their address and datatype. The list is read once per connection and then paged and
filtered from memory, so devices with thousands of objects browse quickly. A device that cannot
send its object-list in one answer is read element by element.

### How it works

- **Batched reads.** A read of several addresses is grouped by object and sent as
  ReadPropertyMultiple, `max_per_request` properties at a time. When an answer is too long for
  the device's APDU (abort *segmentation not supported* or *buffer overflow*), the connector
  halves the batch and keeps the smaller size. A device without ReadPropertyMultiple (Reject
  *unrecognized service*) is read with ReadProperty from then on. When the device refuses a
  batch otherwise, its properties are read one by one, so only the refused one is `bad`, with
  the reason, e.g. "unknown-object (object, 31)".
- **Status flags.** For each object whose present-value is read, its status-flags come with the
  same request. An object in fault is `uncertain` ("the object reports a fault"), one that is out
  of service too.
- **Device status.** At start the connector reads the device's object-name and model-name and
  logs them. Every `status_interval_ms` it reads the system-status. In download-required,
  download-in-progress and non-operational the connector is `degraded` and values are
  `uncertain`.
- **Timeouts.** BACnet/IP is UDP: there is no connection to lose. A request waits `timeout_ms`.
  While requests time out the connector is `degraded`; after `reconnect_after_timeouts` timeouts
  in a row it counts as lost and reconnects with its `reconnect` back-off. An ICMP *port
  unreachable* counts as lost at once.
- **Invoke IDs.** Every confirmed request carries an invoke ID. Answers with another ID, late
  answers to an earlier request and datagrams from other addresses are dropped.
- **No segmentation.** The connector does not take segmented answers; it asks for less instead.
- BACnet COV subscriptions are not used. Routes from a `bacnet` source poll it at their
  `poll_interval_ms`.

## The `bacnet-to-opcua` bridge

This bridge declares a list of BACnet properties and turns each one into an OPC UA variable.
It is a module of its own, like every connector and bridge. Every `poll_interval_ms` it reads
all points with one connector read, which the connector batches. Points can have an optional
linear `scale`/`offset`, and points with `writable: true` are written back to the device.

<!-- example: bacnet-to-opcua -->
```json
{
  "id": "ahu1-points",
  "type": "bacnet-to-opcua",
  "source": {
    "connector": "ahu1",
    "poll_interval_ms": 2000,
    "points": [
      {"name": "SupplyAir/Temp", "address": "ai:0", "unit": "°C"},
      {"name": "SupplyAir/Setpoint", "address": "av:0", "unit": "°C", "writable": true},
      {"name": "Fan/Command", "address": "bo:0", "writable": true},
      {"name": "Fan/Running", "address": "bi:0"},
      {"name": "Mode", "address": "msv:0", "writable": true},
      {"name": "Name", "address": "device:1234.object-name"},
      {"name": "Fan/Speed", "address": "ao:0", "scale": 0.01, "datatype": "double"}
    ]
  },
  "target": {"root": "BACnet"},
  "options": {"deadband": {"absolute": 0.1}}
}
```

Points can have rates of their own: see [Poll rates](bridges.md#poll-rates).

- **Datatype** follows the object type: present-values of analog objects are `float`, of binary
  objects `bool`, of multi-state objects `uint32`, of integer-value `int32`, of
  characterstring-value `string`. Properties with a known type get it (`object-name` → `string`,
  `out-of-service` → `bool`, `units` → `uint32`). Any other property needs a `datatype`.
- **Writes** follow the table above with the connector's `write_priority`. After a write the
  bridge reads its points again, so the new value shows at once.
- **Quality** follows the connector: `Uncertain` for objects in fault or out of service and for
  a non-operational device, `UncertainLastUsableValue` while the device does not answer, `Bad`
  for a property the device refuses.

An [edge](edge-fleet.md) can run next to a building controller: give its connector kind
`bacnet`, and its points are published with this bridge.

## Robustness

The connector checks every length it reads from the network:

- every tag length, extended length and context tag is checked against the end of the datagram
  before it is read; constructed values are nested at most 8 deep;
- a datagram that is not BVLC, carries a network-layer message, a foreign invoke ID or a
  segmented answer is dropped or turned into an error, never trusted;
- the answer to ReadPropertyMultiple must name the objects and properties it was asked for.

The codec is fuzzed (`ci/fuzz.sh bacnet`). The chaos run (`ci/chaos.sh`) puts misbehaving devices
in front of four connectors and two bridges, under the sanitizers:

- a UDP proxy in front of the BACnet emulator that corrupts the device's answers: lengths and
  tags that lie, foreign invoke IDs, other PDU types, segmented answers, network messages,
  truncated and duplicated datagrams and silence. At the same time the device goes
  non-operational, reports faults, stops answering and restarts;
- a device that answers garbage, directly and through a router.

## Testing without a device

`server/connectors/bacnet/tests/bacnet_emulator.py` emulates a BACnet/IP device with the Python standard
library only:

- Who-Is / I-Am, ReadProperty, ReadPropertyMultiple and WriteProperty with priority arrays and
  relinquish;
- analog, binary and multi-state inputs, outputs and values, integer-value and
  characterstring-value objects, the device object with its object-list and system-status;
- a router mode (`--network`, `--mac`), a device without ReadPropertyMultiple (`--no-rpm`), a
  small APDU (`--max-apdu`) and many objects (`--objects`).

The end-to-end scenario `test_bacnet` in `server/tests/test_e2e.c` covers:

- reads of every value type, writes with priority and relinquish, routes in both directions and
  the bridge with OPC UA writes;
- Who-Is, a routed device, browse, batching and the fallbacks for small APDUs and devices
  without ReadPropertyMultiple;
- fault and out-of-service flags, a non-operational device and a device that stops answering.

To try the connector by hand:

```bash
python3 server/connectors/bacnet/tests/bacnet_emulator.py 47808 /tmp/bacnet
# change a value, report a fault, go non-operational
echo "ai:0 23.5" > /tmp/bacnet/poke
echo "analog-input:0" > /tmp/bacnet/fault
echo 4 > /tmp/bacnet/status; rm /tmp/bacnet/status
```
