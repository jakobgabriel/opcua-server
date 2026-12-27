#!/usr/bin/env python3
"""Put the connector modules' bridge schemas into the published schema files.

    python3 ci/connector_schemas.py           write them
    python3 ci/connector_schemas.py --check   fail when a published file does not match the modules

A connector module (server/connectors/<kind>) owns the schema of its bridge: bridge.json. The two
published files, config/schema/opcua-server.schema.json (for editors and `--check-config`) and
server/schema/openapi.json, hold a copy of all of them, the list of bridge types and the kinds an
edge can run. The server puts its own together at start from the modules it was built with."""
import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
MODULES = ROOT / "server" / "connectors"
FILES = [ # path, where the definitions are, how references start, how the file is printed
    (ROOT / "config/schema/opcua-server.schema.json", ["$defs"], "#/$defs/", dict(indent=2, ensure_ascii=False)),
    (ROOT / "server/schema/openapi.json", ["components", "schemas"], "#/components/schemas/",
     dict(indent=1, ensure_ascii=True)),
]


def with_refs(node, ref):
    if isinstance(node, dict):
        return {k: v.replace("#/$defs/", ref, 1) if k == "$ref" and isinstance(v, str) else with_refs(v, ref)
                for k, v in node.items()}
    return [with_refs(v, ref) for v in node] if isinstance(node, list) else node


def clause_type(clause):
    return clause["if"]["properties"]["type"]["const"]


def put(doc, path, ref, bridges, gone):
    for key in path:
        doc = doc[key]
    bridge, edge = doc["bridge"], doc["edge_connector"]["properties"]["kind"]["enum"]
    types, clauses = bridge["properties"]["type"]["enum"], bridge["allOf"]
    core = [t for t in types if not gone(t)]
    types[:] = [t for t in types if t in core or t in bridges] + [t for t in bridges if t not in types]
    clauses[:] = [c for c in clauses if clause_type(c) in types]
    for t, (kind, props) in bridges.items():
        new = {"if": {"properties": {"type": {"const": t}}}, "then": {"properties": with_refs(props, ref)}}
        at = [i for i, c in enumerate(clauses) if clause_type(c) == t]
        if at:
            clauses[at[0]] = new
        else:
            clauses.append(new)
    kinds = [k for k, _ in bridges.values()]
    edge[:] = [k for k in edge if k in kinds] + [k for k in kinds if k not in edge]


def main():
    bridges = {}
    for f in sorted(MODULES.glob("*/bridge.json")):
        d = json.loads(f.read_text(encoding="utf-8"))
        bridges[d["type"]] = (f.parent.name, d["properties"])
    core = {"opcua-to-mqtt", "mqtt-to-opcua", "sparkplug-to-opcua", "opcua-to-sparkplug", "opcua-to-websocket",
            "websocket-to-opcua"}
    stale = 0
    for path, defs, ref, style in FILES:
        text = path.read_text(encoding="utf-8")
        doc = json.loads(text)
        put(doc, defs, ref, bridges, lambda t: t not in core)
        new = json.dumps(doc, **style) + "\n"
        if new == text:
            continue
        stale += 1
        if "--check" in sys.argv:
            print("connector_schemas: %s does not match server/connectors/*/bridge.json: "
                  "run python3 ci/connector_schemas.py" % path.relative_to(ROOT), file=sys.stderr)
        else:
            path.write_text(new, encoding="utf-8")
            print("connector_schemas: wrote %s" % path.relative_to(ROOT))
    if not stale:
        print("connector_schemas: %d bridge schemas, published files up to date" % len(bridges))
    return 1 if stale and "--check" in sys.argv else 0


if __name__ == "__main__":
    sys.exit(main())
