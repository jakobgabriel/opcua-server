# Spec Delta

## Purpose

Lets the hub implement methods on the local server. The hub is only an OPC UA client, so methods it creates
have no implementation in the server. This capability hands their calls to the hub and returns the hub's
result to the calling client.

## ADDED Requirements

### Requirement: Hub method nodes
The hub session SHALL be able to add Method nodes with `InputArguments`/`OutputArguments` properties under objects in `urn:opcua-server:hub`. The server SHALL treat every such method as hub-implemented: a call SHALL be held asynchronously and offered to the hub, and SHALL NOT block other server work.

#### Scenario: Hub creates a method
- **WHEN** the hub adds method `Start` with one Double input under `Hub/Line1/Mixer`
- **THEN** OPC UA clients browse it with its arguments and may call it

### Requirement: Calls are delivered to the hub as events
For each pending call the server SHALL emit an event of type `HubMethodCallEventType` on `Hub/_Calls` with fields `CallId`, `ObjectId`, `MethodId`, `InputArguments` and `SessionUser`. The hub SHALL complete the call with method `Hub/_Calls/Complete(CallId, StatusCode, OutputArguments)`, callable only by the hub session.

#### Scenario: Round trip
- **WHEN** a client calls `Hub/Line1/Mixer/Start(120)` and the hub completes call `CallId` with Good and no outputs
- **THEN** the client's Call returns Good

### Requirement: Calls without an answer time out
A pending call SHALL be answered with `BadTimeout` after `hub.method_timeout_ms` (default 15000), and with `BadServerNotConnected` immediately when no hub session is subscribed to `Hub/_Calls`. A completion for an unknown or expired `CallId` SHALL return `BadInvalidArgument`.

#### Scenario: Hub offline
- **WHEN** a client calls a hub method while the hub is disconnected
- **THEN** the call returns `BadServerNotConnected` without waiting
