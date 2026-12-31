# Design

## Context

The server has one thread for all sessions (open62541). The library passes the session to synchronous methods only: asynchronous ones run without it, and without the check of the caller's rights.

## Decisions

- **Synchronous.** The script runs on the server thread, because only there its reads, writes and calls can be made as the caller. The price is that nobody else is served meanwhile, so one script has 100 ms and all together 25 % of the time by default.
- **Own interpreter.** The project keeps to own code. It walks the syntax tree with resolved variable slots; a loop of a million rounds takes about 70 ms. All memory comes from one arena with a limit, freed at the end, so there is no garbage collector to get wrong. Errors unwind with `longjmp`; the errors for time and memory pass every `catch` and `finally`.
- **Rights.** Reads, writes and calls go through the access control with the caller's session. Writes to gateway nodes carry the caller as origin (`gw_ua_act_as`), so write policies and the audit see a client's write.
- **Text in, JSON out.** `Arguments` and `Result` are JSON in a String: every client can send and show it, and it needs no types in the address space.
- **Errors of a script are outputs, not a status.** Most clients drop the outputs of a call with a bad status, and with them the message and the line.
- **On by default, for signed-in users.** The user asked for it to be there by default. Anonymous sessions are refused because the default configuration lets anybody connect. The gateway's own session is refused because it would give its rights to whoever can call methods over REST or MQTT.

## Risks

- A script holds up the server for as long as it runs. Both limits apply, and each run is logged.
- A script that is stopped in the middle leaves its earlier writes. There are no transactions in OPC UA; the docs say so.
- Asynchronous methods of the gateway are open to every session that connects. The library offers no hook to change that; documented, with what to do about it.
