# Spec Delta

## ADDED Requirements

### Requirement: Edge mode
The server SHALL run in edge mode from a bootstrap file holding the edge id, the broker connection, the central part's public key and secret references, with one PLC connector, its source bridge and a Sparkplug edge connector. Its OPC UA server serves only the edge's own variables, for diagnosis on site; clients use the central part.

#### Scenario: Deployed from its bootstrap file
- **WHEN** an edge starts with a bootstrap file and no local config file
- **THEN** it connects to the broker, reports `waiting_for_config` on its status topic, and runs no PLC connector

### Requirement: Local config file
An edge SHALL keep the last config it applied in a local file, written atomically, and SHALL start from that file when it exists, without waiting for the broker or the central part.

#### Scenario: Restart while the central part is down
- **WHEN** an edge with a local config file restarts while the broker is unreachable
- **THEN** it connects to its PLC with that config and publishes its BIRTH and data once the broker returns

### Requirement: Applying a received config
An edge SHALL apply a config received on `uns/$edge/{edge_id}/config` only when it names this edge, has a version higher than the applied one, carries a valid signature from the central part's key, and passes schema, connector and bridge validation. It SHALL then apply the config without a restart, write the file, and report the applied version on `uns/$edge/{edge_id}/status`. A config that fails any check SHALL NOT be written or applied.

#### Scenario: A new tag table
- **WHEN** the edge receives version 43 adding a point, correctly signed
- **THEN** it writes the file, the PLC connection stays up, a DBIRTH with the new metric is published, and the status reports `applied: 43`

#### Scenario: A config that fails while applying
- **WHEN** applying version 44 fails (a connector or bridge cannot be built)
- **THEN** the edge restores version 43, does not write the file, and reports `state: "rejected"` with the reason

#### Scenario: A forged config
- **WHEN** the edge receives a config whose signature does not verify
- **THEN** it keeps running version 42 and reports `state: "rejected"` with the reason

#### Scenario: A replayed config
- **WHEN** the edge receives version 40 while it runs version 42
- **THEN** the config is ignored

### Requirement: Secrets stay at the edge
A config SHALL reference secrets by name (`${secret:name}`) and the edge SHALL resolve them from its bootstrap file; a config carrying a secret value in a field marked secret SHALL be rejected.

#### Scenario: A PLC password
- **WHEN** a config sets the connector's password to `${secret:plc_password}`
- **THEN** the edge connects with the value from its bootstrap file, and the password never appears on the broker
