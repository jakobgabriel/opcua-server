#!/usr/bin/env python3
"""Keep modules small: no C source or header of the server (server/src, server/api, server/connectors) has more than 500 lines.

    python3 ci/module_size.py           fail on a file over the limit
    python3 ci/module_size.py --update  rewrite ci/module_size.allow to the files' sizes now

Files that were larger before the limit came in are listed in ci/module_size.allow with their
size then: they may shrink but not grow, and leave the list once they are split."""
import pathlib
import sys

LIMIT = 500
ROOT = pathlib.Path(__file__).resolve().parent.parent
ALLOW = ROOT / "ci" / "module_size.allow"


def sizes():
    out = {}
    for top in ("src", "api", "connectors"):
        for p in sorted((ROOT / "server" / top).rglob("*.[ch]")):
            if top == "connectors" and p.parent.name == "tests":
                continue
            with open(p, "rb") as f:
                out[p.relative_to(ROOT).as_posix()] = sum(1 for _ in f)
    return out


def allowed():
    out = {}
    if ALLOW.exists():
        for line in ALLOW.read_text().splitlines():
            line = line.split("#", 1)[0].split()
            if len(line) == 2:
                out[line[1]] = int(line[0])
    return out


def main():
    now, allow = sizes(), allowed()
    if "--update" in sys.argv:
        big = {f: n for f, n in now.items() if n > LIMIT and f in allow}
        ALLOW.write_text("# Files over the 500-line limit of ci/module_size.py, at most this many lines each.\n"
                         "# Split a file to take it off; never add one.\n" +
                         "".join("%5d %s\n" % (n, f) for f, n in sorted(big.items(), key=lambda x: -x[1])))
        return 0
    problems = []
    for f, n in now.items():
        cap = allow.get(f)
        if cap is None and n > LIMIT:
            problems.append("%s has %d lines, more than %d: split it into modules" % (f, n, LIMIT))
        elif cap is not None and n > max(cap, LIMIT):
            problems.append("%s grew to %d lines (allowed %d): split it rather than add to it" % (f, n, cap))
    for f, cap in allow.items():
        if f not in now or now[f] <= LIMIT:
            problems.append("%s is listed in ci/module_size.allow but %s: take it off the list" %
                            (f, "is gone" if f not in now else "has %d lines now" % now[f]))
        elif now[f] < cap:
            print("module_size: %s shrank to %d lines; lower its entry (python3 ci/module_size.py --update)" %
                  (f, now[f]))
    for p in problems:
        print("module_size: " + p, file=sys.stderr)
    if not problems:
        print("module_size: %d files, none over %d lines but %d listed ones" % (len(now), LIMIT, len(allow)))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
