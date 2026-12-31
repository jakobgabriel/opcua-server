# Writing to PLCs safely

A write to a PLC can move a machine. This page is about limiting what the gateway may write, seeing
who wrote what, and stopping all writes at once. It applies to every connector kind whose other end
is a device: `modbus`, `s7`, `s7plus`, `ads`, `fins`, `melsec`, `keyence`, `panasonic`, `saia`, `cip`, `pccc` and `bacnet`.

A write can reach a PLC on four ways: the [REST API](rest-api.md#connectors), a
[route](rest-api.md#routes) from a tag, a [bridge](bridges.md) point with `writable: true`, and a
method call. All of them pass one check in the connector runtime, so a rule cannot be bypassed by
taking another way.

:::warning
This is a safeguard against mistakes, not a safety function. Interlocks, limits that protect people
or the machine, and emergency stops belong in the PLC and the safety controller.
:::

## Write policy

`write_policy` in the connector's `config`:

<!-- config: write-policy -->
```json
{
  "hub": {
    "connectors": [{
      "id": "press1",
      "kind": "s7",
      "config": {
        "host": "192.168.0.10",
        "write_policy": {
          "mode": "allowlist",
          "allow": ["DB10.DBD0:real", "DB10.DBW4"],
          "limits": {
            "DB10.DBD0:real": {"min": 0, "max": 180, "max_step": 10},
            "DB10.DBW4": {"values": [1, 2, 3]}
          },
          "rate": {"per_second": 20, "per_address_ms": 250},
          "refuse_when": ["program"],
          "verify": true
        }
      }
    }]
  }
}
```

| Key | Meaning |
|---|---|
| `mode` | Required. `read_only`: no writes. `allowlist`: only addresses in `allow`. `open`: every address except those in `deny`. |
| `allow` | Address patterns that may be written, and `call:<method>` for [methods](#methods). |
| `deny` | Address patterns that may not be written. Wins over `allow`. |
| `limits` | Address pattern → limits. If several patterns match an address, all of them apply. |
| `limits.*.min`, `max` | Smallest and largest value, of each element for arrays. A value that is not a number is refused. |
| `limits.*.max_step` | Largest change from the value in the PLC, which is read just before the write. If it cannot be read, nothing is written. |
| `limits.*.values` | The values allowed. |
| `limits.*.verify` | Overrides `verify` for these addresses. |
| `limits.*.four_eyes` | A second person has to [confirm](#four-eyes-writes) each write. |
| `confirm_within_s` | How long such a write waits for its confirmation: 5 to 3600 seconds, 60 by default. |
| `rate.per_second` | Writes per second to the device, with bursts of up to one second's worth. |
| `rate.per_address_ms` | Shortest time between two writes to the same address. |
| `refuse_when` | Refuse writes while the PLC is stopped or in program mode (`program`), reports a fault (`fault`), or does not report its state (`unknown`). |
| `verify` | Read the address back after the write. If the PLC holds another value the write fails with `verify_failed`. |
| `also` | A second policy with the same keys: a write has to pass both. An [edge](edge-fleet.md#limits-set-at-the-edge) puts its own there. |
| `record_previous` | Read the address before each write, so that the [audit](#audit) has the old value. |

**Without a `write_policy` a connector accepts every write**, as in earlier versions. The server
logs a warning at start that names those connectors, and `GET /api/v1/writes` lists them in
`without_policy`.

A changed policy takes effect at once, without a reconnect. Bridge points it forbids become
read-only nodes, and the bridge lists a `read_only` warning for each.

### Patterns

`*` stands for any text and `?` for one character; everything else is literal, `[` too, and upper
and lower case are the same. A pattern is compared with the address **as it is written** in the
request, route or bridge point:

- `DB10.DBW0` does not match `DB10.DBW0:int`. Use `DB10.DBW0*` to cover both, but note that this
  covers `DB10.DBW00` or `DB10.DBW0:real` as well.
- Most protocols have several addresses for one place in memory: `DB10.DBB1` is half of
  `DB10.DBW0`, and an array covers its elements. A `deny` for one spelling does not stop the others.

So use **`allowlist` with exact addresses** where it matters. `deny` and `open` are for keeping
clients from mistakes, not for shutting anybody out.

When a structure is written as a JSON object, the limits and `deny` also apply to its members
(`Recipe.Speed` in a write to `Recipe`). They are not looked up inside arrays of structures.

### PLC state

`refuse_when` asks the PLC for its state before each write, which costs one more request. If the PLC
does not answer that, nothing is written.

| Kind | `program` | `fault` |
|---|---|---|
| `s7` | CPU in STOP | not reported |
| `ads` | not in RUN | ADS state ERROR |
| `fins` | PROGRAM mode | fatal error |
| `melsec` | STOP or PAUSE | not reported |
| `keyence` | PROGRAM | not reported (the PLC's error number does not tell how serious it is) |
| `panasonic` | PROG | not reported (the self-diagnostic error does not tell how serious it is) |
| `saia` | STOP | HALT (the CPU stopped on an error) |
| `cip` | PROGRAM mode | major fault |
| `pccc` | program or test mode | major error |
| `bacnet` | download required or in progress | non-operational |

`modbus` has no such state and `s7plus` does not read it, so their policy has no `refuse_when`.

### Methods

Some kinds offer methods that change the device: starting and stopping an S7 CPU, downloading a
block, a raw Modbus request. As soon as a connector has a `write_policy`, these need an entry of
their own in `allow`, in every mode; `"*"` does not include them:

```json
{"mode": "open", "allow": ["call:plc_hot_start", "call:set_clock"]}
```

The kind's own switch still counts, such as `allow_plc_control` for `s7`. Value limits and
`refuse_when` do not apply to methods, so a stopped PLC can be started. Methods
that only read are always allowed.

### Writes that wait

With `max_queue` a connector keeps writes while the PLC is away. They are checked when they are
accepted and again before they are sent, so a policy or a freeze set in the meantime counts. The
default for PLC kinds is 0: a write fails at once instead of reaching the machine later.

### Four-eyes writes

For values where a mistake is expensive, such as a recipe or an operating mode, a limit can ask for a
second person:

<!-- config: four-eyes -->
```json
{
  "hub": {
    "connectors": [{
      "id": "press1",
      "kind": "s7",
      "config": {
        "host": "192.168.0.10",
        "write_policy": {
          "mode": "allowlist",
          "allow": ["DB10.DBW4"],
          "limits": {"DB10.DBW4": {"values": [1, 2, 3], "four_eyes": true}},
          "confirm_within_s": 120
        }
      }
    }]
  }
}
```

A write to `DB10.DBW4` is then not made. It answers **202** with an id:

```sh
curl -s -X POST $HUB/api/v1/connectors/press1/write -H "Authorization: Bearer $TOKEN_A" \
  -H 'Content-Type: application/json' -d '{"address": "DB10.DBW4", "value": 2}'
# {"hold_id":"5f0c…","connector":"press1","address":"DB10.DBW4","value":2,"by":"api:op-a",
#  "since":"…","expires_at":"…"}
curl -s $HUB/api/v1/writes/holds -H "Authorization: Bearer $TOKEN_B"                       # what waits
curl -s -X POST $HUB/api/v1/writes/holds/5f0c…/confirm -H "Authorization: Bearer $TOKEN_B" # writes it
curl -s -X POST $HUB/api/v1/writes/holds/5f0c…/reject  -H "Authorization: Bearer $TOKEN_B" # drops it
```

- The second person needs **another token**, with the role `operator` or `admin` and the connector in
  its [scopes](#token-scopes). People who share a token count as one person, so give each their own.
- The value is written as it was asked for. The answer to `confirm` says how the write went.
- Everything is checked twice: when the write is asked for, and again when it is confirmed. `max_step`
  and `refuse_when`, which need the PLC, are checked only then.
- A confirmation counts once. If the write fails, it has to be asked for again. It is never kept for
  a PLC that is away, whatever `max_queue` says.
- Without a confirmation in time the write is dropped. What waits is also lost when the server
  restarts. At most 200 writes wait, 20 of one token.
- **Every other way is refused** (`needs_confirmation`): routes, gateway methods, commands an edge
  receives, and OPC UA, where bridge points with such an address are read-only nodes.
- A structure waits as a whole when one of its members needs a confirmation.

This keeps operators from mistakes and from acting alone. It does not bind an `admin`, who can change
the policy itself, and the notes on [patterns](#patterns) count here too: another spelling of the
address is another address. Methods have no four-eyes: allow them or leave them out.

## Bursts of writes

A PLC takes a few milliseconds to a few tens for a write. Dragging a slider makes them faster than
that, and they wait. By default every write is sent, in the order it was made, taking turns with the
reads. `writes` in the config of the connector changes that:

```json
{"id": "press1", "kind": "s7", "config": {"host": "10.0.0.5",
  "writes": {"coalesce": true, "ordered": ["DB10.DBW20"], "priority": "writes"}}}
```

| Key | Default | |
|---|---|---|
| `coalesce` | `false` | A newer write drops the one that still waits for the same address. |
| `ordered` | `[]` | [Patterns](#patterns) of addresses of which every write is sent as well, e.g. command words and counters. |
| `priority` | `fair` | `fair`: writes and reads in the order they came. `writes`: waiting writes go before the next read. |

What a burst does with `coalesce`:

- **Only the last value arrives**, and with it all that the PLC had already been given: 100 writes in
  50 ms to a PLC that needs 20 ms for each are 4 or fewer. What arrives is part of what was sent, in
  the same order, so the last write always comes last.
- **Pulses all arrive.** `true`, `false`, `0` and `1` are always sent, also inside arrays and structures.
- **A trigger finds the values set before it.** Nothing written before a Boolean, an `ordered` address
  or a method call is dropped for a write after it. Two recipes, each followed by its start bit, both
  arrive.
- **If a number triggers something in the PLC, list its address in `ordered`.** The server cannot know
  that `8` is a command.
- Writes to addresses with a `max_step` and those a second person confirmed are always sent. So are
  writes with other options, e.g. another BACnet priority.
- The same address in two spellings counts as two addresses.

A write that was dropped is not an error: REST answers 200 with `{"ok": true, "superseded": true}`, the
[audit](#audit) has it as `superseded`, and `writes_coalesced` in the connector's status counts them.
An OPC UA client is not told. The write counted for `rate` when it was made. After an outage the
writes held by `max_queue` are treated the same way.

With `priority: writes`, writes wait for the read that is running, not for those behind it. If they
never stop, a read still gets its turn at least every second.

Changing `writes` does not reconnect. `coalesce` and `priority` apply to PLCs and other devices, not to
`mqtt`, `opcua` and the other kinds, which send every value.

## What a refused write looks like

| Code | Status | |
|---|---|---|
| `write_refused` | 403 | the policy forbids the address or method |
| `out_of_scope` | 403 | the token's [scopes](#token-scopes) do not include the connector or tag |
| `writes_frozen` | 403 | writes are frozen |
| `needs_confirmation` | 403 | the address needs a [second person](#four-eyes-writes), so only the REST API can ask for the write |
| `own_write` | 403 | the same token asked for the write and tries to confirm it |
| `too_many_holds` | 429 | too many writes wait for a second person |
| `value_out_of_limits` | 422 | outside `min`, `max`, `max_step` or `values` |
| `plc_state` | 409 | the PLC is in a state listed in `refuse_when` |
| `rate_limited` | 429 | too many writes |
| `verify_failed` | 502 | written, but the PLC holds another value (`written` and `read` in the response) |

For the REST API these are in the response. **OPC UA clients are not told**: writes from OPC UA are
handed on after the server has answered, so a client gets Good, and a bridge point then shows
the PLC's value again. Clients should read back what they wrote. Only points the policy forbids
altogether, points of device connectors while writes are [frozen](#freeze-all-writes), and writes by users without
[write rights](#opc-ua-write-rights) are refused directly (`BadUserAccessDenied`). Such refusals are not in the audit. A tag that a route writes
to a PLC keeps the refused value; the route shows the error.

## Audit

Every attempt to change a device is recorded, whether it was written or refused:

```sh
curl -s "$HUB/api/v1/audit/writes?connector=press1&limit=1" -H "$AUTH"
```

```json
{"items": [{
   "seq": 4711, "ts": "2026-12-11T10:00:00.250Z", "op": "write",
   "connector": "press1", "address": "DB10.DBD0:real", "value": 120, "previous": 115,
   "origin": {"kind": "opcua", "name": "alice"}, "via": "bridge:line1", "result": "written"}],
 "next_cursor": "4711", "kept": 5210, "file_lost": 0}
```

`origin` is who wrote the value and `via` the route or bridge that carried it:

| `origin.kind` | `origin.name` |
|---|---|
| `api` | name of the API token |
| `opcua` | user name, or `anonymous` |
| `connector` | address the value came from, e.g. `broker1:plant/line1/setpoint` |
| `method` | the gateway method. OPC UA users are not known for method calls |
| `bridge` | the bridge itself |
| `edge_command` | `unverified`: commands an edge [refused](edge-fleet.md#signed-write-commands) (`op` is `command`) |

`result` is `written`, `verified` (read back), `queued` (a second record follows when it is sent),
`superseded` (not made: a [newer one](#bursts-of-writes) took its place),
`held` (waits for a [second person](#four-eyes-writes)), `rejected` or `expired` (nobody confirmed it),
`refused`, `failed` (the PLC or the connection; `code` and `message` say why) or `mismatch`
(`verify` read another value, see `read_back`). The records of a four-eyes write share a `hold_id`;
`confirmed_by` or `rejected_by` names the second person. Freezing and unfreezing are recorded too.

Filters: `connector`, `address` and `origin` (patterns, e.g. `origin=opcua:*`), `result`, `from`,
`to`. Pages go from new to old; pass `next_cursor` as `cursor`. The role `admin` is needed.

`hub.audit` says where records are kept:

| Key | Default | |
|---|---|---|
| `max_records` | 10000 | Records in memory. The oldest are dropped; all are gone after a restart. |
| `log` | `refused` | Also log records: `all`, `refused` (with failed ones) or `off`; at most 20 per second. |
| `file` | | Also append each record to this file, one JSON object per line. The server does not start if it cannot be opened. |
| `opcua_events` | `false` | Also send each record as an [OPC UA event](#audit-events). |
| `max_bytes`, `keep` | 10 MiB, 5 | The file is renamed to `file.1` at this size; this many old files are kept. |

The audit never holds up a write. If the disk is full or too slow, records are missing in the file;
`file_lost` counts them. Values over 1 kB are recorded by size only. The file is not protected
against changes: send the log or the file to another system if you need evidence.

### Audit events

With `hub.audit.opcua_events: true` the server also sends each record as an event of its `Server` object
(`i=2253`), for a SCADA system or alarm log that already collects OPC UA events:

| Field | |
|---|---|
| `EventType` | `AuditWriteUpdateEventType` for writes, `AuditEventType` for calls, freezes and refused edge commands |
| `ClientUserId` | `<kind>:<name>` of the origin, e.g. `opcua:alice` or `api:shift-lead` |
| `SourceName` | `<connector>:<address>` |
| `Status` | `false` when it was refused or failed |
| `NewValue`, `OldValue` | The value written, and the previous one if it was read. Numbers are `Double`; arrays and structures are JSON text, left out over 1 kB. |
| `Message` | Everything in one line, with the route or bridge, the result and the reason |
| `ClientAuditEntryId` | The `hold_id` of a [four-eyes write](#four-eyes-writes) |
| `Severity` | 100, or 500 for what was refused or failed |

**Every client that may connect can subscribe to these events**, unlike the REST audit, which needs the
role `admin`. Switch them on only where all OPC UA users may see who writes what. At most 50 events are sent
per second; the log says how many were left out. Use the file or the REST API for a complete record.

## Freeze all writes

```sh
curl -s -X POST $HUB/api/v1/writes/freeze -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"reason": "maintenance on line 1"}'
curl -s $HUB/api/v1/writes -H "$AUTH"
# {"frozen":true,"since":"...","by":"api:shift-lead","reason":"maintenance on line 1","survives_restart":true,"waiting":0,"without_policy":[]}
curl -s -X POST $HUB/api/v1/writes/unfreeze -H "$AUTH"
```

While frozen, every write and every method that changes a device is refused, on all device
connectors and whatever their policy; reading goes on. OPC UA clients see the points of these
connectors as read-only meanwhile. A write already sent to the PLC is not taken
back. The role `admin` is needed. `/healthz` shows `writes_frozen: true`.

The freeze outlasts a restart when `hub.persist` is on (`survives_restart`). It applies to this
server: each [edge](edge-fleet.md) has its own.

## Who may write

- **REST and WebSocket**: tokens with the role `operator` or `admin`. An operator token can be
  limited to connectors and tags with [scopes](#token-scopes).
- **OPC UA**: by default every session that may connect, anonymous ones too. Limit that with
  [`auth.writes`](#opc-ua-write-rights).
- **Edges**: only the central server. Its write commands are
  [signed](edge-fleet.md#signed-write-commands); an edge refuses all others. A `write_policy` in the
  edge's connector config is checked at the edge. The edge's own file can set
  [limits](edge-fleet.md#limits-set-at-the-edge) that the central server can only tighten
  (`hub.edge.write_policy`), or switch writing off (`hub.edge.writes: "off"`).
- **Other Sparkplug edge nodes** (a `sparkplug` connector with role `edge`): whoever can publish on
  the broker, since Sparkplug itself has no signatures. Give each client its own credentials and topic
  rights.

### OPC UA write rights

<!-- config: opcua-write-rights -->
```json
{
  "auth": {
    "anonymous": true,
    "writes": "role",
    "writes_need_encryption": true,
    "username_password": [
      {"user": "shift-lead", "password_env": "PW_SHIFT_LEAD", "role": "operator"},
      {"user": "hmi-line1", "password_env": "PW_HMI1", "role": "operator", "write_tags": ["Line1/*"]},
      {"user": "historian", "password_env": "PW_HISTORIAN"}
    ]
  }
}
```

| Key | Meaning |
|---|---|
| `auth.writes` | `anyone` (default), `authenticated` (a user name or a user certificate) or `role` (users with the role `operator` or `hub`). |
| `auth.writes_need_encryption` | Only sessions over `SignAndEncrypt` may write. |
| `write_tags` of a user | The only tags and bridge points this user may write, by [pattern](#patterns). Nodes outside the gateway's namespace are then read-only for them. |

These rights apply to **writing variables and calling methods**, in all namespaces; everybody may
read. A client without the right gets `BadUserAccessDenied` for a write and `BadNotExecutable` for a
call at once, and sees it before in `UserAccessLevel` and `UserExecutable`. These refusals are not
in the audit. A change needs a restart of the server.

The writes and calls of a [script](scripting.md) are checked in the same way, with the rights of who called it.

**Methods of the gateway are not covered.** Bridge commands, Sparkplug `Rebirth()` and [method
bindings](nodesets.md#method-bindings) answer later than the call, and the OPC UA library checks no rights for
such methods. Every session that can connect may call them, whatever `writes`, `writes_need_encryption` and
`write_tags` say, and what they do then happens with the gateway's rights. `UserExecutable` shows the right the
session should have, so it can say `false` for a method that runs. Until the server can check this:

- set `auth.anonymous` to `false` when such methods exist, so that only users can call them;
- limit what they reach on a PLC with the `write_policy` of its connector, which counts for them too;
- leave out `commands` and method bindings nobody needs.

### Token scopes

<!-- config: token-scopes -->
```json
{
  "hub": {"auth": {"tokens": [
    {"name": "admin", "role": "admin", "token_env": "HUB_ADMIN_TOKEN"},
    {"name": "line1-hmi", "role": "operator", "token_env": "HUB_LINE1_TOKEN",
     "scopes": {"tags": ["Line1/*"], "connectors": ["line1-*"]}}
  ]}}
}
```

- `connectors`: connectors it may write to and whose methods it may call. Without the list: none.
- `tags`: tags it may write. Without the list: none.

A value written to a tag may go on to a PLC through a route or bridge. With `connectors` it gets
there only when that connector is in the list, else the write is refused at the connector (403
`out_of_scope` in the audit; the tag keeps the value). Without `connectors` the right to write the
tag is enough. Through the built-in connector `local`, tags count as tags.

Scopes limit writing, not reading. Only operator tokens have them, and such a token needs a name no
other token has.

## Settings in the PLC

The PLC should allow only what the gateway needs. Its own protection also holds when somebody
bypasses the gateway.

| Kind | In the PLC |
|---|---|
| all | A network segment for the PLCs, with a firewall that lets only the gateway through to the protocol's port. |
| `modbus` | Modbus has no login. Put the registers clients may write into a block of their own and copy them in the program after checking them. |
| `s7` | *Protection level* of the CPU; keep PUT/GET off on S7-1200/1500 when it is not needed, or use `s7plus`. Give clients a data block of their own. |
| `s7plus` | *Access level* of the CPU with passwords, and *Writable from HMI/OPC UA* off for tags that are only read. |
| `ads` | An ADS route only for the gateway, with a Windows user of its own. |
| `fins` | *FINS write protection via network* in the PLC settings, where the CPU has it, with the gateway's node as exception. |
| `melsec` | *Enable online change* in the Ethernet settings only when writes are needed; a remote password. |
| `keyence` | Host Link has no password: let only the gateway reach the upper link port. |
| `panasonic` | MEWTOCOL-COM is used without a password: let only the gateway reach the port. |
| `saia` | Ether-S-Bus is used without a password: let only the gateway reach UDP port 5050. |
| `cip` | *External Access* of each tag: `Read Only`, or `None`. The key switch in RUN does not stop writes to tags. |
| `pccc` | Data file protection (*Constant* or *Static*) in RSLogix 500 for files that are only read. |
| `bacnet` | A `write_priority` with a higher number (weaker) than the building's own logic uses; write `null` to give the value back. |
