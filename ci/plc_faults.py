#!/usr/bin/env python3
"""Shop-floor faults against the PLC connectors: s7, s7plus, ads, fins, melsec, keyence, panasonic, saia, unitronics,
cip, modbus, bacnet and pccc.

Starts the server with one connector and one bridge per PLC kind, each PLC behind a TCP proxy this
script controls, and a counter in every PLC that changes every 100 ms. Then, PLC by PLC, it
injects faults and measures from the gateway's REST API (BACnet is UDP: its proxy forwards datagrams, and
"reset" has no connection to reset):

    cable     the proxy stops forwarding; connections stay open (a pulled cable, a dead switch)
    reset     the proxy resets every connection (a switch reboot, a firewall timeout)
    off       connections reset and new ones refused (PLC powered off)
    slow      200 ms more latency each way (a congested or radio link)
    restart   the PLC process is restarted, its memory and sessions lost
    mode      the PLC leaves RUN (ads STOP, fins PROGRAM, melsec STOP, keyence, panasonic and cip PROGRAM, s7 STOP,
              saia STOP, bacnet non-operational, pccc PROGRAM), where the emulator can
    fault     a major controller fault (cip, pccc)

For every fault it checks:
    - detection: within DETECT_S the counter is no longer reported "good" (no stale good values);
    - isolation: every other PLC's counter keeps updating while this one is down;
    - writes: a write to this PLC during the fault answers within WRITE_S (an error is fine, a hang is not);
    - recovery: within RECOVER_S after the fault ends, the counter is good and moving again;
    - the API answers within API_S throughout.

usage: plc_faults.py <opcua-server binary> <workdir> [plc ...]
       (Python with python-snap7 3.8 and s7commplus 0.9; ports 15500-15599)
"""
import json, os, socket, struct, subprocess, sys, threading, time, urllib.request, urllib.error

HERE = os.path.dirname(os.path.abspath(__file__))
CONNECTORS = os.path.join(HERE, "..", "server", "connectors")
BIN, WORK = sys.argv[1], sys.argv[2]
ONLY = sys.argv[3:]
API, TOKEN = 15580, "faults-token"
DETECT_S, RECOVER_S, WRITE_S, API_S, FAULT_S = 6.0, 12.0, 6.0, 1.0, 6.0
PLCS = {  # name: (emulator port, proxy port)
    "s7": (15502, 15512), "s7plus": (15503, 15513), "ads": (15504, 15514),
    "fins": (15505, 15515), "cip": (15506, 15516), "modbus": (15507, 15517), "melsec": (15508, 15518),
    "bacnet": (15509, 15519), "pccc": (15510, 15520), "keyence": (15511, 15521),
    "panasonic": (15523, 15533), "saia": (15524, 15534), "unitronics": (15525, 15535),
}
FAILS, ROWS = [], []


# ---------------------------------------------------------------- the proxy
class Proxy(threading.Thread):
    def __init__(self, listen, target):
        super().__init__(daemon=True)
        self.listen, self.target, self.mode, self.lock, self.conns = listen, target, "pass", threading.Lock(), []
        self.srv = socket.socket(); self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind(("127.0.0.1", listen)); self.srv.listen(16)

    def run(self):
        while True:
            c, _ = self.srv.accept()
            if self.mode == "off":
                self._rst(c); continue
            try:
                u = socket.create_connection(("127.0.0.1", self.target), timeout=2)
            except OSError:
                self._rst(c); continue
            with self.lock:
                self.conns.append((c, u))
            for a, b in ((c, u), (u, c)):
                threading.Thread(target=self._pump, args=(a, b), daemon=True).start()

    def _pump(self, a, b):
        try:
            while True:
                d = a.recv(65536)
                if not d:
                    break
                while self.mode == "cable":
                    time.sleep(0.05)
                if self.mode == "slow":
                    time.sleep(0.2)
                b.sendall(d)
        except OSError:
            pass
        for s in (a, b):
            try: s.close()
            except OSError: pass

    @staticmethod
    def _rst(s):
        s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0)); s.close()

    def reset_all(self):
        with self.lock:
            conns, self.conns = self.conns, []
        for c, u in conns:
            for s in (c, u):
                try: self._rst(s)
                except OSError: pass


class UdpProxy(threading.Thread):
    """The same faults for a UDP device: datagrams are forwarded, dropped (cable, off) or delayed (slow)."""

    def __init__(self, listen, target):
        super().__init__(daemon=True)
        self.target, self.mode, self.ups, self.lock = target, "pass", {}, threading.Lock()
        self.srv = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); self.srv.bind(("127.0.0.1", listen))

    def run(self):
        while True:
            d, peer = self.srv.recvfrom(65536)
            with self.lock:
                u = self.ups.get(peer)
                if u is None:
                    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.connect(("127.0.0.1", self.target))
                    self.ups[peer] = u
                    threading.Thread(target=self._back, args=(u, peer), daemon=True).start()
            self._send(lambda: u.send(d))

    def _back(self, u, peer):
        while True:
            try: d = u.recv(65536)
            except OSError: time.sleep(0.05); continue
            self._send(lambda: self.srv.sendto(d, peer))

    def _send(self, f):
        if self.mode in ("cable", "off"): return
        if self.mode == "slow": time.sleep(0.2)
        try: f()
        except OSError: pass

    def reset_all(self):
        pass


# ---------------------------------------------------------------- the PLCs
class Plcs:
    """The emulators (subprocesses), a python-snap7 server and a pymodbus server (threads), and a
    counter that every PLC gets every 100 ms."""

    def __init__(self):
        self.procs, self.count, self.s7 = {}, 0, None
        for name in ("s7plus", "ads", "fins", "cip", "melsec", "keyence", "panasonic", "saia", "unitronics", "bacnet", "pccc"):
            self.start(name)
        self.start_s7(); self.start_modbus()
        threading.Thread(target=self.tick, daemon=True).start()

    def sdir(self, name):
        d = os.path.join(WORK, name); os.makedirs(d, exist_ok=True); return d

    def start(self, name):
        args = [sys.executable, os.path.join(CONNECTORS, name, "tests", f"{name}_emulator.py"), str(PLCS[name][0]), self.sdir(name)]
        self.procs[name] = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=open(os.path.join(WORK, name + ".log"), "a"))

    def stop(self, name):
        if name == "s7":
            self.s7.stop(); self.s7 = None; return
        if name == "modbus":
            self.mb_stop(); return
        p = self.procs.pop(name); p.kill(); p.wait()
        for f in ("poke", "mode", "state", "fault", "mute"):
            try: os.unlink(os.path.join(self.sdir(name), f))
            except FileNotFoundError: pass

    def restart(self, name):
        if name == "s7": self.start_s7()
        elif name == "modbus": self.start_modbus()
        else: self.start(name)

    def start_s7(self):
        from snap7.server import Server
        from snap7.type import SrvArea
        self.db1 = bytearray(64)
        self.s7 = Server(); self.s7.register_area(SrvArea.DB, 1, self.db1); self.s7.start(tcp_port=PLCS["s7"][0])

    def start_modbus(self):
        """A minimal Modbus TCP server: holding registers, function codes 3, 6 and 16."""
        self.hr = getattr(self, "hr", [0] * 64)
        srv = socket.socket(); srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", PLCS["modbus"][0])); srv.listen(8)
        self.mb, self.mb_conns = srv, []

        def serve(c):
            try:
                while True:
                    h = c.recv(7, socket.MSG_WAITALL)
                    if len(h) < 7: break
                    tid, _, ln, uid = struct.unpack(">HHHB", h)
                    pdu = c.recv(ln - 1, socket.MSG_WAITALL)
                    fc, addr = pdu[0], struct.unpack(">H", pdu[1:3])[0]
                    if fc == 3:
                        n = struct.unpack(">H", pdu[3:5])[0]
                        out = bytes([fc, 2 * n]) + b"".join(struct.pack(">H", self.hr[addr + i] & 0xFFFF) for i in range(n))
                    elif fc == 6:
                        self.hr[addr] = struct.unpack(">H", pdu[3:5])[0]; out = pdu[:5]
                    elif fc == 16:
                        n = struct.unpack(">H", pdu[3:5])[0]
                        for i in range(n): self.hr[addr + i] = struct.unpack(">H", pdu[6 + 2 * i:8 + 2 * i])[0]
                        out = pdu[:5]
                    else:
                        out = bytes([fc | 0x80, 1])
                    c.sendall(struct.pack(">HHHB", tid, 0, len(out) + 1, uid) + out)
            except (OSError, IndexError, struct.error):
                pass
            c.close()

        def accept():
            while True:
                try: c, _ = srv.accept()
                except OSError: return
                self.mb_conns.append(c)
                threading.Thread(target=serve, args=(c,), daemon=True).start()
        threading.Thread(target=accept, daemon=True).start()

    def mb_stop(self):
        self.mb.close()
        for c in self.mb_conns:
            try: c.shutdown(socket.SHUT_RDWR); c.close()
            except OSError: pass

    def poke(self, name, line):
        p = os.path.join(self.sdir(name), "poke")
        if name in self.procs and not os.path.exists(p):
            with open(p + ".tmp", "w") as f: f.write(line + "\n")
            os.replace(p + ".tmp", p)

    def tick(self):
        while True:
            self.count += 1; n = self.count
            if self.s7 is not None: self.db1[0:4] = struct.pack(">i", n)
            self.hr[0] = n & 0xFFFF
            self.poke("s7plus", f"1 4 {struct.pack('>h', n % 32000).hex()}")
            self.poke("ads", f"MAIN.counter {struct.pack('<i', n).hex()}")
            self.poke("fins", f"D0 {struct.pack('>H', n & 0xFFFF).hex()}")
            self.poke("melsec", f"D0 {struct.pack('<H', n & 0xFFFF).hex()}")
            self.poke("keyence", f"DM0 {n & 0xFFFF}")
            self.poke("panasonic", f"D0 {n & 0xFFFF}")
            self.poke("saia", f"R0 {n}")
            self.poke("unitronics", f"MI0 {n & 0x7FFF}")
            self.poke("bacnet", f"av:0 {n}")
            self.poke("pccc", f"N7:0 {n % 32000}")
            self.poke("cip", f"Count {n}")
            time.sleep(0.1)

    def set_mode(self, name, on):
        """The PLC leaves RUN (on) or goes back to RUN; False when the emulator cannot."""
        d = self.sdir(name)
        files = {"ads": ("state", "6"), "fins": ("mode", "0"), "cip": ("mode", "program"), "melsec": ("mode", "2"), "keyence": ("mode", "0"), "panasonic": ("mode", "0"), "saia": ("mode", "S"), "bacnet": ("status", "4"),
                 "pccc": ("mode", "program")}
        if name == "s7" and self.s7:
            self.s7.set_cpu_status(4 if on else 8); return True
        if name not in files: return False
        f, v = files[name]
        if on: open(os.path.join(d, f), "w").write(v)
        elif name == "ads": open(os.path.join(d, f), "w").write("run")
        else:
            try: os.unlink(os.path.join(d, f))
            except FileNotFoundError: pass
        return True

    def set_fault(self, name, on):
        if name not in ("cip", "pccc"): return False
        p = os.path.join(self.sdir(name), "fault")
        if on: open(p, "w").close()
        elif os.path.exists(p): os.unlink(p)
        return True


# ---------------------------------------------------------------- the gateway
def config():
    rc = {"initial_ms": 1000, "max_ms": 60000}
    conn = lambda kind, port, **kw: {"kind": kind, "config": dict(host="127.0.0.1", port=port, poll_interval_ms=250, reconnect=rc, **kw)}
    c = {"s7": conn("s7", PLCS["s7"][1], rack=0, slot=1, cpu_state_check_ms=1000),
         "s7plus": conn("s7plus", PLCS["s7plus"][1], tls=False),
         "ads": conn("ads", PLCS["ads"][1], ams_net_id="127.0.0.1.1.1", state_check_ms=1000),
         "fins": conn("fins", PLCS["fins"][1], status_interval_ms=1000),
         "cip": conn("cip", PLCS["cip"][1], status_interval_ms=1000),
         "melsec": conn("melsec", PLCS["melsec"][1], status_interval_ms=1000),
         "keyence": conn("keyence", PLCS["keyence"][1], status_interval_ms=1000),
         "panasonic": conn("panasonic", PLCS["panasonic"][1], status_interval_ms=1000),
         "saia": conn("saia", PLCS["saia"][1], status_interval_ms=1000),
         "unitronics": conn("unitronics", PLCS["unitronics"][1]),
         "bacnet": conn("bacnet", PLCS["bacnet"][1], status_interval_ms=1000, device_instance=1234),
         "pccc": conn("pccc", PLCS["pccc"][1], status_interval_ms=1000),
         "modbus": conn("modbus", PLCS["modbus"][1])}
    points = {"s7": [("Counter", "DB1.DBD0:dint", "int32"), ("Set", "DB1.DBD4:dint", "int32")],
              "s7plus": [("Counter", "Data.count", "int16"), ("Set", "Data.setpoint", "double")],
              "ads": [("Counter", "MAIN.counter", "int32"), ("Set", "GVL.setpoint", "double")],
              "fins": [("Counter", "D0", "uint16"), ("Set", "D200:int16", "int16")],
              "cip": [("Counter", "Count:DINT", "int32"), ("Set", "Setpoint:DINT", "int32")],
              "melsec": [("Counter", "D0:uint16", "uint16"), ("Set", "D200", "int16")],
              "keyence": [("Counter", "DM0", "uint16"), ("Set", "DM200:int16", "int16")],
              "panasonic": [("Counter", "DT0", "uint16"), ("Set", "DT200:int16", "int16")],
              "saia": [("Counter", "R0", "int32"), ("Set", "R200", "int32")],
              "unitronics": [("Counter", "MI0", "int16"), ("Set", "MI200", "int16")],
              "bacnet": [("Counter", "av:0", "float"), ("Set", "av:1", "float")],
              "pccc": [("Counter", "N7:0", "int16"), ("Set", "N7:1", "int16")],
              "modbus": [("Counter", "hr/0", "uint16"), ("Set", "hr/10", "uint16")]}
    bridges = []
    for k, pts in points.items():
        ps = [{"name": n, "address": a, "datatype": t, **({"writable": True} if n == "Set" else {})} for n, a, t in pts]
        if k == "modbus":
            for p in ps: p.pop("datatype")
        bridges.append({"id": f"{k}-in", "type": f"{k}-to-opcua", "target": {"root": "F"},
                        "source": {"connector": k, "points": ps}})
    return {"hub": {"listen": f"127.0.0.1:{API}", "persist": False, "auth": {"tokens": [{"name": "a", "role": "admin", "token_env": "FAULTS_TOKEN"}]},
                    "connectors": [{"id": k, **v} for k, v in c.items()], "tags": [], "routes": [], "bridges": bridges}}


def api(method, path, body=None, timeout=API_S * 10):
    req = urllib.request.Request(f"http://127.0.0.1:{API}/api/v1{path}", method=method,
                                 data=json.dumps(body).encode() if body is not None else None,
                                 headers={"Authorization": f"Bearer {TOKEN}", "Content-Type": "application/json"})
    t0 = time.monotonic()
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, json.loads(r.read() or b"null"), time.monotonic() - t0
    except urllib.error.HTTPError as e:
        return e.code, None, time.monotonic() - t0
    except OSError:
        return 0, None, time.monotonic() - t0


class Watch(threading.Thread):
    """Samples every counter tag every 100 ms: (time, value, quality) per PLC."""

    def __init__(self):
        super().__init__(daemon=True)
        self.hist = {k: [] for k in PLCS}; self.slow_api = 0.0

    def run(self):
        while True:
            try:
                st, body, dt = api("GET", "/tags?prefix=F/&limit=100", timeout=5)
            except OSError:
                st, body, dt = 0, None, 5
            self.slow_api = max(self.slow_api, dt)
            now = time.monotonic()
            for t in (body or {}).get("items", []):
                parts = t["name"].split("/")
                if len(parts) == 3 and parts[2] == "Counter":
                    self.hist[parts[1]].append((now, t["value"], t["quality"]))
            time.sleep(0.1)

    def fresh(self, k, since, window=1.5):
        """good and changed within the last `window` seconds (and after `since`)"""
        h = [x for x in self.hist[k] if x[0] >= max(since, time.monotonic() - window)]
        return len(h) >= 2 and h[-1][2] == "good" and len({x[1] for x in h}) > 1


def failed_writes(plc):
    _, b, _ = api("GET", f"/bridges/{plc}-in")
    return {(w.get("ts"), w.get("message")) for w in (b or {}).get("warnings", []) if w.get("code") == "write_failed"}


def wait(cond, limit):
    t0 = time.monotonic()
    while time.monotonic() - t0 < limit:
        if cond(): return time.monotonic() - t0
        time.sleep(0.1)
    return None


def scenario(name, plc, start, end, plcs, w, proxies):
    t0 = time.monotonic()
    start()
    # detection: no "good" counter for this PLC (the value may freeze, but must not stay good)
    if name in ("slow", "reset"):
        det = None
    else:
        det = wait(lambda: (w.hist[plc] and w.hist[plc][-1][2] != "good") or
                   (name in ("mode", "fault") and w.hist[plc] and w.hist[plc][-1][2] != "good"), DETECT_S)
    # write during the fault: it must either reach the PLC or fail visibly, and a failed write must
    # never reach the PLC later (a setpoint from minutes ago applied when the link comes back)
    val = 100 + len(ROWS)
    before = failed_writes(plc)
    ws, _, wdt = api("PUT", f"/tags/F/{plc}/Set/value", {"value": val}, timeout=WRITE_S + 5)
    # isolation: the others keep moving
    time.sleep(max(0.0, FAULT_S - (time.monotonic() - t0)))
    stalled = [k for k in PLCS if k != plc and k in w.hist and w.hist[k] and not w.fresh(k, t0)]
    t1 = time.monotonic()
    end()
    rec = wait(lambda: w.fresh(plc, t1, 1.0), RECOVER_S)
    time.sleep(WRITE_S)  # past write_back.timeout_ms, and the PLC has been back for a while
    failed = len(failed_writes(plc) - before) > 0
    _, tag, _ = api("GET", f"/tags/F/{plc}/Set")
    landed = (tag or {}).get("value") == val
    wres = "STALE" if failed and landed else "failed" if failed else "applied" if landed else "LOST"
    if wres == "STALE": FAILS.append(f"{plc}/{name}: a write reported as failed reached the PLC later")
    if wres == "LOST": FAILS.append(f"{plc}/{name}: a write neither reached the PLC nor failed")
    ok_det = det is not None or name in ("slow", "reset")
    ok_slow = name != "slow" or w.fresh(plc, t0, 2.0)
    row = (plc, name, "-" if det is None else f"{det:.1f}s", f"{ws} {wres}",
           "none" if not stalled else ",".join(stalled), "-" if rec is None else f"{rec:.1f}s")
    ROWS.append(row)
    if not ok_det: FAILS.append(f"{plc}/{name}: still 'good' {DETECT_S}s into the fault")
    if not ok_slow: FAILS.append(f"{plc}/{name}: values stopped under 200 ms latency")
    if wdt > WRITE_S: FAILS.append(f"{plc}/{name}: a write took {wdt:.1f}s")
    if stalled: FAILS.append(f"{plc}/{name}: other PLCs stalled: {stalled}")
    if rec is None: FAILS.append(f"{plc}/{name}: not back {RECOVER_S}s after the fault ended")
    time.sleep(1.0)


def main():
    os.makedirs(WORK, exist_ok=True)
    plcs = Plcs()
    proxies = {k: (UdpProxy if k in ("bacnet", "saia") else Proxy)(p, e) for k, (e, p) in PLCS.items()}
    for p in proxies.values(): p.start()
    with open(os.path.join(WORK, "faults.json"), "w") as f: json.dump(config(), f)
    srv = subprocess.Popen([BIN, "-c", os.path.join(WORK, "faults.json"), "--set", "endpoint.port=15581",
                            "--set", "discovery.mdns_enabled=false", "--set", f"security.auto_cert.dir={WORK}/pki"],
                           env=dict(os.environ, FAULTS_TOKEN=TOKEN), stdout=open(os.path.join(WORK, "server.log"), "w"), stderr=subprocess.STDOUT)
    w = Watch()
    try:
        if wait(lambda: api("GET", "/connectors")[0] == 200, 20) is None: sys.exit("the server did not come up")
        w.start()
        if wait(lambda: all(w.fresh(k, 0) for k in PLCS), 20) is None:
            sys.exit("not every PLC is live: " + ", ".join(f"{k} {w.hist[k][-3:]}" for k in PLCS if not w.fresh(k, 0)))
        for plc in ONLY or PLCS:
            px = proxies[plc]
            def setm(m): px.mode = m
            scenario("cable", plc, lambda: setm("cable"), lambda: setm("pass"), plcs, w, proxies)
            scenario("reset", plc, px.reset_all, lambda: None, plcs, w, proxies)
            scenario("off", plc, lambda: (setm("off"), px.reset_all()), lambda: setm("pass"), plcs, w, proxies)
            scenario("slow", plc, lambda: setm("slow"), lambda: setm("pass"), plcs, w, proxies)
            scenario("restart", plc, lambda: (plcs.stop(plc), px.reset_all()), lambda: plcs.restart(plc), plcs, w, proxies)
            if plcs.set_mode(plc, False):
                scenario("mode", plc, lambda: plcs.set_mode(plc, True), lambda: plcs.set_mode(plc, False), plcs, w, proxies)
            if plcs.set_fault(plc, False):
                scenario("fault", plc, lambda: plcs.set_fault(plc, True), lambda: plcs.set_fault(plc, False), plcs, w, proxies)
            if srv.poll() is not None: FAILS.append(f"the server exited ({srv.returncode})"); break
    finally:
        srv.terminate(); srv.wait(10)
        for p in plcs.procs.values(): p.kill()
    print(f"{'plc':8}{'fault':9}{'detected':10}{'write':16}{'others stalled':16}recovered")
    for r in ROWS: print(f"{r[0]:8}{r[1]:9}{r[2]:10}{r[3]:16}{r[4]:16}{r[5]}")
    print(f"slowest API answer: {w.slow_api:.2f}s")
    if w.slow_api > API_S: FAILS.append(f"the API took {w.slow_api:.2f}s")
    print("\n".join(["FAIL " + f for f in FAILS]) or "all fault checks passed")
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()
