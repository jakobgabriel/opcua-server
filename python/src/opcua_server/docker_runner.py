from __future__ import annotations

import os
import shutil
import subprocess
from collections.abc import Sequence
from pathlib import Path


class DockerError(RuntimeError):
    pass


def _docker_bin() -> str:
    binary = shutil.which("docker")
    if not binary:
        raise DockerError("`docker` not found in PATH")
    return binary


def run(args: Sequence[str], *, check: bool = True, capture: bool = False) -> subprocess.CompletedProcess:
    cmd = [_docker_bin(), *args]
    return subprocess.run(
        cmd,
        check=check,
        text=True,
        capture_output=capture,
    )


def build_image(repo_root: Path, image: str, dockerfile: Path | None = None) -> None:
    df = dockerfile or (repo_root / "docker" / "Dockerfile")
    run(["build", "-t", image, "-f", str(df), str(repo_root)])


def run_container(
    *,
    image: str,
    name: str,
    port: int,
    config_path: Path,
    nodeset_mounts: Sequence[Path] = (),
    detach: bool = True,
    extra_volumes: Sequence[tuple[Path, str]] = (),
    network: str | None = None,
) -> None:
    cmd: list[str] = [
        "run",
        "--name", name,
        "-p", f"{port}:4840",
        "-v", f"{config_path}:/etc/opcua-server/config.json:ro",
    ]
    if network:
        cmd += ["--network", network]
    for src in nodeset_mounts:
        cmd += ["-v", f"{src}:/var/lib/opcua-server/nodesets/{Path(src).name}:ro"]
    for src, dst in extra_volumes:
        cmd += ["-v", f"{src}:{dst}"]
    if detach:
        cmd.append("-d")
    cmd.append(image)
    run(cmd)


def ensure_network(name: str) -> None:
    if run(["network", "inspect", name], check=False, capture=True).returncode != 0:
        run(["network", "create", name])


def remove_network(name: str) -> None:
    run(["network", "rm", name], check=False, capture=True)


def run_hub_container(
    *,
    image: str,
    name: str,
    port: int,
    config_path: Path,
    network: str,
    env: dict[str, str],
    detach: bool = True,
) -> None:
    cmd: list[str] = [
        "run",
        "--name", name,
        "--network", network,
        "-p", f"{port}:8080",
        "-v", f"{config_path}:/etc/opcua-server/config.json:ro",
        "-v", f"{name}-state:/var/lib/opcua-server/hub",
    ]
    for k in sorted(env):
        cmd += ["-e", k]  # value comes from this process's environment, not the command line
    if detach:
        cmd.append("-d")
    cmd.append(image)
    subprocess.run([_docker_bin(), *cmd], check=True, text=True, env={**os.environ, **env})


def stop_container(name: str) -> None:
    run(["stop", name], check=False)
    run(["rm", "-f", name], check=False)


def logs(name: str, follow: bool = False) -> None:
    args = ["logs"]
    if follow:
        args.append("-f")
    args.append(name)
    run(args, check=False)


def inspect_health(name: str) -> str:
    res = run(
        ["inspect", "--format", "{{.State.Health.Status}}", name],
        check=False,
        capture=True,
    )
    return (res.stdout or "").strip() or "unknown"


def compose_up(repo_root: Path, profile: str, detach: bool = True, hub: bool = False,
               env: dict[str, str] | None = None) -> None:
    base = repo_root / "compose" / "docker-compose.yml"
    overlay = repo_root / "compose" / f"compose.{profile}.yml"
    cmd = ["compose", "-f", str(base)]
    if overlay.exists() and not hub:
        cmd += ["-f", str(overlay)]
    if hub:
        cmd += ["-f", str(repo_root / "compose" / "compose.hub.yml")]
    cmd += ["up"]
    if detach:
        cmd.append("-d")
    subprocess.run([_docker_bin(), *cmd], check=True, text=True, env={**os.environ, **(env or {})})


def compose_down(repo_root: Path, profile: str, hub: bool = False) -> None:
    base = repo_root / "compose" / "docker-compose.yml"
    overlay = repo_root / "compose" / f"compose.{profile}.yml"
    cmd = ["compose", "-f", str(base)]
    if overlay.exists() and not hub:
        cmd += ["-f", str(overlay)]
    if hub:
        cmd += ["-f", str(repo_root / "compose" / "compose.hub.yml")]
    cmd += ["down"]
    # compose.hub.yml requires HUB_ADMIN_TOKEN to be set, even for `down`.
    env = {**os.environ, "HUB_ADMIN_TOKEN": os.environ.get("HUB_ADMIN_TOKEN", "unused")}
    subprocess.run([_docker_bin(), *cmd], check=False, text=True, env=env)
