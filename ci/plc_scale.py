#!/usr/bin/env python3
"""PLC connectors at scale: many PLCs of every kind, about 100,000 tags, one gateway.

Starts PLCS PLCs each of s7 (python-snap7 servers), ads, fins, cip (the emulators) and modbus (a
small server in a child process), each with TAGS REAL values and a Clock, plus PLCS s7plus PLCs
(the emulator's fixed blocks, about ten variables each). The gateway gets one connector and one
bridge per PLC, all polled every POLL ms (ads with sum reads, `mode: poll`). Every second a share
CHANGE of the values in every PLC changes, and every PLC's Clock is set to the wall clock (ms).

It measures, from outside the server:
    startup     the time until every PLC's first, middle, last value and Clock are good
    freshness   now - Clock for every PLC, sampled every 0.37 s: how old a value the gateway serves
    load        the server's CPU (one core = 100 %), RSS and threads over the steady phase
    API         latencies of a value read, a 24-tag batch read, a 1,000-tag page, a full
                list of every tag, and a write until the PLC has it (s7)
    OPC UA      (with asyncua) browse of one PLC's folder, a read of 1,000 values, and the
                notifications a 1,000-item subscription gets per second
and writes <workdir>/report.json.

usage: plc_scale.py <opcua-server binary> <workdir> [--plcs N] [--tags T] [--poll MS]
                    [--seconds S] [--change F] [--kinds s7,ads,fins,cip,modbus,s7plus]
       (Python with python-snap7 3.8 and s7commplus 0.9, optionally asyncua; ports 16000-16999.
       Use a release build: a debug or sanitizer build measures the build.)
"""
import argparse, json, os, random, socket, struct, subprocess, sys, threading, time, urllib.error, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
CONNECTORS = os.path.join(HERE, "..", "server", "connectors")
API, UA, TOKEN = 16080, 16840, "scale-token"
BASE = {"s7": 16100, "ads": 16200, "fins": 16300, "cip": 16400, "modbus": 16500, "s7plus": 16600}
S7PLUS = [("Temperature", "Data.temperature", "float"), ("Count", "Data.count", "int16"),
          ("Running", "Data.running", "bool"), ("Setpoint", "Data.setpoint", "float"),
          ("Clock", "Data.big", "int32"), ("Levels1", "Data.levels[1]", "int16"),
          ("Rpm", "Data.motor.rpm", "uint32"), ("Speed", "Motor_DB.speed", "float"),
          ("Enabled", "Motor_DB.enabled", "bool"), ("Grid", "Data.grid[0,1]", "int16")]


def now_ms():
    return int(time.time() * 1000) % 2**31


def cdab(b):
    return b[2:] + b[:2]


def rnd():
    return random.uniform(-1000.0, 1000.0)


# ---------------------------------------------------------------- Modbus servers (a child process)
def serve_modbus(ports, regs, tags, change):
    """FC 3 and 16 on every port; the child changes its own values and Clock, as the PLC would."""
    banks = {p: bytearray(2 * regs) for p in ports}

    def serve(c, mem):
        try:
            while True:
                h = c.recv(7, socket.MSG_WAITALL)
                if len(h) < 7: break
                tid, _, ln, uid = struct.unpack(">HHHB", h)
                pdu = c.recv(ln - 1, socket.MSG_WAITALL)
                fc, a = pdu[0], struct.unpack(">H", pdu[1:3])[0]
                n = struct.unpack(">H", pdu[3:5])[0]
                if fc == 3 and a + n <= regs:
                    out = bytes([3, 2 * n]) + bytes(mem[2 * a:2 * (a + n)])
                elif fc == 16 and a + n <= regs:
                    mem[2 * a:2 * (a + n)] = pdu[6:6 + 2 * n]; out = pdu[:5]
                else:
                    out = bytes([fc | 0x80, 2])
                c.sendall(struct.pack(">HHHB", tid, 0, len(out) + 1, uid) + out)
        except (OSError, struct.error, IndexError):
            pass
        c.close()

    def listen(p):
        s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind(("127.0.0.1", p)); s.listen(8)
        while True:
            c, _ = s.accept()
            threading.Thread(target=serve, args=(c, banks[p]), daemon=True).start()

    for p in ports:
        threading.Thread(target=listen, args=(p,), daemon=True).start()
    k, last = max(1, int(tags * change)), 0.0
    while True:
        t = time.time()
        for mem in banks.values():
            struct.pack_into(">i", mem, 4 * tags, now_ms())
            if t - last >= 1.0:
                for i in random.sample(range(tags), k): struct.pack_into(">f", mem, 4 * i, rnd())
        if t - last >= 1.0: last = t
        time.sleep(0.05)


# ---------------------------------------------------------------- the PLCs
class Plcs:
    def __init__(self, o, work):
        self.o, self.work, self.procs, self.s7 = o, work, [], {}
        n, t = o.plcs, o.tags
        self.names = {k: [f"{k}-{i + 1}" for i in range(n)] for k in o.kinds}
        # written once, before any emulator reads them
        sym, tf = os.path.join(work, "ads_symbols.json"), os.path.join(work, "cip_tags.json")
        with open(sym, "w") as f: json.dump([["Bench.clock", "DINT"]], f)
        with open(tf, "w") as f: json.dump([[f"V{j}", "REAL", 0.0] for j in range(t)] + [["Clock", "DINT", 0]], f)
        for i, name in enumerate(self.names.get("ads", [])):
            self.spawn("ads", name, BASE["ads"] + i, ["--bulk", "Bulk", str(t), "--symbols", sym, "--max-notes", "10"])
        for i, name in enumerate(self.names.get("fins", [])):
            self.spawn("fins", name, BASE["fins"] + i, [])
        for i, name in enumerate(self.names.get("cip", [])):
            self.spawn("cip", name, BASE["cip"] + i, ["--tags", tf])
        for i, name in enumerate(self.names.get("s7plus", [])):
            self.spawn("s7plus", name, BASE["s7plus"] + i, [])
        if "s7" in o.kinds:
            from snap7.server import Server
            from snap7.type import SrvArea
            for i, name in enumerate(self.names["s7"]):
                db = bytearray(4 * t + 8); srv = Server(log=False)
                srv.register_area(SrvArea.DB, 1, db); srv.start(tcp_port=BASE["s7"] + i)
                self.s7[name] = (srv, db)
        if "modbus" in o.kinds:
            ports = ",".join(str(BASE["modbus"] + i) for i in range(n))
            self.procs.append(subprocess.Popen([sys.executable, __file__, "--serve-modbus", ports, str(2 * t + 4), str(t), str(o.change)]))
        threading.Thread(target=self.tick, daemon=True).start()

    def sdir(self, name):
        d = os.path.join(self.work, name); os.makedirs(d, exist_ok=True); return d

    def spawn(self, kind, name, port, extra):
        log = open(os.path.join(self.work, name + ".log"), "w")
        self.procs.append(subprocess.Popen([sys.executable, os.path.join(CONNECTORS, kind, "tests", f"{kind}_emulator.py"), str(port), self.sdir(name)] + extra,
                                           stdout=subprocess.DEVNULL, stderr=log))
        self.procs[-1].plc = name

    def dead(self):
        """PLCs whose process has exited: the run would measure a missing PLC."""
        return [getattr(p, "plc", "modbus") for p in self.procs if p.poll() is not None]

    def poke(self, name, lines):
        p = os.path.join(self.sdir(name), "poke")
        if os.path.exists(p): return  # the emulator has not taken the last one yet
        with open(p + ".tmp", "w") as f: f.write("\n".join(lines) + "\n")
        os.replace(p + ".tmp", p)

    def tick(self):
        """Clock every 100 ms, CHANGE of the values every second."""
        t, k, last = self.o.tags, max(1, int(self.o.tags * self.o.change)), 0.0
        self.tick_gaps, prev = [], time.monotonic()
        while True:
            m = time.monotonic(); self.tick_gaps.append(m - prev); prev = m  # the rig's own lag
            c, full = now_ms(), time.time() - last >= 1.0
            if full: last = time.time()
            for name, (_, db) in self.s7.items():
                struct.pack_into(">i", db, 4 * t, c)
                if full:
                    for i in random.sample(range(t), k): struct.pack_into(">f", db, 4 * i, rnd())
            for name in self.names.get("ads", []):
                ls = [f"Bench.clock {struct.pack('<i', c).hex()}"]
                if full: ls += [f"Bulk.v{i} {struct.pack('<f', rnd()).hex()}" for i in random.sample(range(t), k)]
                self.poke(name, ls)
            for name in self.names.get("fins", []):
                ls = [f"D{2 * t} {cdab(struct.pack('>i', c)).hex()}"]  # fins' default order: low word first
                if full: ls += [f"D{2 * i} {cdab(struct.pack('>f', rnd())).hex()}" for i in random.sample(range(t), k)]
                self.poke(name, ls)
            for name in self.names.get("cip", []):
                ls = [f"Clock {c}"]
                if full: ls += [f"V{i} {rnd():.3f}" for i in random.sample(range(t), k)]
                self.poke(name, ls)
            for name in self.names.get("s7plus", []):
                self.poke(name, [f"1 268 {struct.pack('>i', c).hex()}"] + ([f"1 0 {struct.pack('>f', rnd()).hex()}"] if full else []))
            time.sleep(0.1)

    def stop(self):
        for p in self.procs: p.kill()
        for srv, _ in self.s7.values(): srv.stop()


# ---------------------------------------------------------------- the gateway
def config(o, plcs):
    t, poll, conns, bridges = o.tags, o.poll, [], []
    rc = {"initial_ms": 1000, "max_ms": 10000}
    for kind, names in plcs.names.items():
        for i, name in enumerate(names):
            port = BASE[kind] + i
            cfg = {"host": "127.0.0.1", "port": port, "poll_interval_ms": poll, "reconnect": rc}
            cfg.update({"s7": {"rack": 0, "slot": 1}, "s7plus": {"tls": False}, "ads": {"ams_net_id": "127.0.0.1.1.1"},
                        "cip": {}, "fins": {}, "modbus": {}}[kind])
            conns.append({"id": name, "kind": kind, "config": cfg})
            if kind == "s7plus":
                pts = [{"name": n, "address": a, "datatype": d} for n, a, d in S7PLUS]
            else:
                addr = {"s7": lambda j: f"DB1.DBD{4 * j}:real", "ads": lambda j: f"Bulk.v{j}",
                        "fins": lambda j: f"D{2 * j}:float32", "cip": lambda j: f"V{j}",
                        "modbus": lambda j: f"hr/{2 * j}:float32"}[kind]
                clock = {"s7": f"DB1.DBD{4 * t}:dint", "ads": "Bench.clock", "fins": f"D{2 * t}:int32",
                         "cip": "Clock", "modbus": f"hr/{2 * t}:int32"}[kind]
                pts = [{"name": f"V{j}", "address": addr(j), "datatype": "float"} for j in range(t)]
                pts.append({"name": "Clock", "address": clock, "datatype": "int32"})
                if kind == "s7": pts[0]["writable"] = True
                if kind == "modbus":
                    for p in pts: p.pop("datatype")
            src = {"connector": name, "points": pts}
            if kind == "ads": src["mode"] = "poll"
            bridges.append({"id": f"{name}-in", "type": f"{kind}-to-opcua", "source": src, "target": {"root": "B"}})
    return {"endpoint": {"port": UA}, "security": {"policies": ["None"]}, "auth": {"anonymous": True},
            "discovery": {"mdns_enabled": False}, "demo": {"methods": False, "events": False}, "log": {"level": "warn"},
            "hub": {"listen": f"127.0.0.1:{API}", "persist": False,
                    "auth": {"tokens": [{"name": "a", "role": "admin", "token_env": "SCALE_TOKEN"}]},
                    "connectors": conns, "tags": [], "routes": [], "bridges": bridges}}


def api(method, path, body=None, timeout=30):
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


def proc_stat(pid):
    with open(f"/proc/{pid}/stat") as f: s = f.read().rsplit(")", 1)[1].split()
    rss = threads = 0
    with open(f"/proc/{pid}/status") as f:
        for line in f:
            if line.startswith("VmRSS:"): rss = int(line.split()[1]) // 1024
            if line.startswith("Threads:"): threads = int(line.split()[1])
    return (int(s[11]) + int(s[12])) / os.sysconf("SC_CLK_TCK"), rss, threads


def machine_busy():
    """(busy, total) jiffies of all CPUs: is the machine, not the server, the limit?"""
    with open("/proc/stat") as f: v = [int(x) for x in f.readline().split()[1:]]
    return sum(v) - v[3] - v[4], sum(v)


def pct(v, q):
    v = sorted(v); return v[min(len(v) - 1, int(q * len(v)))] if v else None


def summary(v):
    return {"n": len(v), "p50": pct(v, 0.5), "p95": pct(v, 0.95), "max": max(v) if v else None}


def reads(names):
    _, b, dt = api("POST", "/tags/values", {"reads": names})
    return {r.get("name"): r for r in (b or {}).get("results", [])}, dt


# ---------------------------------------------------------------- OPC UA (optional)
def opcua(o, plc, seconds):
    try:
        import asyncio
        from asyncua import Client, ua
    except ImportError:
        return {"skipped": "asyncua not installed"}

    async def run():
        res = {}
        async with Client(f"opc.tcp://127.0.0.1:{UA}", timeout=30) as c:
            ns = await c.get_namespace_index("urn:opcua-server:hub")  # nsu= is resolved by the client
            folder = c.get_node(f"ns={ns};s=folder:B/{plc}")
            t0 = time.monotonic(); kids = await folder.get_children(); res["browse_folder_s"] = round(time.monotonic() - t0, 3)
            res["browse_children"] = len(kids)
            nodes = [c.get_node(f"ns={ns};s=B/{plc}/V{j}") for j in range(min(1000, o.tags))]
            t0 = time.monotonic(); await c.read_values(nodes); res["read_1000_s"] = round(time.monotonic() - t0, 3)
            got = []

            class H:
                def datachange_notification(self, node, val, data): got.append(time.monotonic())
            sub = await c.create_subscription(250, H())
            await sub.subscribe_data_change(nodes, queuesize=1)
            await asyncio.sleep(3); got.clear(); t0 = time.monotonic()
            await asyncio.sleep(seconds)
            res["subscription_items"] = len(nodes)
            res["notifications_per_s"] = round(len(got) / (time.monotonic() - t0), 1)
            res["expected_changes_per_s"] = round(len(nodes) * o.change, 1)
            await sub.delete()
        return res
    try:
        return asyncio.run(run())
    except Exception as e:  # noqa: BLE001 - report, do not hide the rest of the run
        return {"error": repr(e)}


# ---------------------------------------------------------------- the run
def main():
    if len(sys.argv) > 1 and sys.argv[1] == "--serve-modbus":
        serve_modbus([int(p) for p in sys.argv[2].split(",")], int(sys.argv[3]), int(sys.argv[4]), float(sys.argv[5]))
        return
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("binary"); ap.add_argument("work")
    ap.add_argument("--plcs", type=int, default=4); ap.add_argument("--tags", type=int, default=5000)
    ap.add_argument("--poll", type=int, default=1000); ap.add_argument("--seconds", type=int, default=60)
    ap.add_argument("--change", type=float, default=0.1)
    ap.add_argument("--kinds", default="s7,ads,fins,cip,modbus,s7plus")
    o = ap.parse_args(); o.kinds = o.kinds.split(",")
    os.makedirs(o.work, exist_ok=True)
    plcs = Plcs(o, o.work); srv = None
    rep = {"plcs": sum(len(v) for v in plcs.names.values()), "tags_per_plc": o.tags, "poll_ms": o.poll,
           "change_per_s": o.change, "kinds": o.kinds}
    try:
        time.sleep(3)
        cfg = os.path.join(o.work, "scale.json"); json.dump(config(o, plcs), open(cfg, "w"))
        rep["tags"] = sum(len(b["source"]["points"]) for b in config(o, plcs)["hub"]["bridges"])
        env = dict(os.environ, SCALE_TOKEN=TOKEN, MALLOC_ARENA_MAX="2")
        t0 = time.monotonic()
        srv = subprocess.Popen([o.binary, "-c", cfg, "--set", f"security.auto_cert.dir={o.work}/pki"], env=env, stdout=open(os.path.join(o.work, "server.log"), "w"), stderr=subprocess.STDOUT)
        clocks = [f"B/{n}/Clock" for ns in plcs.names.values() for n in ns]
        probe = clocks + [f"B/{n}/V{j}" for k, ns in plcs.names.items() if k != "s7plus" for n in ns for j in (0, o.tags // 2, o.tags - 1)]
        while time.monotonic() - t0 < 300:
            r, _ = reads(probe)
            if len(r) == len(probe) and all(x.get("quality") == "good" for x in r.values()): break
            if srv.poll() is not None: sys.exit(f"the server exited ({srv.returncode}), see {o.work}/server.log")
            if plcs.dead(): sys.exit(f"PLC processes exited: {plcs.dead()}, see {o.work}/<plc>.log")
            time.sleep(0.37)  # not a divisor of the poll interval: no phase lock
        else:
            bad = [n for n in probe if (r.get(n) or {}).get("quality") != "good"]
            sys.exit(f"not every PLC came up in 300 s: {bad[:10]}")
        rep["startup_s"] = round(time.monotonic() - t0, 1)
        time.sleep(5)  # settle
        ages, lat_one, lat_batch, cpu0, wall0 = {k: [] for k in o.kinds}, [], [], proc_stat(srv.pid)[0], time.monotonic()
        mb0 = machine_busy(); plcs.tick_gaps.clear()
        bad_samples, rss_max, thr = 0, 0, 0
        while time.monotonic() - wall0 < o.seconds:
            r, dt = reads(clocks); lat_batch.append(dt); now = now_ms()
            for n in clocks:
                x = r.get(n) or {}
                if x.get("quality") != "good" or not isinstance(x.get("value"), (int, float)): bad_samples += 1; continue
                ages[n.split("/")[1].rsplit("-", 1)[0]].append((now - int(x["value"])) % 2**31)
            _, _, d1 = api("GET", f"/tags/{clocks[0]}/value"); lat_one.append(d1)
            _, rss, thr = proc_stat(srv.pid); rss_max = max(rss_max, rss)
            time.sleep(0.37)  # not a divisor of the poll interval: no phase lock
        cpu1, wall1 = proc_stat(srv.pid)[0], time.monotonic()
        mb1 = machine_busy()
        rep["machine_busy_percent"] = round(100 * (mb1[0] - mb0[0]) / max(1, mb1[1] - mb0[1]), 1)
        rep["machine_cpus"] = os.cpu_count()
        rep["clock_update_gap_ms"] = summary([round(1000 * g) for g in plcs.tick_gaps])
        rep["plc_processes_exited"] = plcs.dead()
        rep["cpu_percent"] = round(100 * (cpu1 - cpu0) / (wall1 - wall0), 1)
        rep["rss_mb_max"], rep["threads"] = rss_max, thr
        rep["clock_age_ms"] = {k: summary(v) for k, v in ages.items()}
        rep["clock_samples_not_good"] = bad_samples
        rep["api_value_read_s"] = summary([round(x, 4) for x in lat_one])
        rep["api_batch_read_24_s"] = summary([round(x, 4) for x in lat_batch])
        first = next(iter(plcs.names.values()))[0]
        _, _, rep["api_page_1000_s"] = api("GET", f"/tags?prefix=B/{first}/&limit=1000")
        t0, n, good, cur = time.monotonic(), 0, 0, None
        while True:
            _, b, _ = api("GET", "/tags?prefix=B/&limit=1000" + (f"&cursor={urllib.request.quote(cur)}" if cur else ""))
            items = (b or {}).get("items", []); n += len(items)
            good += sum(1 for it in items if it.get("quality", "good") == "good")
            cur = (b or {}).get("next_cursor")
            if not cur or not items: break
        rep["api_list_all_s"], rep["listed_tags"] = round(time.monotonic() - t0, 2), n
        if plcs.s7:
            name, (_, db) = next(iter(plcs.s7.items())); v = 4711.5; t0 = time.monotonic()
            api("PUT", f"/tags/B/{name}/V0/value", {"value": v})
            while time.monotonic() - t0 < 10 and abs(struct.unpack_from(">f", db, 0)[0] - v) > 0.01: time.sleep(0.005)
            rep["write_to_plc_s"] = round(time.monotonic() - t0, 3)
        rep["opcua"] = opcua(o, first, 10)
        rep["server_alive"] = srv.poll() is None
    finally:
        if srv:
            srv.terminate()
            try: srv.wait(15)
            except subprocess.TimeoutExpired: srv.kill()
        plcs.stop()
    json.dump(rep, open(os.path.join(o.work, "report.json"), "w"), indent=1)
    print(json.dumps(rep, indent=1))


if __name__ == "__main__":
    main()
