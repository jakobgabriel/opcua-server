# Spec Delta

## Purpose

Lets clients invoke methods of systems behind connectors (first: OPC UA methods) over REST, with typed
arguments, so the bridges can later expose the same calls over MQTT and Sparkplug.

## ADDED Requirements

### Requirement: Call capability
A connector kind MAY declare capability `call` and implement `call(method, object, args)` returning the output values with their names. The hub SHALL expose it as `POST /api/v1/connectors/{id}/call` with body `{"method": <address>, "object": <address, optional>, "args": [..] | {..}}`, requiring the `operator` role, and SHALL answer 409 `capability_not_supported` for kinds without it.

#### Scenario: Call refused for a kind without methods
- **WHEN** a client posts to `/call` on an `mqtt` connector
- **THEN** the response is 409 with code `capability_not_supported`

#### Scenario: Viewer cannot call
- **WHEN** a token with role `viewer` posts to `/call`
- **THEN** the response is 403

### Requirement: OPC UA method calls
The `opcua` kind SHALL declare `call`. When `object` is omitted it SHALL use the node that references the method by `HasComponent`. It SHALL read the method's `InputArguments` and coerce each JSON argument to the declared data type and value rank; arguments MAY be given by position or by argument name. The response SHALL be `{"outputs": {<name>: value}, "output_list": [..], "status": "Good"}`.

#### Scenario: Add on the local server
- **WHEN** an operator posts `{"method": "nsu=urn:opcua-server:demo;s=Add", "args": {"a": 2, "b": "3.5"}}` to `/api/v1/connectors/local/call`
- **THEN** the response is 200 with `outputs.sum` equal to 5.5

#### Scenario: Positional string argument
- **WHEN** an operator calls `Echo` with `"args": ["hello"]`
- **THEN** the response's `output_list` is `["hello"]`

### Requirement: Method call errors
Arguments that do not fit the declared types, a wrong number of arguments or unknown argument names SHALL return 422 `type_mismatch` or `invalid_arguments`, with a JSON pointer to the argument. A Bad status from the server SHALL return 502 `method_failed` with the status name, except `BadUserAccessDenied`, which SHALL return 403 `forbidden`.

#### Scenario: Wrong argument type
- **WHEN** `Add` is called with `{"a": "x", "b": 1}`
- **THEN** the response is 422 with code `type_mismatch` and an error pointer `/args/a`

#### Scenario: Missing argument
- **WHEN** `Add` is called with `[1]`
- **THEN** the response is 422 with code `invalid_arguments`
