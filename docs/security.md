# Security

## Defaults

The shipped `config/default.json` enables **anonymous** access with
`SecurityPolicy.None`. This is intended for the "30-second ramp-up" demo —
**do not run this on a network you don't trust.**

For anything beyond local experimentation use `config/secure.json` or
`opcua-ramp up --profile secure`.

## Certificate auto-generation

When the configured `security.policies` list contains anything other than
`None` and `security.cert_file` is not set in the JSON, the container
entrypoint calls `generate-cert.sh` to mint a self-signed RSA-2048
certificate (10-year validity) with:

- `subjectAltName: URI=<endpoint.app_uri>` (required by OPC UA clients)
- `subjectAltName: DNS=localhost`, the container hostname, and `IP=127.0.0.1`

The generated files land in `/var/lib/opcua-ramp/pki/own/`:

```
server.der       server.pem
server.key.der   server.key.pem
```

Copy the PEM to your client trust store, e.g.:

```bash
docker cp opcua-ramp-secure:/var/lib/opcua-ramp/pki/own/server.pem ./server.pem
```

## PKI directory layout

```
/var/lib/opcua-ramp/pki/
├── own/           Server cert + key
├── trusted/       Client certs explicitly trusted
├── issuer/        Issuer certs (intermediate CAs)
└── crl/           Certificate revocation lists
```

Mount your own PKI in compose:

```yaml
volumes:
  - ./my-pki:/var/lib/opcua-ramp/pki
```

## Authentication

`auth.username_password` provides an in-memory user table. `auth.x509`
enables certificate-based identity tokens (clients authenticate with a
cert that lives in the `trusted/` directory).
