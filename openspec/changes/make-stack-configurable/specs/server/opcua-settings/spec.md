# Spec Delta

## Purpose

Applies every OPC UA server setting the schema declares, and exposes the open62541 settings that
were hard-coded.

## ADDED Requirements

### Requirement: Listen addresses
The server SHALL listen on `endpoint.urls` when it is given, else on `opc.tcp://<endpoint.host>:<endpoint.port>`.
`endpoint.max_message_size`, `endpoint.max_chunks` and `endpoint.buffer_size` SHALL set the
transport limits.

#### Scenario: Loopback only
- **WHEN** `endpoint.host` is `127.0.0.1`
- **THEN** the port accepts connections on 127.0.0.1 and not on the host's other addresses

### Requirement: Security modes and client certificates
- **Modes.** `security.modes` SHALL limit the endpoints to the listed message security modes
  (`None`, `Sign`, `SignAndEncrypt`).
- **Client certificates.** With `security.client_certificates: "trust_list"`, client
  certificates SHALL be checked against `trust_list_dir`, `issuer_list_dir` and
  `revocation_list_dir`, and certificates not in them SHALL be rejected. With `"accept_all"` (the
  default), every certificate SHALL be accepted.

#### Scenario: Sign-and-encrypt only
- **WHEN** `security.modes` is `["SignAndEncrypt"]` with policy `Basic256Sha256`
- **THEN** GetEndpoints returns no endpoint with mode `Sign` or `None`

#### Scenario: Untrusted client rejected
- **WHEN** `client_certificates` is `trust_list` and a client connects with a certificate that is not in `trust_list_dir`
- **THEN** the secure channel is refused

### Requirement: No None endpoint unless listed
The server SHALL create endpoints of the None policy only when `security.policies` contains `"None"`, and SHALL still answer GetEndpoints over a None channel.

#### Scenario: Secure policies only
- **WHEN** `security.policies` is `["Basic256Sha256", "Aes128_Sha256_RsaOaep"]`
- **THEN** GetEndpoints returns two endpoints, none of them with the None policy

### Requirement: Local connector on a secure server
When the server has no None endpoint, the gateway's local connector SHALL connect with a configured secure policy and an in-memory client certificate that the server accepts even with `client_certificates: trust_list`.

#### Scenario: Gateway on an encrypted-only server
- **WHEN** the policies lack `"None"`, `client_certificates` is `trust_list` and the trust list is empty
- **THEN** the local connector reaches state `running`

### Requirement: X.509 user tokens
The Certificate user-token policy SHALL be offered only when `auth.x509` is true.

#### Scenario: Default
- **WHEN** `auth.x509` is absent
- **THEN** no endpoint offers a Certificate user-token policy

### Requirement: Certificate generation in the server
When a non-None policy is configured and `security.cert_file` is absent, the server SHALL use the
DER certificate and key in `security.auto_cert.dir`, generating them with
`security.auto_cert.{key_size, days, subject, san}` when they are missing. When
`security.auto_cert.enabled` is false, it SHALL stop with status 1 instead.

#### Scenario: First start, then restart
- **WHEN** the server starts with policy `Basic256Sha256`, no `cert_file` and an empty `auto_cert.dir`
- **THEN** it writes `server.der` and `server.key.der` there and opens secure endpoints, and after a restart it serves the same certificate

### Requirement: Server limits and identity
- **Limits.** Every key of `limits` SHALL set its open62541 counterpart:
  - sessions, secure channels and subscriptions;
  - timeouts;
  - operation limits;
  - interval and count ranges;
  - monitored-item, notification and queue limits.

  A missing key SHALL keep the library default.
- **Identity.** `build_info.{manufacturer_name, product_name, software_version, build_number}`
  SHALL set the server's BuildInfo.
- **Shutdown.** `shutdown_delay_ms` SHALL delay shutdown after the shutdown is announced.

#### Scenario: Short session timeout
- **WHEN** `limits.max_session_timeout_ms` is 10000 and a client requests 3600000
- **THEN** the revised session timeout is 10000

#### Scenario: Build info
- **WHEN** `build_info.manufacturer_name` is `ACME`
- **THEN** reading `Server/ServerStatus/BuildInfo/ManufacturerName` returns `ACME`

### Requirement: LDS registration
When `discovery.lds_url` is set, the server SHALL register with that discovery server after
start-up, re-register every `discovery.register_interval_ms` (default 600000), and log a failed
registration without stopping.

#### Scenario: LDS unreachable
- **WHEN** `lds_url` points at a closed port
- **THEN** the server keeps serving and logs the failed registration

### Requirement: Demo content and simulators
`demo.enabled: false` SHALL skip the `Demo` folder. A simulator SHALL support:
- **`folder`:** a `/`-separated path under Objects, default `Demo`, created when missing;
- **`node_id`:** a string identifier, default the name;
- **`datatype`:** `double`, `float`, `int16`, `int32`, `int64`, `uint16`, `uint32` or
  `boolean`;
- **`type`:** `sine`, `ramp`, `counter`, `random`, `constant`, `square` or `triangle`.

There SHALL be no fixed limit on the number of simulators.

#### Scenario: Plant simulator without demo content
- **WHEN** `demo.enabled` is false and a simulator `{"name": "Temp", "folder": "Plant/Line1", "datatype": "float", "type": "sine"}` is configured
- **THEN** `Objects/Plant/Line1/Temp` exists with data type Float and changes over time, and `Objects/Demo` does not exist

### Requirement: Log format
`log.format: "json"` SHALL make the server and the gateway write one JSON object per line, with
`ts`, `level`, `source` and `msg`. `"text"` (the default) SHALL keep the current format.

#### Scenario: JSON logs
- **WHEN** `log.format` is `json`
- **THEN** every line the server writes to stderr after loading the configuration parses as a JSON object with a `msg` field
