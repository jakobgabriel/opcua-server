# Spec Delta

## Purpose

Builds the server's effective configuration from layered sources, so a deployment can change any
single value without copying the whole file.

## ADDED Requirements

### Requirement: Layered sources
The server SHALL build its effective configuration by merging, in this order:
1. the files given with `--config` (repeatable, in order), else `$OPCUA_CONFIG`, else `/etc/opcua-server/config.json` when it exists;
2. every `*.json` file of the directory given with `--config-dir` or `$OPCUA_CONFIG_DIR`, in lexical order;
3. every environment variable named `OPCUA__<path>`, in name order;
4. every `--set <path>=<value>`, in command-line order.

A file that was named explicitly and cannot be read or parsed SHALL stop the server with status 1.

#### Scenario: Override directory
- **WHEN** the base file sets `endpoint.port` to 4840 and `conf.d/10-port.json` contains `{"endpoint": {"port": 4841}}`
- **THEN** the server listens on 4841 and keeps every other value of the base file

#### Scenario: Environment beats directory, command line beats environment
- **WHEN** `conf.d` sets `log.level` to `debug`, `OPCUA__log__level=warning` is set and `--set log.level=error` is given
- **THEN** the effective `log.level` is `error`

#### Scenario: Missing explicit file
- **WHEN** `--config /nope.json` is given and the file does not exist
- **THEN** the server exits with status 1

### Requirement: Merge semantics
Objects SHALL merge recursively, and a `null` value SHALL delete the key. Arrays whose elements
are all objects that share an identity key (`id`, else `name`, else `user`) SHALL merge by that
identity:
- matching elements merge;
- new elements are appended;
- an element with `"$delete": true` is removed.

Other arrays SHALL be replaced. `{"$replace": [...]}` SHALL replace any array.

#### Scenario: Add a connector in an override
- **WHEN** the base defines connector `a` and an override file defines connectors `[{"id": "b", ...}]`
- **THEN** the effective config has connectors `a` and `b`

#### Scenario: Delete and replace
- **WHEN** an override contains `{"hub": {"tags": [{"name": "T1", "$delete": true}]}}`
- **THEN** tag `T1` is absent from the effective config
- **WHEN** an override contains `{"security": {"policies": ["Basic256Sha256"]}}`
- **THEN** the policies are exactly `["Basic256Sha256"]`

### Requirement: Override paths and values
- **Separators.** An override path SHALL use `.` in `--set` and `__` in environment variable
  names.
- **Segments.** A segment SHALL address:
  - an object key, matched case-insensitively to an existing key, otherwise lowercased;
  - an array index, when numeric;
  - an element of an array of objects, by identity, created when missing.
- **Values.** A value that parses as JSON SHALL be used as that JSON value; any other value SHALL
  be used as a string.

#### Scenario: Connector by id from the environment
- **WHEN** `OPCUA__hub__connectors__broker1__config__broker_url=mqtt://b:1883` is set and connector `broker1` exists
- **THEN** only that connector's `broker_url` changes

#### Scenario: Typed values
- **WHEN** `--set endpoint.port=4842` and `--set demo.events=false` are given
- **THEN** `endpoint.port` is the number 4842 and `demo.events` is the boolean false

### Requirement: Interpolation
In every string of the merged document:
- `${NAME}` SHALL be replaced by the environment variable's value;
- `${NAME:-default}` SHALL be replaced by the default when the variable is unset or empty;
- `$${` SHALL produce a literal `${`.

A `${NAME}` whose variable is unset SHALL stop the server with status 1, naming the variable and
the JSON pointer.

#### Scenario: Broker URL from the environment
- **WHEN** a connector's `broker_url` is `"mqtt://${BROKER_HOST:-localhost}:1883"` and `BROKER_HOST=mq` is set
- **THEN** the effective `broker_url` is `mqtt://mq:1883`

#### Scenario: Unset variable
- **WHEN** a value is `"${NOT_SET}"`
- **THEN** the server exits with status 1 and the error names `NOT_SET`

### Requirement: Inspecting the effective configuration
- `--print-config` SHALL print the effective configuration as JSON, with secrets replaced by
  `"***"`, and exit.
- `--validate` SHALL validate the effective configuration built from the same sources.

#### Scenario: Print with masked secrets
- **WHEN** `--print-config` runs on a config with a user password
- **THEN** the output contains `"password": "***"` and not the password
