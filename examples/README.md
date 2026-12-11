# asyncua client examples

`asyncua` is a pure-Python OPC UA *client* library — these examples exercise
the open62541-based OPC UA server. Install with `pip install asyncua`.

| Script | What it does |
|---|---|
| `asyncua_browse_read.py` | Connects, browses `Objects/Demo`, reads each simulator value. |
| `asyncua_subscribe.py` | Subscribes to `Demo/Sine`, prints N updates (default 10). |
| `asyncua_call_method.py` | Calls `Demo/Add(2,3)` and `Demo/Echo("...")`. |
| `asyncua_secure_userpass.py` | Connects with Basic256Sha256 + user/pass against the `secure` profile. |

```bash
opcua-server up
python examples/asyncua_browse_read.py
python examples/asyncua_subscribe.py
python examples/asyncua_call_method.py
```

Bridge configs for all four directions (OPC UA ↔ MQTT, OPC UA ↔ Sparkplug B) are in
[`bridges/`](bridges/README.md).
