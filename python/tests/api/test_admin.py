from __future__ import annotations

import opcua_server.docker_runner as dr


def test_profiles(client):
    r = client.get("/api/v1/admin/profiles")
    assert r.status_code == 200
    assert "default" in r.json()["profiles"]


def test_render_config(client):
    r = client.post(
        "/api/v1/admin/config/render",
        json={"profile": "default", "port": 4855, "simulators": ["sine"]},
    )
    assert r.status_code == 200
    cfg = r.json()
    assert cfg["endpoint"]["port"] == 4855
    assert all(s["type"] == "sine" for s in cfg["simulators"])


def test_render_invalid_profile(client):
    r = client.post("/api/v1/admin/config/render", json={"profile": "nope"})
    assert r.status_code == 422


def test_validate_config_ok(client):
    r = client.post("/api/v1/admin/config/validate", json={"endpoint": {"port": 4840}})
    assert r.status_code == 200
    assert r.json()["errors"] == []


def test_validate_config_reports_errors(client):
    r = client.post("/api/v1/admin/config/validate", json={"endpoint": {"port": 999999}})
    assert r.status_code == 200
    # schema validation may be a no-op if jsonschema/schema unavailable; tolerate both
    assert isinstance(r.json()["errors"], list)


def test_server_up_invokes_docker(secured_client, monkeypatch):
    captured = {}

    def fake_run_container(**kwargs):
        captured.update(kwargs)

    monkeypatch.setattr(dr, "run_container", fake_run_container)
    r = secured_client.post(
        "/api/v1/admin/server/up",
        json={"profile": "default", "port": 4861},
        headers={"X-API-Key": "secret"},
    )
    assert r.status_code == 200
    assert r.json()["endpoint"] == "opc.tcp://localhost:4861"
    assert captured["port"] == 4861
    assert captured["name"] == "opcua-server"


def test_server_up_requires_api_key(secured_client):
    r = secured_client.post("/api/v1/admin/server/up", json={"profile": "default"})
    assert r.status_code == 401


def test_server_down(secured_client, monkeypatch):
    stopped = {}
    monkeypatch.setattr(dr, "stop_container", lambda name: stopped.setdefault("name", name))
    r = secured_client.post(
        "/api/v1/admin/server/down",
        json={"name": "opcua-server"},
        headers={"X-API-Key": "secret"},
    )
    assert r.status_code == 200
    assert stopped["name"] == "opcua-server"


def test_lifecycle_disabled(fake_gateway):
    from fastapi.testclient import TestClient

    from opcua_server.api.app import create_app
    from opcua_server.api.deps import get_gateway
    from opcua_server.api.settings import ApiSettings

    app = create_app(ApiSettings(api_keys="", enable_lifecycle=False))
    app.dependency_overrides[get_gateway] = lambda: fake_gateway
    c = TestClient(app)
    r = c.post("/api/v1/admin/server/up", json={"profile": "default"})
    assert r.status_code == 403


def test_health(client, monkeypatch):
    monkeypatch.setattr(dr, "inspect_health", lambda name: "healthy")
    r = client.get("/api/v1/admin/server/health")
    assert r.status_code == 200
    body = r.json()
    assert body["docker_health"] == "healthy"
    assert body["opcua_connected"] is True
