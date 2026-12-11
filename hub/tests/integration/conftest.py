"""Fixtures that run the real opcua-ramp-server binary (and mosquitto when needed).

Set OPCUA_RAMP_SERVER_BIN to the built server (default: /opt/build/server/opcua-ramp-server).
Tests are skipped when the binary is not available.
"""

from __future__ import annotations

import contextlib
import json
import os
import pwd
import shutil
import socket
import subprocess
import time
from dataclasses import dataclass
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
SERVER_BIN = os.environ.get("OPCUA_RAMP_SERVER_BIN", "/opt/build/server/opcua-ramp-server")
HUB_USER, HUB_PASSWORD = "hub", "hub-secret"
OPERATOR_USER, OPERATOR_PASSWORD = "operator", "operator"


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_port(port: int, timeout: float = 10.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        with contextlib.suppress(OSError), socket.create_connection(("127.0.0.1", port), 0.2):
            return
        time.sleep(0.05)
    raise TimeoutError(f"port {port} did not open")


def gen_cert(out_dir: Path, app_uri: str, name: str) -> tuple[Path, Path]:
    out_dir.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        ["sh", str(REPO / "docker" / "generate-cert.sh"), app_uri, name, str(out_dir)],
        check=True,
        capture_output=True,
    )
    return out_dir / "server.der", out_dir / "server.key.pem"


@dataclass
class ServerInfo:
    url: str
    port: int
    client_cert: Path
    client_key: Path
    config_path: Path
    proc: subprocess.Popen

    def security_string(self) -> str:
        return f"Basic256Sha256,SignAndEncrypt,{self.client_cert},{self.client_key}"


def server_config(port: int, cert: Path, key: Path, **overrides) -> dict:
    cfg = {
        "endpoint": {"host": "127.0.0.1", "port": port, "app_uri": "urn:opcua-ramp:server"},
        "security": {"policies": ["None", "Basic256Sha256"], "cert_file": str(cert), "key_file": str(key)},
        "auth": {
            "anonymous": True,
            "username_password": [
                {"user": HUB_USER, "password": HUB_PASSWORD, "role": "hub"},
                {"user": OPERATOR_USER, "password": OPERATOR_PASSWORD},
            ],
        },
        "historizing": {"enabled": True, "max_values_per_node": 1000},
        "demo": {"methods": False, "events": False},
        "simulators": [
            {"name": "Sine", "type": "sine", "interval_ms": 100, "min": -1, "max": 1, "period_ms": 2000}
        ],
        "log": {"level": "warning"},
    }
    for k, v in overrides.items():
        cfg[k] = v
    return cfg


def start_server(tmp: Path, **overrides) -> ServerInfo:
    if not os.path.exists(SERVER_BIN):
        pytest.skip(f"server binary not found at {SERVER_BIN}")
    port = free_port()
    cert, _ = gen_cert(tmp / "pki-server", "urn:opcua-ramp:server", "test server")
    key = tmp / "pki-server" / "server.key.der"
    ccert, ckey = gen_cert(tmp / "pki-client", "urn:opcua-ramp:hub", "test hub")
    cfg_path = tmp / "server.json"
    cfg_path.write_text(json.dumps(server_config(port, cert, key, **overrides)))
    log = open(tmp / "server.log", "wb")  # noqa: SIM115
    proc = subprocess.Popen([SERVER_BIN, "--config", str(cfg_path)], stdout=log, stderr=log)
    try:
        wait_port(port)
    except TimeoutError:
        proc.kill()
        raise RuntimeError((tmp / "server.log").read_text()) from None
    return ServerInfo(f"opc.tcp://127.0.0.1:{port}", port, ccert, ckey, cfg_path, proc)


def stop(proc: subprocess.Popen) -> None:
    proc.terminate()
    try:
        proc.wait(5)
    except subprocess.TimeoutExpired:
        proc.kill()


@pytest.fixture
def opcua_server(tmp_path):
    info = start_server(tmp_path)
    yield info
    stop(info.proc)


class Broker:
    """A mosquitto process that tests can stop and start again on the same port."""

    def __init__(self, tmp: Path, tls: dict[str, Path] | None = None):
        self.exe = shutil.which("mosquitto") or "/usr/sbin/mosquitto"
        if not os.path.exists(self.exe):
            pytest.skip("mosquitto not installed")
        self.port = free_port()
        self.conf = tmp / f"mosquitto-{self.port}.conf"
        # Run as the current user: when started as root, mosquitto would switch to a
        # "mosquitto" user that cannot read pytest's private temp dir.
        lines = [f"user {pwd.getpwuid(os.getuid()).pw_name}", f"listener {self.port} 127.0.0.1",
                 "allow_anonymous true"]
        if tls:
            lines += [f"cafile {tls['ca']}", f"certfile {tls['cert']}", f"keyfile {tls['key']}"]
        self.conf.write_text("\n".join(lines) + "\n")
        self.url = f"{'mqtts' if tls else 'mqtt'}://127.0.0.1:{self.port}"
        self.proc: subprocess.Popen | None = None

    def start(self) -> None:
        self.proc = subprocess.Popen([self.exe, "-c", str(self.conf)],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        wait_port(self.port)

    def stop(self) -> None:
        if self.proc:
            stop(self.proc)
            self.proc = None


@pytest.fixture
def broker(tmp_path):
    b = Broker(tmp_path)
    b.start()
    yield b
    b.stop()


@pytest.fixture
def mosquitto(broker):
    yield broker.url
