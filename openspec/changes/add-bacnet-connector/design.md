# Design

## Frames

BACnet/IP datagrams start with a BVLC header: `81`, the function (`0A` unicast, `0B`
broadcast, `04` forwarded, which adds the original sender's 6-byte address) and the 2-byte
length of the whole datagram. The NPDU follows: version `01` and a control byte (`04` expecting
a reply, `20` destination present, `08` source present, `80` network-layer message). A request to
a device behind a router carries DNET, DLEN and DADR and a hop count of 255; the router's answer
carries SNET and SADR, which are skipped. Network-layer messages are not for a client and are
dropped.

The APDU of a confirmed request is `00`, the accepted size (`05`: 1476 bytes, no segmentation),
the invoke ID and the service. Answers are SimpleACK (`20`), ComplexACK (`30`; with `08` set it
is segmented and refused), Error (`50`, error class and code), Reject (`60`) and Abort (`70`,
`71`).

| Service | Number | Use |
|---|---|---|
| ReadProperty | 12 | single reads and fallbacks; object-list elements |
| ReadPropertyMultiple | 14 | batched reads |
| WriteProperty | 15 | writes, with priority for present-value |
| Who-Is / I-Am | 8 / 0 (unconfirmed) | the device instance when not configured |

## Values

Application tags carry the type (0 NULL to 12 object identifier), extended tag numbers and
lengths. Every length is checked against the end of the data before it is read; constructed
values (opening and closing context tags) are nested at most 8 deep. Lists and arrays become
JSON arrays; object-list, priority-array and state-text are always arrays.

Writes encode the value in the type the property needs (`bn_write_type`), decided from the
object type and property, not from the JSON value, so `21` is still a REAL for an analog value.
NULL relinquishes and is allowed for present-value only.

## Reads

The addresses of a read are sorted by object (`qsort_r`) and sent as ReadPropertyMultiple of at
most `max_per_request` properties. With `status_flags` the status-flags of every object whose
present-value is read join the batch once. The answer is matched by object and property; a
property the device leaves out is `bad`.

Fallbacks are kept for the connection:

- abort *segmentation not supported*, *buffer overflow* or *APDU too long*, or a segmented ACK:
  the batch size is halved and kept;
- reject *unrecognized service*: ReadProperty from then on;
- any other refusal: the batch's properties are read one by one.

## Link

One UDP socket per connector, `connect()`ed to the device (or router), so datagrams from other
addresses never reach it and an ICMP *port unreachable* surfaces as `ECONNREFUSED`, which
counts as a lost connection. Before each request, datagrams waiting on the socket are drained.
The invoke ID increments per request; answers with another ID are dropped while the request
waits. `local_port` binds a fixed port for devices that answer only to 47808.

## Browse

The device's object-list (property 76) is read whole; when that fails, element 0 gives the
count and the elements are read with batched ReadPropertyMultiple, up to 100,000. The
object-names follow in batches. The result is cached per connection and paged and filtered
from memory, as for the other kinds, so browse stays fast with large devices.

## Not in this change

COV subscriptions, segmentation, registering as a foreign device with a BBMD, BACnet/SC, and
serving objects of our own (the gateway is a client).
