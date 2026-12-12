# Spec Delta

## Purpose

Publishes selected OPC UA variables (from a remote server or the local one) as Sparkplug B device
metrics, with the hub acting as a Sparkplug edge node for SCADA and UNS consumers.

## ADDED Requirements

### Requirement: Source selection and device grouping
The source SHALL use the same browse selection as `opcua-to-mqtt` (connector, `roots`, `max_depth`, `include`/`exclude`). `target.connector` SHALL be a `sparkplug` connector with role `edge` or `both`. `target.devices` SHALL map items to devices: either `per_root` (one device per root, named by the root's BrowseName), `per_folder` at a given depth, or an explicit list of `{device_id, include}` globs. Items matching no device SHALL become node-level metrics.

#### Scenario: One device per root
- **WHEN** roots are `Line1` and `Line2` folders with `devices: per_root`
- **THEN** devices `Line1` and `Line2` are born, each carrying its folder's variables as metrics

### Requirement: Metric definition in BIRTH
Each item SHALL be a metric named by its browse path below the device root (segments joined by `/`), with a stable alias assigned by the bridge, the Sparkplug datatype matching the OPC UA DataType (inverse of the sparkplug connector mapping; unsupported types such as structures SHALL be sent as String JSON with a warning), and properties `engUnit`, `engLow`/`engHigh`, `description` and `readOnly` taken from the node's EngineeringUnits, EURange, Description and AccessLevel.

#### Scenario: Typed metric
- **WHEN** an OPC UA Float variable `Temp` with EngineeringUnits `°C` is in device `Line1`
- **THEN** DBIRTH for `Line1` holds metric `Temp`, datatype Float, property `engUnit = "°C"` and an alias

#### Scenario: Aliases are stable
- **WHEN** the hub restarts and republishes DBIRTH
- **THEN** each metric keeps the alias it had before (aliases persist in the hub state)

### Requirement: Report by exception
After BIRTH the bridge SHALL publish DDATA (or NDATA) only for changed values, using aliases without names, batching changes that occur within `options.batch_ms` (default 100) into one message, with each metric's SourceTimestamp as its Sparkplug timestamp.

#### Scenario: Batched changes
- **WHEN** three metrics of device `Line1` change within 50 ms
- **THEN** one DDATA message with three metrics is published

### Requirement: OPC UA status mapped to Sparkplug quality
An OPC UA Bad status SHALL be sent with property `Quality = 0`, Uncertain with `Quality = 500`, Good with no Quality property (or 192 if it was previously non-good). When the source `opcua` connector is not `running`, the bridge SHALL publish DDEATH for all its devices and DBIRTH again when it recovers.

#### Scenario: Source server lost
- **WHEN** the remote OPC UA server behind connector `plc1` becomes unreachable
- **THEN** DDEATH is published for every device of the bridge, and DBIRTH follows when `plc1` is `running` again

### Requirement: Structure changes trigger rebirth
When rescanning adds or removes items of a device, the bridge SHALL publish a new DBIRTH for that device (DDEATH first if metrics were removed) so consumers always see a complete metric set.

#### Scenario: New variable
- **WHEN** a new variable appears under root `Line1`
- **THEN** a DBIRTH for `Line1` including the new metric is published

### Requirement: Commands to OPC UA
With write-back enabled, DCMD/NCMD metrics for allow-listed, writable items SHALL be written to the OPC UA node, converted to its DataType. Refused or failed writes SHALL be counted and logged; the resulting value (or unchanged value) SHALL reach Sparkplug through the normal DATA path. `Node Control/Rebirth` SHALL always be honoured.

#### Scenario: DCMD writes setpoint
- **WHEN** write-back allows `Line1/Setpoint` and a DCMD sets `Setpoint = 60`
- **THEN** the OPC UA node is written with 60 and a DDATA with the new value follows

#### Scenario: Not allow-listed
- **WHEN** a DCMD targets a metric not in the allow list
- **THEN** no OPC UA write happens and `writes_rejected` increases
