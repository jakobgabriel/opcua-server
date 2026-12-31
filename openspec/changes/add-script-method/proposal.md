# A method that runs JavaScript on the server

## Why

Operations that need several values, a condition and a write take many calls of a client, with other clients changing values in between. A method of its own for each needs C code and a rebuild. One method that runs a script covers them all.

## What Changes

- The object `Scripting` with the method `ExecuteScript(Code, Arguments) -> (Ok, Result, Error, Log)`, there by default.
- An own JavaScript interpreter in `server/src/js`: a useful part of the language, hard limits for time, memory and stack, no foreign code.
- The object `opc` for scripts: read, write, browse, call, tags, namespaces, the caller's name.
- Scripts have the rights of their caller. Anonymous sessions and the gateway's own session are refused by default.
- Config section `scripts`: on or off, who, limits.
- Docs: what `auth.writes` and `write_tags` do not cover, found on the way: asynchronous methods of the gateway.

Not part of it: classes, async functions, regular expressions, modules; scripts kept on the server, run on a schedule or behind a method binding; calling asynchronous methods from a script; a page for scripts in OPC UA Studio.

## Impact

- Affected specs: server-scripting (new)
- Affected code: `server/src/js`, `srv_script.c`, `srv_script_opc.c`, `srv_hub_access.c`, `gw_ua_writes.c`, config schema
