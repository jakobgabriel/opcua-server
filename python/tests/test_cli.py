import json

from typer.testing import CliRunner

from opcua_server.cli import app

runner = CliRunner()


def test_version_command():
    res = runner.invoke(app, ["version"])
    assert res.exit_code == 0
    assert "opcua-server" in res.stdout


def test_init_writes_valid_json(tmp_path):
    out = tmp_path / "cfg.json"
    res = runner.invoke(app, ["init", "--profile", "default", "--out", str(out)])
    assert res.exit_code == 0, res.stdout
    data = json.loads(out.read_text())
    assert data["endpoint"]["port"] == 4840


def test_validate_rejects_invalid_config(tmp_path):
    bad = tmp_path / "bad.json"
    bad.write_text(json.dumps({"endpoint": {"port": 0}}))
    res = runner.invoke(app, ["validate", str(bad)])
    assert res.exit_code == 1


def _capture(monkeypatch):
    from opcua_server import docker_runner as dr

    calls: dict[str, list] = {"run_container": [], "run_hub_container": [], "ensure_network": [],
                              "compose_up": [], "configs": []}

    def run_container(**kw):
        calls["run_container"].append(kw)
        calls["configs"].append(json.loads(kw["config_path"].read_text()))

    monkeypatch.setattr(dr, "run_container", run_container)
    monkeypatch.setattr(dr, "run_hub_container", lambda **kw: calls["run_hub_container"].append(kw))
    monkeypatch.setattr(dr, "ensure_network", lambda n: calls["ensure_network"].append(n))
    monkeypatch.setattr(dr, "compose_up", lambda *a, **kw: calls["compose_up"].append((a, kw)))
    return calls


def test_up_without_hub_runs_only_the_server(monkeypatch):
    calls = _capture(monkeypatch)
    res = runner.invoke(app, ["up"])
    assert res.exit_code == 0, res.stdout
    assert len(calls["run_container"]) == 1 and not calls["run_hub_container"]
    assert "hub" not in calls["configs"][0]


def test_up_with_hub(monkeypatch):
    calls = _capture(monkeypatch)
    res = runner.invoke(app, ["up", "--profile", "secure", "--hub", "--hub-port", "9090", "--hub-token", "t0k",
                              "--name", "plant"])
    assert res.exit_code == 0, res.stdout
    cfg = calls["configs"][0]
    hub_user = next(u for u in cfg["auth"]["username_password"] if u["user"] == "hub")
    assert hub_user["role"] == "hub"
    assert cfg["hub"]["server"]["endpoint"] == "opc.tcp://plant:4840"
    assert cfg["hub"]["server"]["security_policy"] == "Basic256Sha256"
    assert cfg["hub"]["auth"]["tokens"][0]["token_env"] == "HUB_ADMIN_TOKEN"
    assert "t0k" not in json.dumps(cfg)  # secrets travel as env vars, not in the file
    hub_call = calls["run_hub_container"][0]
    assert hub_call["name"] == "plant-hub" and hub_call["port"] == 9090 and hub_call["network"] == "plant-net"
    assert hub_call["env"] == {"HUB_ADMIN_TOKEN": "t0k", "HUB_OPCUA_PASSWORD": hub_user["password"]}
    assert calls["run_container"][0]["network"] == "plant-net"
    assert "generated" not in res.stdout


def test_up_with_hub_generates_token(monkeypatch):
    calls = _capture(monkeypatch)
    monkeypatch.delenv("HUB_ADMIN_TOKEN", raising=False)
    res = runner.invoke(app, ["up", "--hub"])
    assert res.exit_code == 0, res.stdout
    token = calls["run_hub_container"][0]["env"]["HUB_ADMIN_TOKEN"]
    assert len(token) >= 24 and token in res.stdout
    assert calls["configs"][0]["hub"]["server"]["security_policy"] == "None"  # default profile has no secure policy


def test_up_compose_with_hub(monkeypatch):
    calls = _capture(monkeypatch)
    res = runner.invoke(app, ["up", "--compose", "--hub", "--hub-token", "abc"])
    assert res.exit_code == 0, res.stdout
    (_, kw), = calls["compose_up"]
    assert kw["hub"] is True and kw["env"]["HUB_ADMIN_TOKEN"] == "abc"


def test_rendered_config_is_readable_by_container_user(monkeypatch):
    calls = _capture(monkeypatch)
    modes = []
    from opcua_server import docker_runner as dr

    monkeypatch.setattr(dr, "run_container", lambda **kw: modes.append(kw["config_path"].stat().st_mode & 0o777))
    res = runner.invoke(app, ["up"])
    assert res.exit_code == 0, res.stdout
    assert modes == [0o644]
    assert not calls["run_hub_container"]
