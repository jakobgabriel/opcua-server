# Proposal

## Why

Through the hub, an OPC UA server can be browsed, read, written and subscribed, but its methods, events and
history, and the details of a node (data type, access, method arguments), are only reachable with a native OPC UA
client. To use the full server from REST now, and to map it onto MQTT and Sparkplug later, the connector
contract needs these operations, and the `opcua` kind must implement them.

## What Changes

- New connector capabilities `call`, `events` and `history`. The `browse` capability gains node details, and each new capability has REST endpoints:
  - `POST /api/v1/connectors/{id}/call`: invoke a method, with arguments by name or by position, coerced to the declared argument types.
  - `GET /api/v1/connectors/{id}/events`: Server-Sent Events of OPC UA events from a node.
  - `GET /api/v1/connectors/{id}/history`: raw history of any historized node.
  - `GET /api/v1/connectors/{id}/node`: attributes of a node, and the input and output arguments of a method.
- Events are routable: the `opcua` address `events:<NodeId>` is a subscribe source whose values are event objects, so a route can put them in a `json` tag.
- The built-in `local` connector exposes everything the server offers: Demo methods (`Add`, `Echo`), periodic events, history, and nodes from loaded nodesets.
- A coverage table in the docs maps each server feature to the REST API.

## Capabilities

### New Capabilities
- `connectors/methods`: method calls through connectors (contract, REST endpoint, OPC UA implementation, argument coercion, errors).
- `connectors/events`: event subscriptions as SSE streams and as route sources.
- `connectors/history`: historical reads through connectors.
- `connectors/node-info`: node attribute and method-signature description.

### Modified Capabilities
<!-- none: the earlier change is not archived yet; these are additions -->

## Impact

- **Hub:** `connectors/base.py` (new optional operations and capabilities), `runtime.py`, `connectors/opcua.py`, `api/app.py`, and `values.Capability`.
- **Docs:** `docs/rest-api.md`, `docs/connectors.md`.
- **Tests:** new integration tests against the real server.
- **Bridges (`add-protocol-bridges`):** this change adds the operations they need to map methods and events onto MQTT and Sparkplug B.
