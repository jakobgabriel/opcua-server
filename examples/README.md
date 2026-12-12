# Examples

## OPC UA client examples (C)

Small programs on the open62541 client API, in [`client/`](client/). They are
built together with the server (CMake option `OPCUA_SERVER_EXAMPLES`, on by
default) as `example_*` in the build directory. Each takes the endpoint URL as
its first argument (default `opc.tcp://localhost:4840`).

| Program | Source | What it does |
|---|---|---|
| `example_browse_read` | `client/browse_read.c` | Connects, browses `Objects/Demo`, reads each variable. |
| `example_subscribe [url] [n=10]` | `client/subscribe.c` | Subscribes to `Demo/Sine`, prints `n` updates. |
| `example_call_method` | `client/call_method.c` | Calls `Demo/Add(2,3)` and `Demo/Echo("...")`. |
| `example_secure_userpass [url] [user] [password]` | `client/secure_userpass.c` | Basic256Sha256 SignAndEncrypt with username/password against the `secure` profile; reads the server state. |

```bash
cmake -S server -B server/build && cmake --build server/build
./server/build/opcua-server --config config/default.json &
./server/build/example_browse_read
./server/build/example_subscribe opc.tcp://localhost:4840 5
./server/build/example_call_method
```

### Secure example

The secure example needs a client certificate and key in DER form:

| Variable | Default | Meaning |
|---|---|---|
| `OPCUA_CLIENT_CERT` | `client.der` | client certificate |
| `OPCUA_CLIENT_KEY` | `client.key.der` | client private key |
| `OPCUA_SERVER_CERT` | (unset) | server certificate to trust; unset accepts any server certificate, with a warning |

```bash
docker/generate-cert.sh urn:opcua-server:example-client "example client" ./client-pki
export OPCUA_CLIENT_CERT=client-pki/server.der OPCUA_CLIENT_KEY=client-pki/server.key.der
docker cp opcua-server-secure:/var/lib/opcua-server/pki/own/server.der server.der
OPCUA_SERVER_CERT=server.der ./server/build/example_secure_userpass opc.tcp://localhost:4840 admin admin123
```

(The script names its output `server.der`/`server.key.der` whatever the
certificate is for.) The server must trust the client certificate or accept
unknown clients.

## Bridge configs

Bridge configs for all six directions (OPC UA ↔ MQTT, OPC UA ↔ Sparkplug B,
OPC UA ↔ WebSocket) are in [`bridges/`](bridges/README.md).
