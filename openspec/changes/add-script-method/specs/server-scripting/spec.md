## Purpose

Lets OPC UA clients run JavaScript on the server for operations that would take many calls.

## ADDED Requirements

### Requirement: Script method

The server SHALL offer the method `ExecuteScript` on the object `Scripting` in `urn:opcua-server:hub` unless `scripts.enabled` is `false`. It SHALL run the script in `Code` with the JSON in `Arguments` as `args`, and return whether it succeeded, its result as JSON, its error with the line, and the lines it logged.

#### Scenario: A result
- **WHEN** a user runs `args.a.map(x => x * 2)` with the arguments `{"a":[1,2]}`
- **THEN** the call answers `Good` with `Ok` true and `Result` `[2,4]`

#### Scenario: An error in the script
- **WHEN** a script throws or cannot be parsed
- **THEN** the call answers `Good` with `Ok` false and the message and line in `Error`

### Requirement: Who may run scripts

The server SHALL let only signed-in sessions run scripts by default. `scripts.access` `anyone` SHALL include anonymous sessions, `scripts.users` SHALL limit scripts to the named users, and the gateway's own session SHALL be refused unless `scripts.allow_gateway` is set.

#### Scenario: An anonymous session
- **WHEN** an anonymous session calls the method with the default configuration
- **THEN** it gets `BadNotExecutable`, and `UserExecutable` of the method is false for it

### Requirement: Rights of the caller

Reads, writes and calls of a script SHALL be checked with the rights of the session that called the method. A write to a device SHALL pass the connector's write policy and be audited with the caller's name.

#### Scenario: A user with write_tags
- **WHEN** a user limited to `Line1/*` runs a script that writes `Line2/SP`
- **THEN** the write throws an error with the status `BadUserAccessDenied`

#### Scenario: Audit
- **WHEN** a script called by `alice` writes a bridge point
- **THEN** the audit names `alice` as the origin

### Requirement: Limits

The server SHALL stop a script that exceeds `scripts.max_time_ms` or `scripts.max_memory_kb`, and the script SHALL NOT be able to prevent it. It SHALL refuse calls with `BadResourceUnavailable` while scripts together have used more than `scripts.max_load_percent` of its time.

#### Scenario: An endless loop
- **WHEN** a script runs `try { while (true) {} } catch (e) {}`
- **THEN** it ends after `max_time_ms` with a `TimeoutError`, and the server goes on

#### Scenario: Many slow scripts
- **WHEN** clients keep calling scripts that use all their time
- **THEN** further calls answer `BadResourceUnavailable`, and other requests are served

### Requirement: Isolation

A script SHALL have no access to files, the network, processes or the configuration, and nothing SHALL remain of it after the call but the writes and calls it made.

#### Scenario: Nothing to reach
- **WHEN** a script uses `require`, `import`, `fetch` or `process`
- **THEN** it stops with an error
