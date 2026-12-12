# Custom nodeset XML

Drop `nodeset2.xml` files into this directory and list them in
`config/*.json` under `"nodeset_files": [...]` to have the server load them
at startup.

```jsonc
{
  "nodeset_files": [
    "/var/lib/opcua-server/nodesets/DemoExtensions.NodeSet2.xml"
  ]
}
```

In compose, the host `nodesets/` directory is mounted read-only into the
container at `/var/lib/opcua-server/nodesets`.

Nodesets can also be uploaded while the server runs (`POST /api/v1/nodesets`),
and their methods implemented with method bindings; see
[docs/nodesets.md](../docs/nodesets.md).

## Requirements

- open62541 must be built with `UA_ENABLE_NODESETLOADER=ON` and linked
  against libxml2 — both are enabled in the shipped Dockerfile. The server's
  CMake run reports whether it found the loader (`UA_Server_loadNodeset -
  found`); without it the files are skipped with a log line.
- The XML must reference a valid Namespace0 baseline (the default build uses
  `UA_NAMESPACE_ZERO=FULL`).

An example file lives under `example/DemoExtensions.NodeSet2.xml`.
