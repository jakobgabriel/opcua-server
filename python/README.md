# opcua-ramp (Python CLI)

Python CLI launcher for the open62541-based OPC UA Ramp server.

```bash
pip install -e .
opcua-ramp init                 # writes ./opcua-ramp.json
opcua-ramp up                   # docker run with default profile
opcua-ramp up --profile secure --users admin:admin123
opcua-ramp logs -f
opcua-ramp info
opcua-ramp down
```

See top-level `README.md` for the full feature matrix.
