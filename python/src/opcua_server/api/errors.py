from __future__ import annotations

from fastapi import HTTPException


class GatewayNotConnected(RuntimeError):
    """Raised when the upstream OPC UA server is not currently reachable."""


# OPC UA status-code names mapped to HTTP status codes.
_NOT_FOUND = {"BadNodeIdUnknown", "BadNodeIdInvalid"}
_CONFLICT = {
    "BadNotWritable",
    "BadUserAccessDenied",
    "BadWriteNotSupported",
    "BadNotSupported",
}


def opcua_error_to_http(exc: Exception) -> HTTPException:
    """Translate an asyncua/ua exception into a FastAPI HTTPException."""
    name = type(exc).__name__
    # asyncua's auto-generated status errors are named after the status code,
    # and the generic UaStatusCodeError exposes .code / str(exc) with the name.
    text = f"{name}: {exc}"

    if name in _NOT_FOUND or "BadNodeId" in text:
        return HTTPException(status_code=404, detail=text)
    if name in _CONFLICT or any(c in text for c in _CONFLICT):
        return HTTPException(status_code=409, detail=text)
    # Any other Bad* OPC UA status => upstream rejected the request.
    return HTTPException(status_code=502, detail=text)
