# Spec Delta

## Purpose

Mirrors OPC UA variables to WebSocket channels and WebSocket channels into OPC UA nodes, with the
same rules as the MQTT bridges.

## ADDED Requirements

### Requirement: OPC UA to WebSocket
A bridge of type `opcua-to-websocket` SHALL select items like `opcua-to-mqtt` (connector, `roots`, `max_depth`, `include`/`exclude`) and send each change to the channel `target.name_template` (default `{prefix}/{path}`) of a `websocket` connector (`target.connector`), as the connector's outbound message. `$meta` messages SHALL be sent once per item and again to each new client in server mode.

#### Scenario: Demo variables over WebSocket
- **WHEN** an `opcua-to-websocket` bridge with prefix `ua` bridges the demo folder to a server-mode connector
- **THEN** a connected client receives `{"topic": "ua/Demo/Sine", "value": …}` messages

### Requirement: Write-back from WebSocket to OPC UA
With write-back enabled, an `opcua-to-websocket` bridge SHALL write messages on `<channel>/set` to allow-listed nodes and reply on `<channel>/set/result` with `{"ok", "status"}`, like `opcua-to-mqtt`.

#### Scenario: Setpoint over WebSocket
- **WHEN** a client sends `{"topic": "ua/Demo/Setpoint/set", "value": 42}` and the item is allow-listed
- **THEN** the node is written and `{"ok": true, "status": "Good"}` is sent on `ua/Demo/Setpoint/set/result`

### Requirement: WebSocket to OPC UA
A bridge of type `websocket-to-opcua` SHALL take `source.channels` filters on a `websocket` connector and create bridge-owned tags under `target.root` (default `WS`) like `mqtt-to-opcua`, with the same payload decoding, datatype inference, staleness, `commands` and write-back rules (write-back sends to the item's channel).

#### Scenario: Channel becomes a node
- **WHEN** a peer sends `{"topic": "line2/temp", "value": 21.5}` and the filter is `line2/#`
- **THEN** node `ns=<hub-ns>;s=WS/line2/temp` exists with DataType Double and value 21.5
