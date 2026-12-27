#!/usr/bin/env python3
"""Keep connector modules separable (docs/development.md, "Connector modules").

    python3 ci/connector_modules.py                  check the sources
    python3 ci/connector_modules.py <build dir>...   also the symbols of the compiled modules

Sources: a module (server/connectors/<kind>) includes its own headers, those in server/api and
system headers, nothing else; the core (server/src, server/api) includes no module's header and names
no module's symbols; every module has a manifest, its schemas and lists all its sources.
Symbols: a module defines no symbol another module or the core defines, uses none of another module,
and calls only functions of the core that server/api declares."""
import json
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
SERVER = ROOT / "server"
API = SERVER / "api"
MODULES = SERVER / "connectors"
INCLUDE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.M)
problems = []


def bad(fmt, *args):
    problems.append(fmt % args)


def names(d):
    return {p.name for p in d.glob("*.h")}


def check_sources(mods):
    api, testing = names(API) | {"cJSON.h"}, names(API / "testing")
    headers = {m.name: names(m / "src") for m in mods}
    for m in mods:
        for f in sorted(m.rglob("*.[ch]")):
            ok = api | headers[m.name] | (testing if f.parent.name == "tests" else set())
            for inc in INCLUDE.findall(f.read_text()):
                if inc not in ok:
                    owner = [k for k, h in headers.items() if inc in h]
                    bad("%s includes %s: %s", f.relative_to(ROOT), inc,
                        "a header of the %s module" % owner[0] if owner else "not in server/api")
        text = (m / "connector.cmake").read_text() if (m / "connector.cmake").exists() else ""
        if not re.match(r"(\s*#.*\n)*\s*gw_connector\(%s\s" % re.escape(m.name), text):
            bad("%s: connector.cmake does not declare gw_connector(%s ...)", m.relative_to(ROOT), m.name)
        for f in sorted((m / "src").glob("*.c")):
            if "src/" + f.name not in text.split():
                bad("%s is not in connector.cmake", f.relative_to(ROOT))
        for name, key in (("kind.json", "id"), ("bridge.json", "type")):
            want = m.name if key == "id" else m.name + "-to-opcua"
            if (m / name).exists():
                have = json.loads((m / name).read_text()).get(key)
                if have != want:
                    bad("%s: %s is %r, not %r", (m / name).relative_to(ROOT), key, have, want)
            elif name == "kind.json" or "BRIDGE" in text.split():
                bad("%s is missing", (m / name).relative_to(ROOT))
    theirs = {h: k for k, hs in headers.items() for h in hs}
    symbol = re.compile(r"\bgw_(?:kind|module|res_kind)_(%s)\b" % "|".join(m.name for m in mods))
    for f in sorted([*(SERVER / "src").rglob("*.[ch]"), *API.rglob("*.h")]):
        text = f.read_text()
        for inc in INCLUDE.findall(text):
            if inc in theirs:
                bad("%s includes %s of the %s module", f.relative_to(ROOT), inc, theirs[inc])
        for k in set(symbol.findall(text)):
            bad("%s names a symbol of the %s module", f.relative_to(ROOT), k)


def symbols(objects):
    defined, used = {}, {}
    for o in objects:
        for line in subprocess.run(["nm", str(o)], capture_output=True, text=True, check=True).stdout.splitlines():
            if "__odr_asan" in line:  # made by the compiler in a sanitizer build
                continue
            p = line.split()
            if len(p) == 3 and p[1] in "TDRBCGSVW":
                defined.setdefault(p[2], o.name)
            elif len(p) == 2 and p[0] == "U":
                used.setdefault(p[1], o.name)
    return defined, used


def check_symbols(build):
    files = build / "CMakeFiles"
    # an older build leaves objects of files that are gone
    core = symbols(o for o in (files / "gw_core.dir").rglob("*.o")
                   if (SERVER / o.relative_to(files / "gw_core.dir")).with_suffix("").exists() or "/res_" in str(o))[0]
    core = {s: o for s, o in core.items() if not re.match(r"gw_res_(kind|bridge)_", s)}
    mods = {d.name[len("connector_"):-len(".dir")]: symbols(d.rglob("*.o")) for d in files.glob("connector_*.dir")}
    if not core or not mods:
        return bad("%s: no compiled server here", build)
    declared = "\n".join(p.read_text() for p in API.glob("*.h"))
    for name, (defined, used) in sorted(mods.items()):
        for s, o in sorted(defined.items()):
            if s in core:
                bad("%s: %s (%s) is a symbol of the core too", name, s, o)
            for other, (d, _) in mods.items():
                if other > name and s in d:
                    bad("%s and %s both define %s", name, other, s)
        for s, o in sorted(used.items()):
            for other, (d, _) in mods.items():
                if other != name and s in d and s not in defined:
                    bad("%s uses %s of the %s module (%s)", name, s, other, o)
            if s in core and not s.startswith("cJSON_") and not re.search(r"\b%s\b" % re.escape(s), declared):
                bad("%s uses %s, which server/api does not declare (%s)", name, s, o)
    print("connector_modules: %s: symbols of %d modules checked" % (build, len(mods)))


def main():
    mods = sorted(p for p in MODULES.iterdir() if p.is_dir())
    check_sources(mods)
    for b in sys.argv[1:]:
        check_symbols(pathlib.Path(b))
    for p in problems:
        print("connector_modules: " + p, file=sys.stderr)
    if not problems:
        print("connector_modules: %d modules, each on its own" % len(mods))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
