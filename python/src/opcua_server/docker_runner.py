from __future__ import annotations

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
) -> None:
    cmd: list[str] = [
        "run",
        "--name", name,
        "-p", f"{port}:4840",
        "-v", f"{config_path}:/etc/opcua-ramp/config.json:ro",
    ]
    for src in nodeset_mounts:
        cmd += ["-v", f"{src}:/var/lib/opcua-ramp/nodesets/{Path(src).name}:ro"]
    for src, dst in extra_volumes:
        cmd += ["-v", f"{src}:{dst}"]
    if detach:
        cmd.append("-d")
    cmd.append(image)
    run(cmd)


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


def compose_up(repo_root: Path, profile: str, detach: bool = True) -> None:
    base = repo_root / "compose" / "docker-compose.yml"
    overlay = repo_root / "compose" / f"compose.{profile}.yml"
    cmd = ["compose", "-f", str(base)]
    if overlay.exists():
        cmd += ["-f", str(overlay)]
    cmd += ["up"]
    if detach:
        cmd.append("-d")
    run(cmd)


def compose_down(repo_root: Path, profile: str) -> None:
    base = repo_root / "compose" / "docker-compose.yml"
    overlay = repo_root / "compose" / f"compose.{profile}.yml"
    cmd = ["compose", "-f", str(base)]
    if overlay.exists():
        cmd += ["-f", str(overlay)]
    cmd += ["down"]
    run(cmd, check=False)
