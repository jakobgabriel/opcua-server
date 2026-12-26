# Security

## Defaults

The shipped `config/default.json` enables **anonymous** access with
`SecurityPolicy.None`. This is intended for the "30-second start-up" demo —
**do not run this on a network you don't trust.**

For anything beyond local experimentation use `config/secure.json` or
`opcua-server up --profile secure`.

## Endpoints and modes

`security.policies` decides which endpoints exist. Without `"None"` in the
list there is **no unencrypted endpoint** (GetEndpoints still answers over a
None channel, as OPC UA requires, but no session can be opened on it).
`security.modes` narrows further: `["SignAndEncrypt"]` drops the Sign-only
endpoints.

```json
{"security": {"policies": ["Basic256Sha256", "Aes256_Sha256_RsaPss"], "modes": ["SignAndEncrypt"]}}
```

The gateway's built-in `local` connector follows automatically: when there is
no None endpoint it connects with the strongest configured policy and an
in-memory client certificate that the server always accepts, so passwords
never cross an unencrypted channel.

## Server certificate

With a secure policy and no `security.cert_file` / `key_file`, the server
creates a self-signed certificate on first start (`security.auto_cert`) and
reuses it afterwards:

- RSA 2048 (`key_size` 3072/4096), SHA-256, valid 10 years (`days`);
- `subjectAltName`: `URI:<endpoint.app_uri>` (required by OPC UA clients),
  `DNS:localhost`, `DNS:<hostname>`, `IP:127.0.0.1`, or your own `san` list;
- written to `/var/lib/opcua-server/pki/own/server.der` and `server.key.der`
  (mode 0600), so keep that directory on a volume.

Set `auto_cert.enabled: false` to require a provided certificate. Copy the
certificate to your clients' trust store, e.g. as PEM:

```bash
docker cp opcua-server-secure:/var/lib/opcua-server/pki/own/server.der .
openssl x509 -inform der -in server.der -out server.pem
```

## Client certificates

By default (`security.client_certificates: "accept_all"`) any client
application certificate opens a secure channel: encryption without client
authentication. To admit only known clients:

```json
{"security": {"policies": ["Basic256Sha256"], "client_certificates": "trust_list",
              "trust_list_dir": "/var/lib/opcua-server/pki/trusted"}}
```

Put client certificates (DER or PEM) into `trusted/`, CA certificates into
`issuer/` and CRLs into `crl/`. The directories are re-read on every check:
trusting a new client needs no restart. Untrusted clients are refused with
`BadSecurityChecksFailed`.

## PKI directory layout

```
/var/lib/opcua-server/pki/
├── own/           Server cert + key
├── trusted/       Client certs explicitly trusted
├── issuer/        Issuer certs (intermediate CAs)
└── crl/           Certificate revocation lists
```

Mount your own PKI in compose:

```yaml
volumes:
  - ./my-pki:/var/lib/opcua-server/pki
```

## Authentication

`auth.username_password` provides an in-memory user table. `auth.x509`
offers the X.509 user token; it is off by default and then not advertised at
all. Turn it on together with `client_certificates: "trust_list"`: the user
certificate is checked against the same trust list.

Keep passwords out of the file with `password_env`: the password is read from
that environment variable (a Kubernetes Secret, a Docker secret, the
orchestrator's environment):

```json
{"auth": {"anonymous": false, "username_password": [
  {"user": "operator", "password_env": "OPCUA_OPERATOR_PASSWORD"}
]}}
```

The server fails closed. When a variable named by `password_env` (or a
gateway `token_env`) is not set, or when the configuration cannot be loaded,
it exits with status 1. It never falls back to an empty password or to the
built-in anonymous defaults.

## Node management

OPC UA clients can ask a server to add or delete nodes (AddNodes,
DeleteNodes, AddReferences, DeleteReferences). The server allows this only
for users with `"role": "hub"`, and only inside the hub namespace
`urn:opcua-server:hub`. Every other session gets `BadUserAccessDenied`.

```json
"auth": {
  "anonymous": true,
  "username_password": [
    {"user": "hub", "password": "change-me", "role": "hub"}
  ]
}
```

The hub user's password travels inside the user identity token. Unless the
server has a secure policy (`Basic256Sha256` or better) that the token can be
encrypted with, the password crosses the network unprotected, so configure
one whenever a hub user exists, and let the hub connect with
`SignAndEncrypt`.

Variables the hub creates with `UserAccessLevel = CurrentRead` are read-only
for every other session (`BadUserAccessDenied` on write), while the hub can
still update them.

**Behaviour change.** Earlier versions let *any* authenticated session add
or delete nodes anywhere (the open62541 default). If you relied on that, set
`"auth": {"allow_node_management_all": true}`; the server logs a warning at
startup.

## Writes to PLCs

Limit what may be written to each PLC, see who wrote what and freeze all writes:
[Writing to PLCs safely](plc-writes.md). By default every OPC UA session that may connect can write
to writable tags and bridge points; `auth.writes`, `auth.writes_need_encryption` and `write_tags`
[limit that](plc-writes.md#opc-ua-write-rights).
