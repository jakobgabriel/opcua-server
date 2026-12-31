# Methods

OPC UA methods are remote procedure calls: a client calls a method of an object with input
arguments and gets a StatusCode and output arguments back. opcua-server carries methods across
every protocol it speaks. This page describes each path end to end: what is called, the exact
message formats, timeouts, concurrency, and which status comes back when something goes wrong.

| # | Caller | Callee | Mechanism | Section |
|---|---|---|---|---|
| 1 | OPC UA client | this server (demo methods) | plain OPC UA `Call` | [Methods of the server](#1-methods-of-the-server) |
| 2 | HTTP client | any OPC UA server (incl. this one) | `POST /api/v1/connectors/{id}/call` | [REST](#2-rest) |
| 3 | WebSocket client | any OPC UA server | `/api/v1/ws`, op `call` | [WebSocket API](#3-websocket-api) |
| 4 | MQTT client | any OPC UA server | `opcua-to-mqtt`, `<topic>/$call` | [MQTT `$call`](#4-mqtt-call-opcua-to-mqtt) |
| 5 | WebSocket peer | any OPC UA server | `opcua-to-websocket`, `<topic>/$call` | [WebSocket `$call`](#5-websocket-call-opcua-to-websocket) |
| 6 | Sparkplug B host | any OPC UA server | `opcua-to-sparkplug`, command metrics | [Sparkplug command metrics](#6-sparkplug-command-metrics-opcua-to-sparkplug) |
| 7 | OPC UA client | an MQTT device | `mqtt-to-opcua` `commands` | [MQTT commands](#7-mqtt-commands-as-opc-ua-methods-mqtt-to-opcua) |
| 8 | OPC UA client | a WebSocket peer | `websocket-to-opcua` `commands` | [WebSocket commands](#8-websocket-commands-as-opc-ua-methods-websocket-to-opcua) |
| 9 | OPC UA client | a Sparkplug B edge node | `sparkplug-to-opcua` `Rebirth()` | [Rebirth](#9-rebirth-sparkplug-to-opcua) |

Paths 4 to 6 make OPC UA methods callable *from* another protocol (OPC UA is the callee). Paths 7
to 9 do the opposite: they create methods in this server's address space whose implementation is a
message to a device. These *gateway methods* run inside the server process; see
[Gateway methods](#gateway-methods).

The examples use the demo method `Add(a: Double, b: Double) -> sum: Double` on the object
`Demo` in namespace `urn:opcua-server:demo` (enable it with `demo.methods: true`).

## 1. Methods of the server

With `demo.methods: true` the server offers, below `Objects/Demo`:

| Method | NodeId | Inputs | Outputs |
|---|---|---|---|
| `Add` | `nsu=urn:opcua-server:demo;s=Add` | `a` Double, `b` Double | `sum` Double |
| `Echo` | `nsu=urn:opcua-server:demo;s=Echo` | `message` String | `echo` String |

```sh
cmake --build server/build --target example_call_method
./server/build/example_call_method opc.tcp://localhost:4840
# Add(2, 3) = 5
# Echo('hello opcua-server') = 'hello opcua-server'
```

Nodesets (from `nodeset_files` or uploaded through `/api/v1/nodesets`) bring their own methods.
Without code behind them they answer `BadNotImplemented`; a [method binding](nodesets.md#method-bindings)
implements one with a connector call, a connector write or tags, without a rebuild.

Every server also has `Scripting/ExecuteScript(Code, Arguments)`, which runs JavaScript with the rights of its
caller; see [Scripts](scripting.md).

## 2. REST

`POST /api/v1/connectors/{id}/call` calls a method on the OPC UA server of an `opcua` connector. The
built-in connector `local` is this server. Needs the `operator` role.

```sh
# the signature first (also lists the parent object)
curl -s "$HUB/api/v1/connectors/local/node?address=nsu=urn:opcua-server:demo;s=Add" -H "$AUTH"
# {"node_class":"Method","input_arguments":[{"name":"a","datatype":"Double",...},{"name":"b",...}],
#  "output_arguments":[{"name":"sum","datatype":"Double",...}], ...}

curl -s -X POST $HUB/api/v1/connectors/local/call -H "$AUTH" -H 'Content-Type: application/json' \
  -d '{"method": "nsu=urn:opcua-server:demo;s=Add", "args": {"a": 2, "b": 3.5}, "timeout_ms": 5000}'
# 200 {"outputs": {"sum": 5.5}, "output_list": [5.5], "status": "Good"}
```

| Field | Meaning |
|---|---|
| `method` | NodeId of the method (`ns=`, `nsu=`, `i=`/`s=`/`g=`/`b=`) |
| `object` | NodeId of the object to call it on; default: the method's parent (found by browsing) |
| `args` | Object by argument name, or a list by position; JSON values are converted to each argument's DataType (numbers, strings, booleans, `DateTime` as RFC 3339, `ByteString` as base64, arrays as lists) |
| `timeout_ms` | How long to wait for the server's answer (default 10000) |

| Outcome | HTTP | `code` |
|---|---|---|
| Good | 200 | (body as above) |
| Wrong count, unknown or missing names, structured argument | 422 | `invalid_arguments` |
| A value does not fit the argument's DataType (the response points to it) | 422 | `type_mismatch` |
| The server returned a Bad status (named in the response) | 502 | `method_failed` |
| The server refused access | 403 | `forbidden` |
| No answer within `timeout_ms` | 504 | `method_timeout` |
| Connector not running | 503 | `connector_unavailable` |

## 3. WebSocket API

The client WebSocket `/api/v1/ws` (token in `Authorization: Bearer` or `?access_token=`) carries
the same call as path 2 next to live tag values:

```json
→ {"op": "call", "id": 1, "connector": "local", "method": "nsu=urn:opcua-server:demo;s=Add",
   "args": [2, 3.5], "timeout_ms": 5000}
← {"type": "result", "id": 1, "ok": true, "outputs": {"sum": 5.5}, "output_list": [5.5], "status": "Good"}
← {"type": "error",  "id": 1, "code": "method_failed", "message": "... BadOutOfRange ..."}
```

Errors use the codes of the REST table. Calls need the `operator` role and run concurrently: answers
can arrive in any order, matched by `id`.

## 4. MQTT `$call` (`opcua-to-mqtt`)

An `opcua-to-mqtt` bridge makes the methods below its `roots` callable over MQTT. Nothing is
exposed unless `options.methods.allow` matches the method's browse path.

```json
{
  "id": "plant", "type": "opcua-to-mqtt",
  "source": {"connector": "local", "roots": ["nsu=urn:opcua-server:demo;s=Demo"]},
  "target": {"connector": "broker1", "prefix": "plant"},
  "options": {"methods": {"allow": ["Demo/Add"], "timeout_ms": 10000, "max_concurrent": 4}}
}
```

| Option | Default | Meaning |
|---|---|---|
| `methods.allow` | none | Browse-path globs (`*` matches across `/`) of methods to expose |
| `methods.timeout_ms` | 10000 | Wait for the OPC UA server's answer |
| `methods.max_concurrent` | 4 | Calls of one method in flight; more are refused with `BadTooManyOperations` |

**Topics** (with `prefix` `plant`, method browse path `Demo/Add`):

| Topic | Direction | Retained | Content |
|---|---|---|---|
| `plant/Demo/Add/$method` | bridge → | yes | `{"method": "<NodeId>", "description": "...", "inputs": [{"name", "datatype"}], "outputs": [...]}` |
| `plant/Demo/Add/$call` | → bridge | no | the request |
| `plant/Demo/Add/$call/result` | bridge → | no | the reply (MQTT 3.1.1, or v5 without a Response Topic) |
| Response Topic of the request | bridge → | no | the reply, with the request's Correlation Data (MQTT 5) |

**Request**: `{"id": <any JSON>, "args": {...} | [...]}`. `id` is echoed and may be omitted.

**Reply**: `{"id", "status", "outputs": {name: value}, "output_list": [values]}`; failed
calls also carry `"error"` with a message.

```sh
mosquitto_sub -t 'plant/Demo/Add/$call/result' &
mosquitto_pub -t 'plant/Demo/Add/$call' -m '{"id": 7, "args": [2, 3.5]}'
# {"id":7,"status":"Good","outputs":{"sum":5.5},"output_list":[5.5]}

# MQTT 5: answer on your own topic, matched by correlation data
mosquitto_pub -V mqttv5 -t 'plant/Demo/Add/$call' -m '{"args": {"a": 1, "b": 1}}' \
  -D publish response-topic 'clients/me/replies' -D publish correlation-data 'c1'
```

| `status` | When |
|---|---|
| `Good` | Called; `outputs` hold the results |
| `BadDecodingError` | The request is not a JSON object |
| `BadNotSupported` | The method is not allow-listed or no longer exists |
| `BadTooManyOperations` | `max_concurrent` calls of this method are already running |
| `BadArgumentsMissing` | `args` is neither an object nor a list, or arguments are missing or unknown |
| `BadTypeMismatch` | An argument does not convert to its DataType |
| `BadTimeout` | No answer within `timeout_ms` |
| `BadServerNotConnected` | The source connector is down |
| any other `Bad…` | Returned by the OPC UA server (e.g. `BadOutOfRange`, `BadUserAccessDenied`) |

## 5. WebSocket `$call` (`opcua-to-websocket`)

The same protocol over a `websocket` connector: topics are the `topic` field of JSON messages and
replies come as envelopes. The signature `<topic>/$method` is sent once when the bridge starts
(WebSocket has no retained messages, so peers connecting later read signatures with path 2).

```json
→ {"topic": "ws/Demo/Add/$call", "id": 5, "args": {"a": 2, "b": 3.5}}
← {"topic": "ws/Demo/Add/$call/result",
   "value": {"id": 5, "status": "Good", "outputs": {"sum": 5.5}, "output_list": [5.5]},
   "quality": "good", "timestamp": "2026-12-12T10:00:00.000Z"}
```

Statuses and options are those of path 4. With a server-mode connector, every connected peer
receives the result. Put a client-chosen `id` in the request to recognise your own replies.

## 6. Sparkplug command metrics (`opcua-to-sparkplug`)

Sparkplug B has no request/response, so each allow-listed method becomes a group of metrics on the
device (or node) that holds it. For `Demo/Add` at node level:

| Metric | Type | Writable | Meaning |
|---|---|---|---|
| `Methods/Demo/Add/In/a`, `.../In/b` | the argument's type | yes | Input arguments |
| `Methods/Demo/Add/CallId` | Int64 | yes | Correlation id chosen by the host |
| `Methods/Demo/Add/Execute` | Boolean | yes | Write `true` to call; back to `false` when done |
| `Methods/Demo/Add/Out/sum` | the argument's type | no | Output arguments of the last call |
| `Methods/Demo/Add/Status` | String | no | StatusCode name of the last call (`Good`, `Bad…`) |
| `Methods/Demo/Add/Busy` | Boolean | no | `true` while a call runs |

A call from a Sparkplug host, as one NCMD (DCMD for a device):

```
NCMD spBv1.0/GE/NCMD/E1
  Methods/Demo/Add/In/a = 2.0
  Methods/Demo/Add/In/b = 3.5
  Methods/Demo/Add/CallId = 42
  Methods/Demo/Add/Execute = true
NDATA  Busy = true, Execute = true                         (call started)
NDATA  Out/sum = 5.5, Status = "Good", CallId = 42,
       Execute = false, Busy = false                       (call finished)
```

- Metrics of one command are applied in order before `Execute` acts, so inputs and `Execute` can
  share a message.
- `In/*` keep their last value: repeated calls only need `Execute`.
- `Execute = true` while `Busy` is true sets `Status = BadTooManyOperations` and starts nothing.
- `Status` uses the names of path 4.
- The metric definitions appear in the NBIRTH/DBIRTH. A rescan that adds or removes methods
  republishes the BIRTH.
- Method metrics live next to the variables of the same device, as placed by `target.devices`.

## 7. MQTT commands as OPC UA methods (`mqtt-to-opcua`)

The reverse direction: `options.commands` of an `mqtt-to-opcua` bridge creates methods in this
server that OPC UA clients call, implemented by publishing to a device and (optionally) waiting
for its answer.

```json
{
  "id": "mixer", "type": "mqtt-to-opcua",
  "source": {"connector": "broker1", "topics": ["line1/state/#"]},
  "target": {"root": "MQTT"},
  "options": {
    "commands": [
      {"name": "Line1/Start",
       "description": "Start the line",
       "inputs": [{"name": "speed", "datatype": "double"}],
       "outputs": [{"name": "ok", "datatype": "bool"}],
       "request_topic": "cmd/start",
       "response_topic": "cmd/start/reply",
       "timeout_ms": 5000},
      {"name": "Line1/Stop", "request_topic": "cmd/stop"}
    ]
  }
}
```

- **Node ids.** Each command is a method
  `nsu=urn:opcua-server:hub;s=method:<root>/<name>` (here `method:MQTT/Line1/Start`) on the folder
  `s=folder:<root>/<folder of name>` (`folder:MQTT/Line1`).
- **Arguments.** `inputs`/`outputs` give names and tag datatypes (`bool`, `int32`, `double`,
  `string`, `json`, arrays as `double[]`, ...).
- **Request.** A call publishes to `request_topic`, retain off:
  `{"id": <n>, "args": {"speed": 120.0}}`, where `<n>` is unique per call.
- **With a `response_topic`.** The call waits for `{"id": <n>, "status": "Good", "outputs": {...}}`
  (`outputs` may also be a list in output order, and `status` defaults to `Good`).
  - Replies with another `id` are ignored, so many calls can be in flight at once.
  - A `Bad…` status reaches the OPC UA client as is.
  - Without a matching reply within `timeout_ms` (default 10000), the call returns `BadTimeout`.
- **Without a `response_topic`.** The call returns Good once the broker has the request.
- **Broker down.** When the connector cannot publish the request, the call returns `BadNotConnected`.

A device implementation, in a few lines of shell:

```sh
mosquitto_sub -t cmd/start | while read -r req; do
  id=$(echo "$req" | jq '.id')
  mosquitto_pub -t cmd/start/reply -m "{\"id\": $id, \"status\": \"Good\", \"outputs\": {\"ok\": true}}"
done
```

## 8. WebSocket commands as OPC UA methods (`websocket-to-opcua`)

Identical to path 7, with the WebSocket connector's channels as topics. The root folder defaults
to `WebSocket`. The request goes to the peer(s) as `{"topic": "<request_topic>", "id", "args"}`, and
the peer answers with `{"topic": "<response_topic>", "id", "status", "outputs"}`:

```json
← {"topic": "cmd/start", "id": 3, "args": {"speed": 3.0}}
→ {"topic": "cmd/start/reply", "id": 3, "status": "Good", "outputs": {"ok": true}}
```

## 9. Rebirth (`sparkplug-to-opcua`)

Every edge node and device object the bridge creates has a method `Rebirth()` without arguments
(`method:<root>/<group>/<node>[/<device>]/Rebirth`). It sends an NCMD with
`Node Control/Rebirth = true` to the edge node (for a device: the device's edge node) and returns
Good when the command is published. The new BIRTH arrives as usual and refreshes the nodes.

## Gateway methods

Methods of paths 7 to 9 are implemented by the gateway inside the server process:

- They are registered as asynchronous methods (open62541 `UA_Server_setMethodNodeAsync`). The
  server thread never blocks on a device: the call is handed to the gateway thread, which sends
  the request and completes the call when the answer (or the timeout) arrives.
- `hub.method_timeout_ms` (default 15000) is the server's upper bound for any asynchronous call;
  a command's own `timeout_ms` should be lower.
- The methods exist while their bridge runs. Deleting or stopping the bridge removes them.
- Access: every session that can connect may call them. The rights in `auth.writes` and `write_tags` do not
  count for asynchronous methods; see [OPC UA write rights](plc-writes.md#opc-ua-write-rights) for what to do
  about it.

## Events

Events travel with methods on the same bridges (`options.events`): `opcua-to-mqtt` and
`opcua-to-websocket` publish them to `<prefix>/<notifier>/$events`; `opcua-to-sparkplug` sends them
as String metrics `Events/<notifier>` of the device `options.events.device` (default `Events`). See
[bridges.md](bridges.md#methods-and-events).
