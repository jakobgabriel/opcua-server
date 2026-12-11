"""``opcua-ramp-hub --config config.json`` (or ``python -m opcua_ramp_hub``)."""

from __future__ import annotations

import argparse
import logging
import sys

import uvicorn

from . import __version__
from .api.app import create_app
from .config import load, resolve_path
from .errors import HubError
from .hub import Hub


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(prog="opcua-ramp-hub", description=__doc__)
    ap.add_argument("--config", help="config file (default: $OPCUA_CONFIG or /etc/opcua-ramp/config.json)")
    ap.add_argument("--log-level", default="info", choices=["debug", "info", "warning", "error"])
    ap.add_argument("--version", action="version", version=__version__)
    args = ap.parse_args(argv)
    logging.basicConfig(level=args.log_level.upper(), format="%(asctime)s %(levelname)s %(name)s: %(message)s")
    try:
        cfg = load(resolve_path(args.config))
        app = create_app(Hub(cfg))
    except (HubError, FileNotFoundError) as exc:
        details = getattr(exc, "errors", None)
        print(f"opcua-ramp-hub: {exc}" + (f" {details}" if details else ""), file=sys.stderr)
        return 2
    if not cfg.enabled:
        print("opcua-ramp-hub: hub.enabled is false; exiting", file=sys.stderr)
        return 0
    uvicorn.run(app, host=cfg.host, port=cfg.port, log_level=args.log_level, proxy_headers=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
