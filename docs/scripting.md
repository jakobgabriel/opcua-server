# Scripts

Every server has the method `ExecuteScript`. It runs a piece of JavaScript inside the server, which can read and
write any variable, browse and call methods. A client does in one call what would otherwise take many: read twenty
values and calculate with them, check conditions before a write, set up a recipe, search the address space.

```js
// Raise the setpoint in steps, but only while the machine runs and is not too hot
const sp = opc.tag('Line1/SpeedSP');
if (opc.read(opc.tag('Line1/State')) !== 'RUNNING') throw new Error('the line does not run');
if (opc.read(opc.tag('Line1/Temp')) > args.maxTemp) return { changed: false, speed: opc.read(sp) };
const speed = Math.min(opc.read(sp) + args.step, args.maxSpeed);
opc.write(sp, speed);
return { changed: true, speed };
```

Called with the arguments `{"step": 5, "maxSpeed": 120, "maxTemp": 80}` the result is `{"changed":true,"speed":105}`.

## The method

`ExecuteScript` has the NodeId `nsu=urn:opcua-server:hub;s=scripting:ExecuteScript` and belongs to the object
`Objects/Scripting` (`nsu=urn:opcua-server:hub;s=scripting:Scripting`).

| Input | Type | Meaning |
|---|---|---|
| `Code` | String | The script |
| `Arguments` | String | JSON the script reads as `args`; may be empty |

| Output | Type | Meaning |
|---|---|---|
| `Ok` | Boolean | `false`: the script stopped with an error |
| `Result` | String | The result as JSON; empty: none |
| `Error` | String | Why the script stopped, with the line |
| `Log` | String[] | What it wrote with `log()`, also up to an error |

The result is what the script gives back with `return`, or else the value of its last expression: `6 * 7` alone
gives `42`.

An error in a script is not an error of the call: the call answers `Good` with `Ok` = `false`. The call itself
fails with

| Status | Reason |
|---|---|
| `BadNotExecutable` | This session may not run scripts |
| `BadResourceUnavailable` | Scripts used up their [share of the server's time](#limits); try again a little later |
| `BadRequestTooLarge` | `Code` or `Arguments` is longer than `max_source_bytes` |
| `BadMethodInvalid`, `BadNodeIdUnknown` | Scripts are switched off |

With Python and [asyncua](https://github.com/FreeOpcUa/opcua-asyncio):

```python
import asyncio, json
from asyncua import Client, ua

async def main():
    client = Client("opc.tcp://localhost:4840")
    client.set_user("engineer")
    client.set_password("secret")
    async with client:
        ns = await client.get_namespace_index("urn:opcua-server:hub")
        node = lambda name: ua.NodeId.from_string(f"ns={ns};s=scripting:{name}")
        ok, result, error, log = await client.get_node(node("Scripting")).call_method(
            node("ExecuteScript"), "args.values.reduce((a, b) => a + b, 0)", json.dumps({"values": [1, 2, 3]}))
        print(json.loads(result) if ok else error)  # 6

asyncio.run(main())
```

Every other OPC UA client works too, for example OPC UA Studio: open the method below `Scripting` and call it.

## Who may run scripts

Signed-in users: with a password or a certificate. Anonymous sessions are refused, and see that in
`UserExecutable`. The demo configuration has no users, so add one to try it:

<!-- config: scripts-user -->
```json
{
  "auth": {
    "anonymous": true,
    "username_password": [{"user": "engineer", "password_env": "PW_ENGINEER"}]
  }
}
```

**A script may do exactly what its caller may do.** Each read, write and call in it is checked as if the client had
sent it: `auth.writes`, `write_tags` and access levels count, and a write to a device passes the connector's
[write policy](plc-writes.md) and shows up in the audit with the name of the caller. A script cannot reach files,
the network, other processes or the server's configuration.

| Key of `scripts` | Default | Meaning |
|---|---|---|
| `enabled` | `true` | `false`: the method does not exist |
| `access` | `authenticated` | `anyone`: anonymous sessions may run scripts too |
| `users` | `[]` | Only these users may run scripts. Empty: everyone `access` allows. A certificate counts with its subject |
| `allow_gateway` | `false` | `true`: scripts may also come through the gateway's own session, from the REST API, the WebSocket API and bridges that call methods through the connector `local`. They then have the rights of the gateway, not of the person who called |
| `max_time_ms` | `100` | Time one script may take |
| `max_memory_kb` | `8192` | Memory one script may take |
| `max_load_percent` | `25` | Share of the server's time all scripts may take together |
| `max_source_bytes` | `65536` | Length of `Code`, and of `Arguments` |

<!-- config: scripts-limits -->
```json
{
  "scripts": {"users": ["engineer"], "max_time_ms": 500, "max_load_percent": 10}
}
```

Each run is a line in the server's log: who, how long, how many reads, writes and calls, and the error if there was
one. The text of the script is not logged.

## Limits

A script runs on the server's own thread: **while it runs, the server answers nobody else.** That makes it quick and
means that no other client changes a value between two lines of it. It is also why scripts are kept short:

- After `max_time_ms` a script is stopped with a `TimeoutError`, and with a `MemoryError` when it needs more than
  `max_memory_kb`. A script cannot catch either. Writes it made before stay made.
- All scripts together get `max_load_percent` of the server's time. A burst of about a second's share is allowed, then
  calls answer `BadResourceUnavailable` until time has passed.

There is no waiting inside a script. To wait for a device, let the client call again, or subscribe to the value.

As a guide, 1 million rounds of a simple loop take about 70 ms on a desktop processor.

## The object `opc`

A node is named by its NodeId as a text: `ns=2;s=line1/speed`, `i=2258`.

| Function | Gives |
|---|---|
| `opc.tag(name)` | The NodeId of a tag or bridge point of the gateway: `opc.tag('Line1/SpeedSP')` |
| `opc.namespace(uri)` | The index of a namespace. Use it rather than a fixed number, which can change |
| `opc.read(id)` | The value of a variable. Throws when its status is bad |
| `opc.readValue(id)` | `{value, status, timestamp}`, without throwing for a bad status |
| `opc.write(id, value)` | Writes, converted to the data type of the variable. Throws when that is refused or the value does not fit |
| `opc.browse(id)` | `[{nodeId, browseName, displayName, nodeClass}, …]`, the children of a node |
| `opc.call(objectId, methodId, ...args)` | Calls a method. Gives nothing, its one output, or an array of several |
| `opc.user` | The name of the caller, empty for an anonymous one |
| `log(...)`, `console.log(...)` | Writes a line to the output `Log`, 200 at most |

Errors have the OPC UA status as `status`:

```js
try {
  opc.write(opc.tag('Line1/SpeedSP'), 90);
} catch (e) {
  if (e.status === 'BadUserAccessDenied') return 'read only';
  throw e;
}
```

- A write to a point of a device answers when the gateway has taken the value, as for any client; the device
  gets it after the script. Reading the point again in the same script does not show whether the device took it.
- 64-bit integers beyond ±2<sup>53</sup> are texts, so no digit is lost. `opc.write` takes both.
- Times are texts in ISO 8601, UTC. ByteStrings are Base64.
- `opc.call` does not call the methods of OPC UA itself (namespace 0), `ExecuteScript`, and methods the gateway
  answers later: [bridge commands](methods.md#gateway-methods) and [method bindings](nodesets.md#method-bindings).
  They need the thread the script holds. For those, write the tag or bridge point that belongs to them.

## The language

The interpreter is part of this server (`server/src/js`), written for it and without foreign code. It speaks a
useful part of today's JavaScript, always in strict mode:

| | |
|---|---|
| Statements | `let`, `const`, `var`, `function`, `if`, `for`, `for…of`, `for…in`, `while`, `do`, `switch`, `break` and `continue` with labels, `try`/`catch`/`finally`, `throw`, `return` |
| Expressions | arrow functions, closures, default and rest parameters, destructuring, spread, template texts, `?.`, `??`, `**`, all assignment operators |
| `Math`, `JSON` | complete for everyday use |
| Arrays | `map`, `filter`, `reduce`, `find`, `some`, `every`, `sort`, `flat`, `flatMap`, `slice`, `splice`, `includes`, `join` and the others; `Array.from`, `Array.of`, `Array.isArray` |
| Texts | `split`, `slice`, `replace`, `replaceAll`, `padStart`, `trim`, `includes`, `startsWith` and the others |
| Objects | `Object.keys`, `values`, `entries`, `assign`, `fromEntries`, `freeze`, `hasOwn` |
| Numbers | `Number`, `parseInt`, `parseFloat`, `toFixed`, `toPrecision` |
| Dates | `Date.now()`, `new Date(...)`, `Date.parse`, `toISOString` and the `getUTC…` functions; no local time |
| Errors | `Error`, `TypeError`, `RangeError`, `SyntaxError`, `ReferenceError` |

Not there: classes, `async` and promises, regular expressions, generators, getters and setters, `Map` and `Set`,
`BigInt`, modules and `import`, timers, `eval`. Using one of them is an error with the line.

Differences to a browser: positions in a text count characters, not UTF-16 units, so `'😀'.length` is 1; object
keys that look like numbers keep the order they were added in.
