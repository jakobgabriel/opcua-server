# Spec Delta

## Purpose

Maps OPC UA method calls onto MQTT and Sparkplug B in both directions, so that MQTT clients and SCADA hosts
can invoke OPC UA methods and OPC UA clients can trigger commands of MQTT and Sparkplug systems. Builds on
the `call` connector capability (`add-opcua-feature-parity`).

## ADDED Requirements

### Requirement: Methods are bridged only when allow-listed
A bridge SHALL expose no method unless its `methods.allow` list of browse-path globs matches the method. Each exposed method SHALL have a timeout (`methods.timeout_ms`, default 10000) and at most `methods.max_concurrent` (default 4) calls in flight; excess calls SHALL fail with status `BadTooManyOperations`. Arguments SHALL be validated against InputArguments before the OPC UA call.

#### Scenario: Not allow-listed
- **WHEN** an `opcua → mqtt` bridge has `methods.allow: ["Demo/Echo"]` and a request for `Demo/Add` arrives
- **THEN** no OPC UA call is made and the response has status `BadNotSupported`

### Requirement: MQTT request/response for OPC UA methods
In an `opcua → mqtt` bridge, an exposed method SHALL accept requests on `<prefix>/<method path>/$call` with payload `{"id": <any>, "args": [..] | {..}}`. The result `{"id", "status", "outputs", "output_list"}` SHALL go to the MQTT 5 Response Topic with the request's Correlation Data when present, otherwise to `<prefix>/<method path>/$call/result`. The signature SHALL be published retained on `<prefix>/<method path>/$method`.

#### Scenario: MQTT 5 request with response topic
- **WHEN** a client publishes `{"args": {"a": 2, "b": 3}}` to `ua/Demo/Add/$call` with Response Topic `app/replies/1` and Correlation Data `x1`
- **THEN** `{"status": "Good", "outputs": {"sum": 5.0}, ...}` is published to `app/replies/1` with Correlation Data `x1`

#### Scenario: MQTT 3.1.1 request
- **WHEN** a client publishes `{"id": 7, "args": [1, 2]}` to `ua/Demo/Add/$call` without a response topic
- **THEN** `{"id": 7, "status": "Good", ...}` is published to `ua/Demo/Add/$call/result`

### Requirement: Sparkplug command metrics for OPC UA methods
In an `opcua → sparkplug` bridge, each exposed method SHALL appear in DBIRTH as metrics `Methods/<name>/In/<arg>` (writable, argument type), `Methods/<name>/Execute` (Boolean, writable), `Methods/<name>/CallId` (Int64, writable), `Methods/<name>/Out/<arg>`, `Methods/<name>/Status` (String) and `Methods/<name>/Busy` (Boolean). A DCMD setting `Execute` true SHALL call the method with the `In` values from the same DCMD, or the last written ones.

#### Scenario: Call from a SCADA host
- **WHEN** a host sends a DCMD with `Methods/Add/In/a`=2, `Methods/Add/In/b`=3, `Methods/Add/CallId`=11, `Methods/Add/Execute`=true
- **THEN** a DDATA follows with `Methods/Add/Busy` true, then a DDATA with `Methods/Add/Out/sum`=5, `Methods/Add/Status`="Good", `Methods/Add/CallId`=11, `Methods/Add/Execute`=false and `Busy` false

#### Scenario: Execute while busy
- **WHEN** `Execute` is written while `Busy` is true
- **THEN** no second call is made and `Status` becomes `BadTooManyOperations` with the new `CallId`

### Requirement: OPC UA methods backed by MQTT and Sparkplug
`mqtt → opcua` and `sparkplug → opcua` bridges SHALL be able to create methods on the local server through hub methods (`server/hub-methods`). An `mqtt → opcua` bridge MAY declare `commands` (name, input arguments, request topic, optional response topic and timeout); a call publishes `{"id", "args"}` and returns the matching response or `BadTimeout`. A `sparkplug → opcua` bridge SHALL give each edge node and device object a `Rebirth()` method.

#### Scenario: Command with response
- **WHEN** an OPC UA client calls `Hub/Line1/Mixer/Start(speed=120)` defined as a command with request topic `line1/mixer/cmd/start` and response topic `line1/mixer/cmd/start/ack`
- **THEN** `{"id": <n>, "args": {"speed": 120}}` is published, and the call returns Good with the ack's outputs once `{"id": <n>, "status": "Good"}` arrives

#### Scenario: Rebirth from OPC UA
- **WHEN** an OPC UA client calls `Rebirth()` on the object of edge node `Plant1/Edge1`
- **THEN** the hub sends an NCMD with `Node Control/Rebirth` = true to that edge node
