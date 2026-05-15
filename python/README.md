# opcua-server (Python CLI)

Python CLI launcher for the open62541-based OPC UA server.

```bash
pip install -e .
opcua-server init                 # writes ./opcua-server.json
opcua-server up                   # docker run with default profile
opcua-server up --profile secure --users admin:admin123
opcua-server logs -f
opcua-server info
opcua-server down
```

See top-level `README.md` for the full feature matrix.
