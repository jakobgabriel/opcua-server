# Several values from one MQTT message

## Why

`mqtt-to-opcua` takes one value from a JSON message. Devices that send one object with many values, such as vehicles with VDA 5050, need one bridge per value today, and the broker sends overlapping subscriptions more than once. See `docs/mobile-robots.md`.

## What Changes

- A topic entry of `mqtt-to-opcua` gets `fields` (name to JSON pointer, with optional `unit`, `datatype`, `optional`) and `timestamp` (JSON pointer to the source time).
- The message is parsed once and gives one tag per field.

Not part of it: VDA 5050 itself (a module of its own later), lists as separate tags, writing single fields back.

## Impact

- Affected specs: mqtt-bridge-fields (new)
- Affected code: the `mqtt-to-opcua` bridge, schemas, OpenAPI, docs, fuzz corpus. Existing configs keep their meaning.
