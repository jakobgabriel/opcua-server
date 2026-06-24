# Information models & config-driven methods

## Loading information models (companion specs)

The server can hold any OPC UA information model — standard companion specs (OPC
UA for DI, IA, Machinery, PackML, …) or your own custom types — by listing their
`NodeSet2.xml` files under `nodeset_files` in the config.

Companion specs depend on each other (Machinery requires DI and IA; IA requires
DI). The loader (`server/src/ramp_nodeset_loader.c` + `ramp_nodeset_deps.c`)
parses each file's `<Models>/<RequiredModel>` header, builds a dependency graph,
and **loads them in topological order**. As a result:

- You may list files in **any order** — the server reorders them.
- A model whose namespace is already registered (or the UA base namespace) is
  treated as satisfied and skipped.
- A required model that is neither present nor already loaded is logged as a
  warning and loading continues best-effort.

On startup the log shows the resolved order, e.g.:

```
ramp_nodeset_loader: loaded model 'http://opcfoundation.org/UA/DI/' at ns=3
ramp_nodeset_loader: loaded model 'http://opcfoundation.org/UA/IA/' at ns=4
ramp_nodeset_loader: loaded model 'http://opcfoundation.org/UA/Machinery/' at ns=5
```

See `nodesets/companion/` for a fetch script and `config/companion-example.json`
for a runnable example that lists DI/IA/Machinery in scrambled order.

> Namespace indices are assigned in load order. Browse the server's namespace
> array (`Server/NamespaceArray`, or `GET /api/v1/nodes` from the REST gateway)
> to discover the index of a loaded model before addressing its nodes.

## Config-driven OPC UA methods

Real OPC UA methods can be declared in config — no recompile to add one. Each
method is backed by a built-in C action template and is added to the address
space under the `Demo` folder (namespace `ns=2`), so it is callable by **any** OPC
UA client and by the REST gateway (`POST /api/v1/nodes/{id}/call`).

```jsonc
"methods": [
  {"name": "Add", "type": "add", "description": "Returns a + b"},
  {"name": "Greet", "type": "echo", "data_type": "String"},
  {"name": "SetSetpoint", "type": "write_node", "target": "ns=3;i=2001", "data_type": "Double"},
  {"name": "ResetSetpoint", "type": "set_constant", "target": "ns=3;i=2001", "data_type": "Double", "value": 0.0}
]
```

### Templates

| `type` | inputs | output | behaviour |
|--------|--------|--------|-----------|
| `add` | `a`, `b` (Double) | `sum` (Double) | returns `a + b` |
| `echo` | `message` (`data_type`, default String) | `result` (same type) | returns the input unchanged |
| `write_node` | `value` (`data_type`) | `status` (String) | writes `value` to the `target` node |
| `set_constant` | _(none)_ | `status` (String) | writes the configured `value` to `target` |

Fields: `name` (required), `type` (required), `target` (NodeId string, for
`write_node`/`set_constant`), `data_type` (UA scalar type name), `value` (for
`set_constant`), `description`.

> `target` is a NodeId string like `ns=3;i=2001`. The namespace index of a loaded
> nodeset depends on load order — check the namespace array (see above) and set
> `target` accordingly.

### Calling

Over OPC UA (asyncua) — see `examples/asyncua_call_method.py`:

```python
demo = await client.nodes.objects.get_child([f"{ns}:Demo"])
add  = await demo.get_child(f"{ns}:Add")
print(await demo.call_method(add, ua.Variant(2.0, ua.VariantType.Double),
                                  ua.Variant(3.0, ua.VariantType.Double)))
```

Over REST:

```bash
curl -X POST localhost:8000/api/v1/nodes/ns=demo;s=Demo/call \
  -H 'X-API-Key: devkey' -H 'Content-Type: application/json' \
  -d '{"method":"ns=demo;s=Add","args":[{"value":2.0},{"value":3.0}]}'
```
