from __future__ import annotations

import json
from pathlib import Path

import pytest

from opcua_ramp_hub import config
from opcua_ramp_hub.errors import HubError

REPO = Path(__file__).resolve().parents[2]


def test_default_config_without_hub_section():
    cfg = config.load(str(REPO / "config" / "default.json"))
    assert cfg.port == 8080
    assert cfg.server.endpoint == "opc.tcp://127.0.0.1:4840"
    assert cfg.connectors == [] and cfg.tags == []


def test_hub_example_resolves_env(monkeypatch):
    monkeypatch.setenv("HUB_OPCUA_PASSWORD", "pw")
    monkeypatch.setenv("HUB_ADMIN_TOKEN", "tok")
    cfg = config.load(str(REPO / "config" / "hub.json"))
    assert cfg.server.password == "pw"
    assert cfg.server.security_mode == "SignAndEncrypt"
    assert cfg.tokens[0].role == "admin"
    assert cfg.tokens[0].sha256 == config.hash_token("tok")
    assert cfg.tags[0]["name"] == "Line1/Speed"
    assert cfg.historizing is True
    assert cfg.persist is True


def test_missing_env_is_reported(monkeypatch):
    monkeypatch.delenv("HUB_OPCUA_PASSWORD", raising=False)
    with pytest.raises(HubError) as exc:
        config.load(str(REPO / "config" / "hub.json"))
    assert exc.value.errors[0]["pointer"] == "/hub/server/password_env"


def test_schema_violation_has_pointer():
    doc = json.loads((REPO / "config" / "default.json").read_text())
    doc["hub"] = {"listen": "nope"}
    with pytest.raises(HubError) as exc:
        config.parse(doc)
    assert exc.value.errors[0]["pointer"] == "/hub/listen"


def test_all_shipped_configs_validate_with_cli_validator():
    from jsonschema import Draft202012Validator

    schema = config.load_main_schema()
    for p in (REPO / "config").glob("*.json"):
        assert not list(Draft202012Validator(schema).iter_errors(json.loads(p.read_text()))), p
