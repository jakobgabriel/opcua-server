from __future__ import annotations

import json
import sys
import tempfile
from pathlib import Path
from typing import Optional

import typer

from . import __version__
from . import config as cfg_mod
from . import docker_runner as dr

app = typer.Typer(
    add_completion=False,
    help="Launch a configurable open62541 OPC UA server in Docker.",
    no_args_is_help=True,
)


def _repo_root() -> Path:
    p = Path(__file__).resolve()
    for parent in p.parents:
        if (parent / "docker" / "Dockerfile").exists():
            return parent
    return Path.cwd()


def _split_csv(value: Optional[str]) -> Optional[list[str]]:
    if value is None:
        return None
    return [item.strip() for item in value.split(",") if item.strip()]


@app.command()
def init(
    profile: str = typer.Option("default", help=f"One of: {', '.join(cfg_mod.PROFILES)}"),
    out: Path = typer.Option(Path("opcua-server.json"), help="Output path"),
) -> None:
    """Write a rendered config JSON to disk."""
    rendered = cfg_mod.render(profile)
    out.write_text(json.dumps(rendered, indent=2) + "\n", encoding="utf-8")
    typer.echo(f"wrote {out} (profile={profile})")


@app.command()
def validate(path: Path = typer.Argument(..., exists=True, readable=True)) -> None:
    """Validate a config JSON file against the schema."""
    data = json.loads(path.read_text(encoding="utf-8"))
    errors = cfg_mod.validate(data)
    if errors:
        for e in errors:
            typer.echo(f"ERROR: {e}", err=True)
        raise typer.Exit(1)
    typer.echo("OK")


@app.command()
def up(
    profile: str = typer.Option("default", help=f"Profile: {', '.join(cfg_mod.PROFILES)}"),
    port: int = typer.Option(4840, "--port", "-p"),
    security: Optional[str] = typer.Option(None, help="CSV of security policies"),
    users: Optional[str] = typer.Option(None, help="CSV of user:password pairs"),
    simulator: Optional[str] = typer.Option(None, help="CSV of simulator types: sine,ramp,counter,random"),
    nodeset: list[Path] = typer.Option(None, "--nodeset", help="Path to a nodeset2.xml; repeatable"),
    log_level: Optional[str] = typer.Option(None, "--log-level"),
    image: str = typer.Option("opcua-server:latest", help="Docker image tag"),
    name: str = typer.Option("opcua-server", help="Container name"),
    detach: bool = typer.Option(True, "--detach/--no-detach", "-d/-D"),
    config: Optional[Path] = typer.Option(None, "--config", help="Use this config file as-is (skip templating)"),
    compose: bool = typer.Option(False, "--compose", help="Use `docker compose` with the chosen profile"),
    build: bool = typer.Option(False, "--build", help="Build the image before running"),
) -> None:
    """Render config, then run the OPC UA server."""
    repo = _repo_root()

    if build:
        dr.build_image(repo, image)

    if compose:
        dr.compose_up(repo, profile, detach=detach)
        typer.echo(f"compose up (profile={profile}) — endpoint: opc.tcp://localhost:{port}")
        return

    if config is not None:
        data = json.loads(config.read_text(encoding="utf-8"))
        errors = cfg_mod.validate(data)
        if errors:
            for e in errors:
                typer.echo(f"ERROR: {e}", err=True)
            raise typer.Exit(1)
        rendered = data
    else:
        in_nodesets = [str(p) for p in (nodeset or [])]
        rendered = cfg_mod.render(
            profile,
            port=port,
            security=_split_csv(security),
            users=_split_csv(users),
            simulators=_split_csv(simulator),
            nodesets=in_nodesets,
            log_level=log_level,
        )

    tmp = tempfile.NamedTemporaryFile(mode="w", suffix=".json", delete=False, encoding="utf-8")
    json.dump(rendered, tmp, indent=2)
    tmp.flush()
    tmp.close()

    dr.run_container(
        image=image,
        name=name,
        port=port,
        config_path=Path(tmp.name),
        nodeset_mounts=[Path(p).resolve() for p in (nodeset or [])],
        detach=detach,
    )
    typer.echo(f"started container '{name}' on opc.tcp://localhost:{port} (profile={profile})")


@app.command()
def down(
    name: str = typer.Option("opcua-server"),
    compose: bool = typer.Option(False, "--compose"),
    profile: str = typer.Option("default"),
) -> None:
    """Stop the running server."""
    if compose:
        dr.compose_down(_repo_root(), profile)
        return
    dr.stop_container(name)


@app.command()
def logs(
    name: str = typer.Option("opcua-server"),
    follow: bool = typer.Option(False, "-f", "--follow"),
) -> None:
    """Stream container logs."""
    dr.logs(name, follow=follow)


@app.command()
def info(name: str = typer.Option("opcua-server")) -> None:
    """Print endpoint URL and healthcheck status."""
    health = dr.inspect_health(name)
    typer.echo(f"container : {name}")
    typer.echo("endpoint  : opc.tcp://localhost:4840")
    typer.echo(f"health    : {health}")


@app.command()
def version() -> None:
    typer.echo(f"opcua-server {__version__}")


if __name__ == "__main__":
    sys.exit(app())
