# Security

## Defaults

The shipped `config/default.json` enables **anonymous** access with
`SecurityPolicy.None`. This is intended for the "30-second start-up" demo —
**do not run this on a network you don't trust.**

For anything beyond local experimentation use `config/secure.json` or
`opcua-server up --profile secure`.

## Certificate auto-generation

When the configured `security.policies` list contains anything other than
`None` and `security.cert_file` is not set in the JSON, the container
entrypoint calls `generate-cert.sh` to mint a self-signed RSA-2048
certificate (10-year validity) with:

- `subjectAltName: URI=<endpoint.app_uri>` (required by OPC UA clients)
- `subjectAltName: DNS=localhost`, the container hostname, and `IP=127.0.0.1`

The generated files land in `/var/lib/opcua-server/pki/own/`:

```
server.der       server.pem
server.key.der   server.key.pem
```

Copy the PEM to your client trust store, e.g.:

```bash
docker cp opcua-server-secure:/var/lib/opcua-server/pki/own/server.pem ./server.pem
```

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
enables certificate-based identity tokens (clients authenticate with a
cert that lives in the `trusted/` directory).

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
