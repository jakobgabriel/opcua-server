from __future__ import annotations

from typing import Optional

from fastapi import Depends, Header, HTTPException, Request, status

from .settings import ApiSettings


def get_settings(request: Request) -> ApiSettings:
    return request.app.state.settings


def require_api_key(
    request: Request,
    x_api_key: Optional[str] = Header(default=None, alias="X-API-Key"),
    settings: ApiSettings = Depends(get_settings),
) -> None:
    """Reject the request unless a configured API key is presented.

    If no keys are configured (``OPCUA_API_KEYS`` empty) auth is disabled — this
    is convenient for local development but should not be used in production.
    """
    if not settings.auth_enabled:
        return
    if x_api_key is None or x_api_key not in settings.api_key_set:
        raise HTTPException(
            status_code=status.HTTP_401_UNAUTHORIZED,
            detail="missing or invalid API key (X-API-Key)",
        )
