#!/usr/bin/env python3
"""The PLCs of the laptop lab (lab/README in docs/deployment/laptop-lab.md), in one process.

Starts the repository's protocol emulators (server/tests/fixtures) and an S7 PLC, all listening on
$EMU_HOST (default 0.0.0.0), and a small HTTP API that Node-RED, curl or a script uses to change
and read their memory:

    device   protocol                         port          memory
    s7       S7comm (S7-300/1200 style)        102           DB1, DB2 (256 bytes each), python-snap7 server
    s7plus   S7CommPlus (S7-1500, optimized)   $S7PLUS_PORT   "Data" (DB1), "Motor_DB" (DB2)
    ads      Beckhoff ADS (TwinCAT 3)          48898         MAIN.*, GVL.*
    fins     Omron FINS TCP and UDP            9600          D, CIO, W, H, ...
    cip      EtherNet/IP, Logix tags           44818         Speed, Count, Motor1, ...

    POST /poke/<device>   text body, one change per line, in the emulator's own format:
                            s7, s7plus  "<db> <byte offset> <hex>"     e.g. "1 0 42C80000"
                            ads         "<symbol> <hex, little-endian>" e.g. "MAIN.counter 2A000000"
                            fins        "<area><word> <hex words>"      e.g. "D100 0000 4148"
                            cip         "<tag> <json value>"            e.g. "Speed 12.5"
    GET  /state/<device>  the memory as JSON ({"1": "<hex>", "2": ...} for s7 and s7plus)
    GET  /healthz         ok

usage: plcsim.py [state dir]     ($PLCSIM_API_PORT, default 8090; $S7PLUS_PORT, default 1102;
                                  $S7_PORT 102, $ADS_PORT 48898, $FINS_PORT 9600, $CIP_PORT 44818)
"""
import json
import os
import signal
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
FIXTURES = os.environ.get("EMULATORS", os.path.join(HERE, "emulators"))
STATE = sys.argv[1] if len(sys.argv) > 1 else "/tmp/plcsim"
HOST = os.environ.setdefault("EMU_HOST", "0.0.0.0")
PORTS = {name: int(os.environ.get(var, default)) for name, var, default in (
    ("s7", "S7_PORT", 102), ("s7plus", "S7PLUS_PORT", 1102), ("ads", "ADS_PORT", 48898),
    ("fins", "FINS_PORT", 9600), ("cip", "CIP_PORT", 44818), ("api", "PLCSIM_API_PORT", 8090))}
MEMORY_FILE = {"ads": "mem.json", "fins": "mem.json", "cip": "tags.json"}
MAX_BODY = 64 * 1024
S7_DB_SIZE = 256

children = {}
s7_dbs = {}
s7_lock = threading.Lock()


def start_emulators():
    for name in ("s7plus", "ads", "fins", "cip"):
        sdir = os.path.join(STATE, name)
        os.makedirs(sdir, exist_ok=True)
        args = [sys.executable, os.path.join(FIXTURES, f"{name}_emulator.py"), str(PORTS[name]), sdir]
        children[name] = subprocess.Popen(args)
        print(f"plcsim: {name} on {HOST}:{PORTS[name]}", flush=True)


def start_s7():
    from snap7.server import Server
    from snap7.type import SrvArea
    srv = Server()
    for db in (1, 2):
        s7_dbs[db] = bytearray(S7_DB_SIZE)   # served as it is: a bytearray is not copied
        srv.register_area(SrvArea.DB, db, s7_dbs[db])
    srv.start(tcp_port=PORTS["s7"])
    print(f"plcsim: s7 on {HOST}:{PORTS['s7']} (DB1, DB2, {S7_DB_SIZE} bytes each)", flush=True)
    return srv


def s7_poke(lines):
    with s7_lock:
        for line in lines:
            db, offset, data = line.split()
            data = bytes.fromhex(data)
            buf = s7_dbs[int(db)]
            if int(offset) < 0 or int(offset) + len(data) > len(buf):
                raise ValueError(f"DB{db}: offset {offset} + {len(data)} bytes is past the end")
            buf[int(offset):int(offset) + len(data)] = data


def emulator_poke(name, lines):
    """The emulator applies its poke file and removes it: wait until the last one is gone."""
    path = os.path.join(STATE, name, "poke")
    for _ in range(100):
        if not os.path.exists(path):
            break
        time.sleep(0.01)
    else:
        raise TimeoutError(f"{name}: the emulator did not take the last change")
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        f.write("\n".join(lines) + "\n")
    os.replace(tmp, path)


def state(name):
    if name == "s7":
        with s7_lock:
            return {str(db): bytes(buf).hex() for db, buf in s7_dbs.items()}
    if name == "s7plus":
        out = {}
        for db in (1, 2):
            with open(os.path.join(STATE, name, f"db{db}.hex")) as f:
                out[str(db)] = f.read().strip()
        return out
    with open(os.path.join(STATE, name, MEMORY_FILE[name])) as f:
        return json.load(f)


class Api(BaseHTTPRequestHandler):
    def reply(self, code, body):
        data = json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def device(self, prefix):
        name = self.path[len(prefix):].split("?")[0]
        return name if name in ("s7", "s7plus", "ads", "fins", "cip") else None

    def do_GET(self):
        if self.path == "/healthz":
            return self.reply(200, "ok")
        name = self.device("/state/") if self.path.startswith("/state/") else None
        if not name:
            return self.reply(404, {"error": "GET /state/<s7|s7plus|ads|fins|cip>"})
        try:
            self.reply(200, state(name))
        except (OSError, ValueError) as e:
            self.reply(503, {"error": str(e)})

    def do_POST(self):
        name = self.device("/poke/") if self.path.startswith("/poke/") else None
        if not name:
            return self.reply(404, {"error": "POST /poke/<s7|s7plus|ads|fins|cip>"})
        length = int(self.headers.get("Content-Length") or 0)
        if length <= 0 or length > MAX_BODY:
            return self.reply(400, {"error": f"a body of 1..{MAX_BODY} bytes"})
        lines = [ln.strip() for ln in self.rfile.read(length).decode("utf-8", "replace").splitlines() if ln.strip()]
        try:
            s7_poke(lines) if name == "s7" else emulator_poke(name, lines)
        except (ValueError, KeyError, TimeoutError) as e:
            return self.reply(400, {"error": str(e)})
        self.reply(200, {"applied": len(lines)})

    def log_message(self, *args):
        pass


def stop(*_):
    raise KeyboardInterrupt


def main():
    # docker stop sends SIGTERM: stop the emulators with us
    signal.signal(signal.SIGTERM, stop)
    os.makedirs(STATE, exist_ok=True)
    start_emulators()
    srv = start_s7()
    api = ThreadingHTTPServer((HOST, PORTS["api"]), Api)
    print(f"plcsim: API on http://{HOST}:{PORTS['api']}", flush=True)
    threading.Thread(target=api.serve_forever, daemon=True).start()
    code = 1
    try:
        while all(c.poll() is None for c in children.values()):
            time.sleep(1)
        print("plcsim: an emulator stopped", flush=True)
    except KeyboardInterrupt:
        code = 0
    finally:
        for c in children.values():
            c.terminate()
        srv.stop()
        api.shutdown()
    sys.exit(code)


if __name__ == "__main__":
    main()
