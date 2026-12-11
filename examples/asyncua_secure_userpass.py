"""Connect with Basic256Sha256 + username/password.

The server's self-signed cert (PEM) must be reachable as ./server.pem (copy it
from the named docker volume:  docker cp opcua-server-secure:/var/lib/opcua-server/pki/own/server.pem .).

Usage:
    python asyncua_secure_userpass.py [opc.tcp://localhost:4840] [user] [password]
"""
from __future__ import annotations

import asyncio
import os
import sys
from pathlib import Path

from asyncua import Client
from asyncua.crypto.security_policies import SecurityPolicyBasic256Sha256


async def main(url: str, user: str, password: str, server_cert: Path) -> int:
    client = Client(url=url)
    client.set_user(user)
    client.set_password(password)
    await client.set_security(
        SecurityPolicyBasic256Sha256,
        certificate=str(server_cert) if server_cert.exists() else "",
        private_key="",
        server_certificate=str(server_cert) if server_cert.exists() else None,
    )
    async with client:
        srv_state = await client.nodes.server_state.read_value()
        print(f"connected as '{user}' — server state: {srv_state}")
    return 0


if __name__ == "__main__":
    target = sys.argv[1] if len(sys.argv) > 1 else "opc.tcp://localhost:4840"
    user = sys.argv[2] if len(sys.argv) > 2 else "admin"
    password = sys.argv[3] if len(sys.argv) > 3 else "admin123"
    cert = Path(os.environ.get("OPCUA_SERVER_CERT", "server.pem"))
    sys.exit(asyncio.run(main(target, user, password, cert)))
