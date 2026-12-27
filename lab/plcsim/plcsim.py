#!/usr/bin/env python3
"""The PLCs of the laptop lab's extrusion line (docs/deployment/laptop-lab.md), in one process.

Reads the line model (lab/line.json, $LINE_FILE) and starts one PLC per entry, listening on
$EMU_HOST (default 0.0.0.0) at the entry's port, with the repository's protocol emulators
(server/connectors/*/tests, $EMULATORS):

    kind     PLC                                         memory
    ads      TwinCAT 3 (the head PLC)                     the entry's symbols (GVL_Line.*)
    s7       S7comm, a python-snap7 server                DB1 (256 bytes)
    s7plus   S7CommPlus (optimized DBs)                   the emulator's "Data" and "Motor_DB"
    fins     Omron FINS/TCP                               D0..D399, CIO0..9, ...
    cip      Logix over EtherNet/IP                       the entry's tags
    modbus   (served by Node-RED, not here)

The API ($PLCSIM_API_PORT, default 8090) is what the Node-RED machine simulations use as the
PLC's I/O: they read the commands the line sends and write what the machine does.

    GET  /vars/<plc>      {"<variable>": value, ...} by the names of lab/line.json
    POST /power/<plc>     "off" or "on": the PLC goes away (connections reset, port closed) and
                          comes back with its memory cleared, as after a power cycle
    POST /vars/<plc>      {"<variable>": value, ...}: written into the PLC's memory
    POST /poke/<plc>      raw lines in the emulator's own format (s7: "<db> <offset> <hex>")
    GET  /healthz         ok

usage: plcsim.py [state dir]
"""
import json
import os
import signal
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import codec

HERE = os.path.dirname(os.path.abspath(__file__))
FIXTURES = os.environ.get("EMULATORS", os.path.join(HERE, "emulators"))
LINE = json.load(open(os.environ.get("LINE_FILE", os.path.join(HERE, "line.json"))))
STATE = sys.argv[1] if len(sys.argv) > 1 else "/tmp/plcsim"
HOST = os.environ.setdefault("EMU_HOST", "0.0.0.0")
API_PORT = int(os.environ.get("PLCSIM_API_PORT", 8090))
PORT_OFFSET = int(os.environ.get("PLCSIM_PORT_OFFSET", 0))  # to run beside a real lab, for tests
MAX_BODY = 64 * 1024
S7_DB_SIZE = 256

PLCS = {name: p for name, p in LINE["plcs"].items() if p["kind"] != "modbus"}
children = {}       # name -> Popen
powered_off = set()
s7 = {}             # name -> (server, {db: bytearray})
s7_lock = threading.Lock()


def sdir(name):
    d = os.path.join(STATE, name)
    os.makedirs(d, exist_ok=True)
    return d


def start(name, p):
    port = p["port"] + PORT_OFFSET
    if p["kind"] == "s7":
        from snap7.server import Server
        from snap7.type import SrvArea
        dbs = {1: bytearray(S7_DB_SIZE)}   # served as it is: a bytearray is not copied
        srv = Server()
        srv.register_area(SrvArea.DB, 1, dbs[1])
        srv.start(tcp_port=port)
        s7[name] = (srv, dbs)
    else:
        args = [sys.executable, os.path.join(FIXTURES, f"{p['kind']}_emulator.py"), str(port), sdir(name)]
        if p["kind"] == "ads":
            path = os.path.join(sdir(name), "symbols.json")
            json.dump(codec.ads_symbols(p["vars"]), open(path, "w"))
            args += ["--symbols", path]
        if p["kind"] == "cip":
            path = os.path.join(sdir(name), "tags.in.json")
            json.dump(codec.cip_tags(p["vars"]), open(path, "w"))
            args += ["--tags", path, "--path", p.get("path", "1,0")]
        children[name] = subprocess.Popen(args)
    print(f"plcsim: {name} ({p['kind']}, {p.get('vendor', '')}) on {HOST}:{port}", flush=True)


def power(name, on):
    """Switch a PLC off (its process or S7 server stops) or on again (started afresh)."""
    if not on and name not in powered_off:
        powered_off.add(name)
        if name in s7:
            s7.pop(name)[0].stop()
        else:
            children.pop(name).terminate()
    elif on and name in powered_off:
        powered_off.discard(name)
        for f in ("poke", "poke.tmp"):
            try:
                os.unlink(os.path.join(sdir(name), f))
            except FileNotFoundError:
                pass
        start(name, PLCS[name])
        threading.Thread(target=init_values, args=([name],), daemon=True).start()


def poke(name, lines):
    """The emulator applies its poke file and removes it: wait until the last one is gone."""
    if PLCS[name]["kind"] == "s7":
        with s7_lock:
            for line in lines:
                db, off, data = line.split()
                buf, data = s7[name][1][int(db)], bytes.fromhex(data)
                if int(off) < 0 or int(off) + len(data) > len(buf):
                    raise ValueError(f"DB{db}: offset {off} + {len(data)} bytes is past the end")
                buf[int(off):int(off) + len(data)] = data
        return
    path = os.path.join(sdir(name), "poke")
    for _ in range(200):
        if not os.path.exists(path):
            break
        time.sleep(0.01)
    else:
        raise TimeoutError(f"{name}: the emulator did not take the last change")
    with open(path + ".tmp", "w") as f:
        f.write("\n".join(lines) + "\n")
    os.replace(path + ".tmp", path)


def memory(name):
    if name in powered_off:
        raise OSError(f"{name} is switched off")
    kind = PLCS[name]["kind"]
    if kind == "s7":
        with s7_lock:
            return {db: bytes(buf) for db, buf in s7[name][1].items()}
    if kind == "s7plus":
        return {db: bytes.fromhex(open(os.path.join(sdir(name), f"db{db}.hex")).read().strip()) for db in (1, 2)}
    return json.load(open(os.path.join(sdir(name), "tags.json" if kind == "cip" else "mem.json")))


def read_vars(name):
    p, mem = PLCS[name], memory(name)
    out = {}
    for var, v in p["vars"].items():
        a = v["address"]
        if p["kind"] == "s7":
            db, off, typ, bit = codec.s7_spec(a)
            out[var] = codec.bytes_get(mem[db], off, typ, bit)
        elif p["kind"] == "s7plus":
            db, off, typ, bit = codec.S7PLUS[a]
            out[var] = codec.bytes_get(mem[db], off, typ, bit)
        elif p["kind"] == "ads":
            out[var] = codec.ads_get(mem[a], v["type"])
        elif p["kind"] == "fins":
            out[var] = codec.fins_get(mem, a)
        else:
            val = mem.get(codec.cip_name(a))
            out[var] = bool(val) if a.endswith(":BOOL") else round(val, 4) if isinstance(val, float) else val
    return out


def write_vars(name, values):
    p = PLCS[name]
    unknown = [k for k in values if k not in p["vars"]]
    if unknown:
        raise KeyError(f"{name} has no variable {', '.join(unknown)}")
    mem = memory(name) if p["kind"] in ("s7", "s7plus", "fins") else None
    lines = []
    for var, value in values.items():
        v = p["vars"][var]
        a = v["address"]
        if p["kind"] in ("s7", "s7plus"):
            db, off, typ, bit = codec.s7_spec(a) if p["kind"] == "s7" else codec.S7PLUS[a]
            off, data = codec.bytes_put(mem[db], off, typ, bit, value)
            if typ.lower() == "bool":   # the next bool in the same byte sees this one
                mem[db] = mem[db][:off] + data + mem[db][off + 1:]
            lines.append(f"{db} {off} {data.hex()}")
        elif p["kind"] == "ads":
            lines.append(f"{a} {codec.ads_hex(v['type'], value)}")
        elif p["kind"] == "fins":
            line = codec.fins_poke(mem, a, value)
            mem[line.split()[0]] = line.split()[1][:4]
            lines.append(line)
        else:
            lines.append(f"{codec.cip_name(a)} {json.dumps(value)}")
    if lines:
        poke(name, lines)
    return len(lines)


class Api(BaseHTTPRequestHandler):
    def reply(self, code, body):
        data = json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def plc(self, prefix):
        name = self.path[len(prefix):].split("?")[0] if self.path.startswith(prefix) else None
        return name if name in PLCS else None

    def body(self):
        length = int(self.headers.get("Content-Length") or 0)
        if length <= 0 or length > MAX_BODY:
            raise ValueError(f"a body of 1..{MAX_BODY} bytes")
        return self.rfile.read(length).decode("utf-8", "replace")

    def do_GET(self):
        if self.path == "/healthz":
            return self.reply(200, "ok")
        name = self.plc("/vars/")
        if not name:
            return self.reply(404, {"error": f"GET /vars/<{'|'.join(PLCS)}>"})
        try:
            self.reply(200, read_vars(name))
        except (OSError, ValueError, KeyError) as e:   # an emulator is still starting
            self.reply(503, {"error": str(e)})

    def do_POST(self):
        name = self.plc("/vars/") or self.plc("/poke/") or self.plc("/power/")
        if not name:
            return self.reply(404, {"error": f"POST /vars/<plc>, /poke/<plc> or /power/<plc>, plc one of {', '.join(PLCS)}"})
        try:
            body = self.body()
            if self.path.startswith("/power/"):
                if body.strip() not in ("on", "off"):
                    raise ValueError('a body of "on" or "off"')
                power(name, body.strip() == "on")
                return self.reply(200, {"off": sorted(powered_off)})
            if name in powered_off:
                raise OSError(f"{name} is switched off")
            if self.path.startswith("/vars/"):
                values = json.loads(body)
                if not isinstance(values, dict):
                    raise ValueError("a JSON object {variable: value}")
                n = write_vars(name, values)
            else:
                lines = [ln.strip() for ln in body.splitlines() if ln.strip()]
                poke(name, lines)
                n = len(lines)
        except (OSError, ValueError, KeyError, TimeoutError, TypeError) as e:
            return self.reply(400, {"error": str(e)})
        self.reply(200, {"applied": n})

    def log_message(self, *args):
        pass


def init_values(names=None):
    """The variables' "init" values, once the emulators answer."""
    for name, p in PLCS.items():
        if names is not None and name not in names:
            continue
        init = {k: v["init"] for k, v in p["vars"].items() if "init" in v}
        if not init or p["kind"] == "cip":   # cip tags start with them already
            continue
        for _ in range(100):
            try:
                memory(name)
                write_vars(name, init)
                break
            except (OSError, ValueError, KeyError):
                time.sleep(0.1)


def stop(*_):
    raise KeyboardInterrupt


def main():
    signal.signal(signal.SIGTERM, stop)   # docker stop: stop the emulators with us
    os.makedirs(STATE, exist_ok=True)
    for name, p in PLCS.items():
        start(name, p)
    init_values()
    api = ThreadingHTTPServer((HOST, API_PORT), Api)
    print(f"plcsim: API on http://{HOST}:{API_PORT}", flush=True)
    threading.Thread(target=api.serve_forever, daemon=True).start()
    code = 1
    try:
        while all(c.poll() is None for c in list(children.values())):
            time.sleep(1)
        print("plcsim: an emulator stopped", flush=True)
    except KeyboardInterrupt:
        code = 0
    finally:
        for c in list(children.values()):
            c.terminate()
        for srv, _ in list(s7.values()):
            srv.stop()
        api.shutdown()
    sys.exit(code)


if __name__ == "__main__":
    main()
