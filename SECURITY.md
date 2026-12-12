# Security policy

## Supported versions

Security fixes are made on `main` and published in the `main` image and the next release.

| Version | Supported |
|---|---|
| `main` (image tag `main`) | ✅ |
| latest release `vX.Y.Z` | ✅ |
| older releases | ❌ upgrade to the latest release |

## Reporting a vulnerability

**Do not open a public issue for security problems.**

Report them privately through GitHub's
[private vulnerability reporting](https://github.com/jakobgabriel/opcua-server/security/advisories/new)
("Report a vulnerability" on the repository's *Security* tab). Please include:

- what an attacker can do, and what they need (network access, a token, a role);
- the version or image tag and the relevant configuration, secrets removed;
- the steps to reproduce, or a proof of concept.

You will get an answer within 7 days. Once the problem is confirmed, a fix is prepared in a
private fork and released together with a GitHub Security Advisory that credits you, unless you
prefer otherwise.

## Scope

In scope: the server and gateway in this repository, the container image, the Kubernetes
manifests and the Helm chart.

Vulnerabilities in dependencies (open62541, mbedTLS, Mosquitto, libcurl, …) are best reported
to those projects. Tell us as well if opcua-server is affected, so the image can be updated.

## Hardening

The [security guide](docs/security.md) and the
[production checklist](docs/deployment/production.md) explain how to run opcua-server safely:
encrypted endpoints only, no anonymous access, client certificate trust lists, API tokens from
secrets, and the non-root, read-only container.
