from opcua_server import config as cfg


def test_load_default_template_has_demo_namespace():
    base = cfg.load_template("default")
    assert base["endpoint"]["port"] == 4840
    assert base["security"]["policies"] == ["None"]
    assert base["auth"]["anonymous"] is True
    types = {s["type"] for s in base["simulators"]}
    assert {"sine", "ramp", "counter", "random"} <= types


def test_render_applies_overrides():
    out = cfg.render(
        "default",
        port=14840,
        security=["Basic256Sha256"],
        users=["alice:secret", "bob:hunter2"],
        simulators=["sine", "ramp"],
        nodesets=["/srv/foo.xml"],
        log_level="debug",
    )
    assert out["endpoint"]["port"] == 14840
    assert out["security"]["policies"] == ["Basic256Sha256"]
    assert out["auth"]["anonymous"] is False
    users = out["auth"]["username_password"]
    assert {u["user"] for u in users} == {"alice", "bob"}
    assert {s["type"] for s in out["simulators"]} == {"sine", "ramp"}
    assert out["nodeset_files"] == ["/srv/foo.xml"]
    assert out["log"]["level"] == "debug"


def test_render_secure_profile_disables_anonymous_by_default():
    out = cfg.render("secure")
    assert out["auth"]["anonymous"] is False
    assert "Basic256Sha256" in out["security"]["policies"]


def test_unknown_profile_raises():
    import pytest

    with pytest.raises(ValueError):
        cfg.load_template("does-not-exist")


def test_validation_rejects_bad_port():
    base = cfg.load_template("default")
    base["endpoint"]["port"] = 99999
    errors = cfg.validate(base)
    assert errors and any("port" in e for e in errors)
