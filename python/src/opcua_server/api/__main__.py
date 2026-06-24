from __future__ import annotations

import os


def main() -> None:
    """Launch the API with uvicorn. Honours OPCUA_API_HOST / OPCUA_API_PORT."""
    import uvicorn

    host = os.environ.get("OPCUA_API_HOST", "127.0.0.1")
    port = int(os.environ.get("OPCUA_API_PORT", "8000"))
    uvicorn.run("opcua_server.api.app:app", host=host, port=port)


if __name__ == "__main__":
    main()
