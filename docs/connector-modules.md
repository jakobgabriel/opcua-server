---
title: Connector modules
---

# Connector modules

Every PLC and device connector is a **module**: one directory with everything that belongs to it.
The rest of the server does not know its name. A module can be left out of a build, built from a
directory outside this repository, or moved to a repository of its own, without a change to the
server's code.

```text
server/
  api/                    the connector API: all a module sees of the server
    gw_module.h           GW_CONNECTOR_API, the version of this interface
    gw_conn.h             gw_conn_kind: what a connector implements; what it may call
    gw_bridge.h           gw_bridge_type: the same for its bridge into OPC UA
    gw_value.h gw_tag.h gw_err.h gw_loop.h gw_util.h
    testing/              the test harness and fuzzing helpers for modules
  connectors/<kind>/      one module
    connector.cmake       the manifest: sources, symbols, libraries, tests, fuzz targets
    kind.json             title, capabilities, address syntax, schema of its config
    bridge.json           the <kind>-to-opcua bridge: schema of source, target and options
    src/                  the protocol codec, the kind and the bridge
    tests/                unit tests, fuzz targets with seed inputs, the PLC emulator
  src/                    the core
```

| Module | Connects |
|---|---|
| `ads` | [Beckhoff TwinCAT](beckhoff-ads.md) |
| `bacnet` | [BACnet/IP](bacnet.md) |
| `cip` | [Allen-Bradley Logix](allen-bradley-cip.md) |
| `fins` | [Omron](omron-fins.md) |
| `keyence` | [Keyence KV](keyence-kv.md) |
| `melsec` | [Mitsubishi MELSEC](mitsubishi-melsec.md) |
| `modbus` | [Modbus TCP and RTU](connectors.md#modbus) |
| `panasonic` | [Panasonic FP](panasonic-fp.md) |
| `pccc` | [Allen-Bradley SLC 500, MicroLogix](allen-bradley-pccc.md) |
| `rest` | [HTTP/JSON APIs](connectors.md#rest) |
| `s7`, `s7plus` | [Siemens S7](siemens-s7.md) |
| `saia` | [Saia PCD](saia-pcd.md) |
| `unitronics` | [Unitronics](unitronics.md) |

`opcua`, `mqtt`, `sparkplug` and `websocket` are not modules. The edge fleet runs on the MQTT client
and Sparkplug, the WebSocket API and the `websocket` kind are one, and `opcua` includes the server's
own `local` connector. They are part of the core and in every build.

## Choosing the modules of a build

| CMake option | |
|---|---|
| `OPCUA_CONNECTORS` | The modules of `server/connectors` to build: `all` (default), `none`, or a list such as `s7;modbus` (commas work too) |
| `OPCUA_EXTRA_CONNECTORS` | Module directories outside the source tree, `;`-separated |

```bash
cmake -S server -B build -DOPCUA_CONNECTORS="s7;modbus" -DCMAKE_PREFIX_PATH=/opt/open62541

# the image: the same list as a build argument
docker build -t opcua-server:s7 --build-arg CONNECTORS=s7,modbus -f docker/Dockerfile .
```

A kind that was left out is not in the binary. `GET /api/v1/connector-kinds`, `/openapi.json` and the
config schema the server checks against do not have it, nor its bridge, nor an edge with it. A
configuration that uses it is refused at start:

```text
config error at /hub/connectors/0/kind: connector kind 'ads' is not in this build
```

The published images have all modules. The published schema `config/schema/opcua-server.schema.json`
describes them all too, so an editor may accept a kind that a reduced build refuses;
`opcua-server --validate <file>` asks the build itself.

## Moving a connector out of this repository

1. Copy `server/connectors/<kind>` into the new repository (`git subtree split` or `git filter-repo`
   keeps its history) and delete it here.
2. Build the server with `-DOPCUA_EXTRA_CONNECTORS=/path/to/<kind>`. For the image, check the
   repository out as `server/connectors/<kind>` before `docker build`, for example as a Git
   submodule: the build takes every directory there that has a manifest.
3. Run `python3 ci/connector_schemas.py` here: it takes the bridge out of the published schemas.
4. Things about a connector that stay in this repository and that you take out or move by hand: its
   docs page and the entry in `ci/connector_docs.py`, its scenario in `server/tests/test_e2e.c`, its
   bridge example in `examples/bridges`, and its parts of the robustness runs (`ci/chaos.sh`,
   `ci/plc_faults.py`). They test and describe the whole server with that connector. A scenario whose
   connector is not in the build is skipped.

The module's unit tests and fuzz targets move with it and run from the server's build directory
(`ctest`, `fuzz_<target>`).

What a separate connector is not: a plug-in loaded at run time. It is compiled into the server, so
there is one binary, and no code is loaded from disk next to a machine network.

## The rules, and what checks them

- A module includes its own headers, those in `server/api`, and system headers. Modules share no code
  with each other: `s7` and `s7plus` each have their own decoder for the S7 data types.
- The core includes no header of a module and does not name one. The build generates the list of
  modules from the manifests.
- Each module is compiled by itself, with only these directories on its include path, and calling
  something that `server/api` does not declare is an error.

| Check | Finds | CI |
|---|---|---|
| `python3 ci/connector_modules.py` | An include or a symbol name across the boundary, a source missing from a manifest | `build.yml` |
| `python3 ci/connector_modules.py <build dir>` | A compiled module that uses another module, or a function of the core that is not in `server/api`; two modules that define the same symbol | `robustness.yml` |
| `ci/connector_modules.sh` | Anything else that ties them together: builds and tests the server with no module, then with a module copied out of the tree and the example module | `robustness.yml` |
| `python3 ci/connector_schemas.py --check` | Published schemas that differ from the modules' `bridge.json` | `build.yml` |

## The version of the connector API

`GW_CONNECTOR_API` in `server/api/gw_module.h` is the version of the interface, now 1. A manifest names
the version its module was written for, and the build stops when the two differ. The number goes up
when a module would need changes: a function or field is removed or means something else. A new
optional field in `gw_conn_kind` or `gw_bridge_type`, or a new function, does not change it: fields
that a module does not set are zero.

To write a module, start from [Writing a connector](connectors.md#writing-a-connector-kind) and the
complete example in `examples/connector-memory`.
