# Nodesets and method bindings

Your own information models come into the address space as NodeSet2 XML
files: listed in `nodeset_files` and loaded at startup, or uploaded through the
API while the server runs. Neither needs a rebuild of the server. The methods
those files declare get an implementation through **method bindings**: a
connector call, a connector write or tags.

## Nodesets

### At startup

```jsonc
{
  "nodeset_files": ["/var/lib/opcua-server/nodesets/MyModel.NodeSet2.xml"]
}
```

The files load in the order listed, before the server starts. They show up in
`GET /api/v1/nodesets` with `origin: "config"`, and the API cannot delete or
replace them: change the config file instead.

### At runtime

```sh
# the XML itself as the body ...
curl -s -X POST "$HUB/api/v1/nodesets?id=machine&description=Line%201%20model" -H "$AUTH" \
  -H 'Content-Type: application/xml' --data-binary @Machine.NodeSet2.xml

# ... or as JSON
curl -s -X POST $HUB/api/v1/nodesets -H "$AUTH" -H 'Content-Type: application/json' \
  -d "$(jq -n --rawfile xml Machine.NodeSet2.xml '{id: "machine", xml: $xml}')"
# 201 {"id": "machine", "origin": "api", "status": "loaded",
#      "namespaces": ["urn:example:machine"], "node_count": 42, "method_count": 2,
#      "methods": [{"node_id": "nsu=urn:example:machine;i=7001", "browse_name": "Start",
#                   "display_name": "Start", "parent": "nsu=urn:example:machine;i=5001", "binding": null}, ...]}

curl -s $HUB/api/v1/nodesets -H "$AUTH"                     # list; "supported": false without the loader
curl -s "$HUB/api/v1/nodesets/machine?nodes=true" -H "$AUTH" # detail with every node id
curl -s $HUB/api/v1/nodesets/machine/xml -H "$AUTH"          # the stored document
curl -s -X PUT "$HUB/api/v1/nodesets/machine" -H "$AUTH" \
  -H 'Content-Type: application/xml' --data-binary @Machine-v2.NodeSet2.xml  # replace
curl -s -X DELETE $HUB/api/v1/nodesets/machine -H "$AUTH"    # 204, its nodes are removed
```

Reading needs the `viewer` role, everything else `admin`.

What the server does with an upload:

- It scans the document for its namespaces, the NodeIds of its nodes and its
  methods. Node ids are reported as `nsu=<namespace uri>;…`, so they do not
  depend on the namespace index the server assigns.
- If any of its nodes exists already, the upload is refused (`409 node_exists`,
  naming the nodeset that owns the node). A nodeset therefore owns all of its
  nodes and can be removed again node by node.
- The file is loaded with open62541's nodeset loader on the server thread.
  When the loader rejects it, or does not create every node, the nodes it did
  create are removed and the upload fails with `422 load_failed`. A model that
  builds on others (DI, Machinery, a companion specification) loads only after
  them: upload them in dependency order.
- With `hub.persist`, uploads are stored next to the state file
  (`<state dir>/nodesets/<id>.xml`) and loaded again after a restart, before
  the method bindings are restored. Without it, they last until the process
  ends.

`PUT` removes the nodes of the current document and loads the new one; if the
new one fails, the old one is loaded again. `DELETE` removes the nodes. The
namespace URIs stay registered (the namespace array only grows) until the
server restarts; uploading the same model again reuses them.

Custom structured data types a nodeset declares are registered with the
server when it loads and stay registered until a restart.

### Building the loader in

The loader is part of open62541 when it is built with
`-DUA_ENABLE_NODESETLOADER=ON` (and libxml2), as in the Dockerfile. The server
detects it at configure time (`OPCUA_HAVE_NODESETLOADER` in the CMake output);
without it `nodeset_files` are skipped with a log line, uploads answer
`501 not_supported` and `GET /api/v1/nodesets` reports `"supported": false`.

## Method bindings

A method declared in a nodeset has no code behind it: calling it answers
`BadNotImplemented` (or `BadInternalError`). A binding gives it one. The
gateway takes over the method node (it becomes asynchronous) and runs one
action per call on its own thread. The OPC UA client sees an ordinary method
with the nodeset's arguments.

```sh
curl -s -X POST $HUB/api/v1/method-bindings -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "id": "start-line",
  "method": "nsu=urn:example:machine;i=7001",
  "description": "Start runs the PLC routine",
  "action": {"type": "connector_call", "connector": "plc", "method": "ns=3;s=Line1.Start"}}'
# 201 {..., "state": "bound", "method_name": "Start",
#      "inputs": [{"name": "speed", "datatype": "double"}], "outputs": [{"name": "ok", "datatype": "bool"}],
#      "calls": 0, "failures": 0, "last_call": null, "last_error": null}
```

| `action.type` | Fields | On a call |
|---|---|---|
| `connector_call` | `connector`, `method`, optional `object`, `args` (`list` or `object`), `timeout_ms` | calls the method through the connector (an `opcua` connector, including the built-in `local`); the outputs come from its `output_list`, from its `outputs` by name, or from the whole result for a method with one output |
| `write` | `connector`, `address`, optional `options` | writes `{"method": "<browse name>", "binding": "<id>", "inputs": {"<name>": value, ...}}` to the address (an MQTT topic, a WebSocket topic, a REST path, ...) and answers `Good`; outputs stay empty |
| `tags` | `inputs` (tag names by input position, `null` skips one), `outputs` (tag names by output position) | writes the inputs to the tags (routes and bridges carry them on from there) and answers with the current values of the output tags |

Every session that can connect may call a bound method, whatever `auth.writes` says; see
[OPC UA write rights](plc-writes.md#opc-ua-write-rights).

The `method` is a NodeId: `nsu=<uri>;i=…` is stable across restarts,
`ns=<index>;i=…` also works. Each method takes one binding, and methods of the
gateway's own namespace (bridge commands, hub methods) cannot be bound.

Output arguments must have a built-in scalar type the gateway can produce
(Boolean, the integer and float types, String, DateTime, Guid, ByteString, or
arrays of them). A binding for a method with other output types reports
`state: "error"`.

### States

| `state` | Meaning |
|---|---|
| `bound` | the method runs the action |
| `unbound` | the method node does not exist (yet); the binding binds as soon as a nodeset brings it |
| `disabled` | `enabled: false` |
| `error` | the node is not a method, has unsupported output types, or `tags` names a different number of outputs; see `error` |

Bindings can be created before their nodeset is uploaded, and survive the
nodeset being deleted and uploaded again. With `hub.persist` they are kept
across restarts. Failed calls count in `failures` and keep the last message in
`last_error`; connector failures map to `BadCommunicationError`, timeouts to
`BadTimeout`, a `Bad…` status in a call result is passed on. The live stream
(`/api/v1/stream`) carries `nodeset`, `method_binding` and `method_call` events.

### Example: a nodeset method that publishes to MQTT

```sh
curl -s -X POST $HUB/api/v1/method-bindings -H "$AUTH" -H 'Content-Type: application/json' -d '{
  "id": "line1-recipe", "method": "nsu=urn:example:machine;i=7002",
  "action": {"type": "write", "connector": "broker1", "address": "plant/line1/commands/recipe"}}'
```

An OPC UA client calling `LoadRecipe("PVC-12", 3)` publishes
`{"method":"LoadRecipe","binding":"line1-recipe","inputs":{"name":"PVC-12","slot":3}}`
on `plant/line1/commands/recipe` and gets `Good` back.

## What still needs a restart

- Nodesets in `nodeset_files` (they are part of the config).
- Removing a namespace URI from the server's namespace array.
- Changes to the server's own settings (endpoints, security, demo nodes).

Tags, connectors, routes, bridges, uploaded nodesets and method bindings all
change at runtime through the API.
