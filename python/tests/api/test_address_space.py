from __future__ import annotations


def test_browse(client):
    r = client.get("/api/v1/nodes", params={"root": "ns=2;s=Demo"})
    assert r.status_code == 200
    body = r.json()
    assert body["root"] == "ns=2;s=Demo"
    assert body["nodes"][0]["node_id"] == "ns=2;s=Sine"


def test_read_value(client):
    r = client.get("/api/v1/nodes/ns=2;s=Sine/value")
    assert r.status_code == 200
    assert r.json()["data_type"] == "Double"


def test_write_value_no_auth_required_when_keys_unset(client, fake_gateway):
    r = client.put("/api/v1/nodes/ns=1;i=2001/value", json={"value": 42.0})
    assert r.status_code == 200
    assert r.json()["value"] == 42.0
    assert fake_gateway.writes == [("ns=1;i=2001", 42.0, None)]


def test_write_requires_api_key_when_configured(secured_client):
    r = secured_client.put("/api/v1/nodes/ns=1;i=2001/value", json={"value": 5})
    assert r.status_code == 401


def test_write_with_valid_api_key(secured_client):
    r = secured_client.put(
        "/api/v1/nodes/ns=1;i=2001/value",
        json={"value": 7.0, "data_type": "Double"},
        headers={"X-API-Key": "secret"},
    )
    assert r.status_code == 200
    assert r.json()["value"] == 7.0


def test_call_method(client, fake_gateway):
    r = client.post(
        "/api/v1/nodes/ns=2;s=Demo/call",
        json={"method": "ns=2;s=Add", "args": [{"value": 2}, {"value": 3}]},
    )
    assert r.status_code == 200
    assert r.json()["outputs"] == [5]
    assert fake_gateway.calls[0][1] == "ns=2;s=Add"


def test_history(client):
    r = client.get("/api/v1/nodes/ns=2;s=Ramp/history")
    assert r.status_code == 200
    assert len(r.json()["samples"]) == 2


def test_meta_endpoints(client):
    assert client.get("/healthz").json()["status"] == "ok"
    assert client.get("/readyz").json()["connected"] is True
    assert "version" in client.get("/api/v1/version").json()
