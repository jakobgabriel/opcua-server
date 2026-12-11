"""Self-signed OPC UA application certificate for the hub (no openssl binary needed).

``python -m opcua_ramp_hub.certs <application-uri> <out-dir>`` writes ``server.der``,
``server.pem`` and ``server.key.pem`` unless they already exist, mirroring
``docker/generate-cert.sh``.
"""

from __future__ import annotations

import datetime as dt
import ipaddress
import socket
import sys
from pathlib import Path

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID


def generate(app_uri: str, out_dir: Path, name: str = "opcua-ramp hub", days: int = 3650) -> bool:
    """Write the certificate and key; returns False when they already exist."""
    out_dir.mkdir(parents=True, exist_ok=True)
    der, pem, key_pem = out_dir / "server.der", out_dir / "server.pem", out_dir / "server.key.pem"
    if der.exists() and der.stat().st_size and key_pem.exists() and key_pem.stat().st_size:
        return False
    key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    subject = x509.Name([
        x509.NameAttribute(NameOID.COMMON_NAME, name),
        x509.NameAttribute(NameOID.ORGANIZATION_NAME, "opcua-ramp"),
    ])
    now = dt.datetime.now(dt.UTC)
    hostnames = sorted({"localhost", socket.gethostname()})
    cert = (
        x509.CertificateBuilder()
        .subject_name(subject)
        .issuer_name(subject)
        .public_key(key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(now - dt.timedelta(minutes=5))
        .not_valid_after(now + dt.timedelta(days=days))
        .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True)
        .add_extension(x509.KeyUsage(
            digital_signature=True, content_commitment=True, key_encipherment=True, data_encipherment=True,
            key_agreement=False, key_cert_sign=True, crl_sign=False, encipher_only=False, decipher_only=False,
        ), critical=True)
        .add_extension(x509.ExtendedKeyUsage([ExtendedKeyUsageOID.SERVER_AUTH, ExtendedKeyUsageOID.CLIENT_AUTH]),
                       critical=False)
        .add_extension(x509.SubjectAlternativeName(
            [x509.UniformResourceIdentifier(app_uri)]
            + [x509.DNSName(h) for h in hostnames]
            + [x509.IPAddress(ipaddress.ip_address("127.0.0.1"))]
        ), critical=False)
        .add_extension(x509.SubjectKeyIdentifier.from_public_key(key.public_key()), critical=False)
        .sign(key, hashes.SHA256())
    )
    der.write_bytes(cert.public_bytes(serialization.Encoding.DER))
    pem.write_bytes(cert.public_bytes(serialization.Encoding.PEM))
    key_pem.write_bytes(key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.TraditionalOpenSSL,
                                          serialization.NoEncryption()))
    key_pem.chmod(0o600)
    return True


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print("usage: python -m opcua_ramp_hub.certs <application-uri> <out-dir>", file=sys.stderr)
        return 2
    made = generate(argv[0], Path(argv[1]))
    print(f"certs: {'wrote' if made else 'kept existing'} {argv[1]}/server.der (SAN URI={argv[0]})", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
