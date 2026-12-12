# Design

## Context

Connector kinds implement `gw_conn_kind` (`server/src/gw/gw_conn.h`). The runtime owns the
following: lifecycle, reconnect with backoff, the offline write queue, counters and the
per-connector I/O thread. A kind supplies the following:

- address validation;
- `start`/`stop`;
- the operations it can serve.

Routes choose `poll` mode for a source whose connector has `read` but not `subscribe`.

## Decisions

### No subscribe; polling belongs to routes
Modbus has no change notification. A `subscribe` that polls inside the kind would duplicate the
route poller, which already has a per-route `poll_interval_ms`. The kind therefore declares
`read` and `write` only. A route from `modbus` defaults to `mode: poll`.

The plan in the protocol evaluation also called for a per-connector default interval. It is not
added: the route default (1000 ms) applies, and each route can set its own.

### Address syntax
The syntax is `[<unit>/]<table>/<offset>[:<type>[:<order>]]`:

- The unit is optional and falls back to `unit_id`, because most TCP devices have one unit.
- `address_base: 1` accepts the 1-based register numbers that many manuals use.
- `string<n>` counts bytes, not registers, because manuals give field sizes in characters.

### Byte order
The value is encoded big-endian (`abcd`) and then transformed:

| Order | Transformation |
|---|---|
| `abcd` | none (big-endian) |
| `badc` | bytes swapped within each 16-bit word |
| `cdab` | word order reversed |
| `dcba` | both |

This defines the order uniformly for 16-, 32- and 64-bit values. Strings ignore the word swap,
because a word-swapped string is not a convention any device uses.

### Batching
One `read` call carries the addresses of one API request, or of one route poll.

1. The addresses are sorted by unit, table and offset.
2. Each run is cut at a different unit or table, at a gap larger than `max_gap`, or at
   `max_registers`/`max_bits`.
3. If a batch draws a Modbus exception, its addresses are read one by one. One illegal address
   then does not blank its neighbours, and the default `max_gap: 0` keeps batches from spanning
   unmapped registers.

### Errors
These errors only affect the values involved:

- exceptions (errno above `MODBUS_ENOBASE`);
- CRC/bad-data errors;
- timeouts.

All other errors (reset, refused, closed) call `gw_conn_lost`, so the runtime reconnects with
backoff. After a timeout or a bad frame, the kind flushes the connection, so a late reply is
not taken as the answer to the next request.

### Writes
- Values are range-checked against the type before anything is sent, and a value out of range
  returns 422.
- One coil or one register is written with FC 5/6. `single_write: false` forces FC 15/16 for
  devices that only implement those.
- The offline queue is off by default (`max_queue: 0`). A setpoint replayed minutes later is
  rarely wanted on a machine.

### Bridge: declared points, one read per poll
Modbus has no browsing, so `modbus-to-opcua` takes its items from `source.points`. Each poll
reads every point in one `GW_OP_READ`. The kind sorts and batches it, so a device with a hundred
adjacent registers costs one request, not a hundred route polls.

- A poll is skipped while the previous one is still running.
- A successful write-back triggers an immediate poll, so the node shows what the device
  accepted.
- `scale`/`offset` belong to the point. The tag becomes a Double, and writes are inverted and
  rounded for integer registers.

### Timeouts, TCP and RTU
On TCP, a peer that stops answering often leaves a half-open connection that never recovers.
After `reconnect_after_timeouts` timeouts in a row (default 3) the kind gives the connection up.

On RTU, a timeout usually means one silent unit on a shared bus. Reconnecting would not help,
and it would interrupt the other units, so the default there is 0 (never). Both modes report
`degraded` while timeouts last.

libmodbus waits for a reply even to an RTU broadcast. Broadcast writes therefore use
`broadcast_delay_ms` as the reply timeout, and a timeout counts as success.

### Runtime fix
`gw_conn_degraded` reasons were kept across a lost connection, so a reconnected instance stayed
`degraded`. A loss now clears the reason, and each instance reports its own.

## Risks

- RTU is tested over a pseudo-terminal, not a real UART. Baud rate, parity timing and RS-485
  direction control are not exercised.
- Kubernetes can only open a host serial device from a privileged pod, unless a device plugin is
  used. The docs recommend an RTU-to-TCP gateway instead.
- 64-bit integers above 2^53 lose precision in JSON numbers. This is the same limit as every
  other kind.
- The Alpine image build could not be run in the development container: the package mirror is
  blocked there. `libmodbus-dev` and `libmodbus` are Alpine community packages, and CI
  (`e2e.yml`) builds the image.
