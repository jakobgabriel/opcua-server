from __future__ import annotations

from typing import Optional

from pydantic_settings import BaseSettings, SettingsConfigDict


class ApiSettings(BaseSettings):
    """Configuration for the REST gateway, read from ``OPCUA_API_*`` env vars."""

    model_config = SettingsConfigDict(env_prefix="OPCUA_API_", extra="ignore")

    # --- OPC UA connection (the upstream the gateway proxies to) ---
    opcua_url: str = "opc.tcp://localhost:4840"
    opcua_username: Optional[str] = None
    opcua_password: Optional[str] = None
    # e.g. "Basic256Sha256"; None / "None" => no message security
    opcua_security_policy: Optional[str] = None
    # Path to the server's certificate (PEM/DER), required for an encrypted policy
    opcua_server_cert: Optional[str] = None
    # Namespace URI used to resolve the friendly "ns=demo;..." alias
    demo_ns_uri: str = "urn:opcua-ramp:demo"

    # --- REST layer ---
    # Comma-separated API keys; empty string disables auth (dev only)
    api_keys: str = ""
    request_timeout_s: float = 10.0

    # --- Admin / lifecycle ---
    enable_lifecycle: bool = True
    repo_root: Optional[str] = None

    @property
    def api_key_set(self) -> set[str]:
        return {k.strip() for k in self.api_keys.split(",") if k.strip()}

    @property
    def auth_enabled(self) -> bool:
        return bool(self.api_key_set)
