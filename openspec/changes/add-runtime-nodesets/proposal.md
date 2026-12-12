# Proposal

## Why

Information models (companion specifications, a machine builder's own model) arrive as NodeSet2
files. Until now they could only be listed in `nodeset_files` and loaded at startup, and the
methods they declare had no implementation: calling one answered `BadNotImplemented`. Adding a
model or giving a method behaviour meant a config change and a restart, or C code and a rebuild.

Worse, `nodeset_files` never loaded at all: `srv_nodeset_loader.c` tested
`UA_ENABLE_NODESETLOADER`, which open62541 does not export in its installed config header, so the
server always compiled the "built without the loader" branch and skipped every file, even in the
Docker image whose open62541 has the loader.

## What Changes

- Build: CMake detects `UA_Server_loadNodeset` in open62541 and defines
  `OPCUA_HAVE_NODESETLOADER`. `nodeset_files` load again; without the loader they are skipped
  with a log line.
- `/api/v1/nodesets`: upload NodeSet2 documents at runtime (JSON or a raw XML body), list them
  next to the config ones, show their namespaces, node count and methods, replace and delete them.
  - The document is scanned for its namespaces, node ids (`nsu=` form) and methods first; an
    upload whose nodes exist already is refused (409), so a nodeset owns its nodes and can be
    removed node by node.
  - The loader runs on the server thread; a document it rejects, or one it loads only partly,
    leaves no nodes behind (422).
  - With `hub.persist`, uploads are stored next to the state file and loaded again at startup.
- `/api/v1/method-bindings`: implement an existing method node (typically from a nodeset) with an
  action, without code:
  - `connector_call` — call a method through a connector and return its outputs;
  - `write` — write `{method, binding, inputs}` to a connector address;
  - `tags` — write the inputs to tags and answer with the values of other tags.
  The gateway marks the node asynchronous and answers calls on its own thread. Bindings read the
  method's argument names and types from the node, bind and unbind as nodesets come and go, and
  are persisted.
- Live stream events `nodeset`, `method_binding`, `method_call`.

## Impact

- New: `gw_nodesets.[ch]`, `gw_bindings.c`; `gw_ua` gains bind/unbind for nodes it did not create.
- OpenAPI: `NodesetIn`, `NodesetReplace`, `MethodBindingIn`, `MethodBindingAction` and the paths.
- State file: `nodesets` and `method_bindings` arrays (older files without them still load).
- Namespace URIs of a deleted nodeset stay registered until a restart (the namespace array only
  grows).
