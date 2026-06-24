"""REST API gateway for the OPC UA Ramp Server.

A FastAPI service that acts as an OPC UA client (asyncua) to the running server,
so the address space can be read and manipulated over HTTP while remaining fully
usable by normal OPC UA clients — both surfaces share the same server state.
"""
from __future__ import annotations

from .app import create_app

__all__ = ["create_app"]
