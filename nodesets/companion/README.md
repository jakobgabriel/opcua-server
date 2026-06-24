# Companion-specification nodesets

Standard OPC UA companion specs (information models) are loaded the same way as
any custom nodeset — via the `nodeset_files` config key — but they depend on each
other. The server's loader (`server/src/ramp_nodeset_loader.c` +
`ramp_nodeset_deps.c`) parses each file's `<Models>/<RequiredModel>` header and
**loads them in dependency order**, so you can list them in any order (or list
only the leaf spec alongside its dependencies) and the server boots correctly.

## Fetching

The XML files are large and are **not** committed to git or baked into the Docker
image. Fetch them once:

```sh
./nodesets/companion/fetch-companion-specs.sh
```

This downloads, from the OPC Foundation `UA-Nodeset` repository:

| File | Model URI | Requires |
|------|-----------|----------|
| `Opc.Ua.Di.NodeSet2.xml` | `http://opcfoundation.org/UA/DI/` | UA base |
| `Opc.Ua.IA.NodeSet2.xml` | `http://opcfoundation.org/UA/IA/` | UA base, DI |
| `Opc.Ua.Machinery.NodeSet2.xml` | `http://opcfoundation.org/UA/Machinery/` | UA base, DI, IA |

## Using

`compose/docker-compose.yml` already mounts `nodesets/` into the container at
`/var/lib/opcua-ramp/nodesets`, so the fetched files appear under
`/var/lib/opcua-ramp/nodesets/companion/`. Reference them from your config — see
`config/companion-example.json`, which lists them **in scrambled order** to
demonstrate that the loader reorders them (load log shows DI, then IA, then
Machinery).

```jsonc
"nodeset_files": [
  "/var/lib/opcua-ramp/nodesets/companion/Opc.Ua.Machinery.NodeSet2.xml",
  "/var/lib/opcua-ramp/nodesets/companion/Opc.Ua.IA.NodeSet2.xml",
  "/var/lib/opcua-ramp/nodesets/companion/Opc.Ua.Di.NodeSet2.xml"
]
```
