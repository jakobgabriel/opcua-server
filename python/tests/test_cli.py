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
