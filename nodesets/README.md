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

## Requirements

- The server must be built with `UA_ENABLE_NODESETLOADER=ON` and linked
  against libxml2 — both are enabled in the shipped Dockerfile.
- The XML must reference a valid Namespace0 baseline (the default build uses
  `UA_NAMESPACE_ZERO=FULL`).

An example file lives under `example/DemoExtensions.NodeSet2.xml`.
