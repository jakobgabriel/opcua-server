"""A TwinCAT 3 PLC as an ADS server, for the ads end-to-end test (test_e2e.c).

Python standard library only. It speaks AMS/TCP like a TwinCAT router and answers:
device info, state, read, write, read/write (INFOBYNAMEEX, handles, sum read, sum write,
sum read/write), symbol and datatype upload, device notifications (on change, sent over
TCP as TwinCAT does), the symbol version, and route registration over UDP.

usage: ads_emulator.py <tcp port> <state dir> [--udp <port>] [--require-route]
                       [--bulk <namespace> <count>] [--max-notes <n>] [--break-at-start]
                       [--symbols <file>]
It listens on 127.0.0.1, or on $EMU_HOST (the laptop lab, lab/plcsim, sets 0.0.0.0).

Symbols (index group 0x4020, %M memory):

    MAIN.counter DINT, MAIN.temp REAL, MAIN.flag BOOL, MAIN.name STRING(80),
    MAIN.wname WSTRING(20), MAIN.big LINT, MAIN.t TIME, MAIN.stamp DT,
    MAIN.mode E_Mode (an enum of INT), GVL.motor ST_Motor, GVL.levels ARRAY [1..3] OF INT,
    GVL.grid ARRAY [0..1,0..2] OF REAL, GVL.setpoint LREAL, GVL.motors ARRAY [1..2] OF ST_Motor
    and, with --bulk NS N, NS.v0 .. NS.v<N-1> as REAL, and with --symbols FILE the symbols of
    FILE, a JSON list of ["<name>", "<type>"] (plain types, STRING(n)), after the others.

    ST_Motor: speed REAL @0, running BOOL @4, count DINT @8, name STRING(20) @12 (36 bytes)

--break-at-start: on the first connection, the answer to the symbol-version notification
(the connector's last request before it reports itself connected) comes with bytes that
are not AMS/TCP behind it, in the same segment: the connection breaks while the connector
is still starting.

The test drives it through files in <state dir>:
    poke       "<symbol> <hex>" per line: written, then the file is removed
    state      the ADS state to report (5 RUN, 6 STOP, 15 CONFIG)
    symver     present: the symbol version goes up once (an online change)
and reads:
    mem.json   {symbol: hex} of the plain symbols, rewritten every 50 ms
    stats.json request counters, routes added, notifications open, samples sent
"""

import json
import os
import socket
import struct
import sys
import threading
import time

IG_M = 0x4020
ADS_RUN, ADS_STOP = 5, 6

# ADST codes
ADST = {"BOOL": 33, "INT": 2, "DINT": 3, "REAL": 4, "LREAL": 5, "LINT": 20, "UDINT": 19,
        "TIME": 19, "DT": 19, "STRING": 30, "WSTRING": 31, "BIGTYPE": 65}

SIZES = {"BOOL": 1, "INT": 2, "DINT": 4, "REAL": 4, "LREAL": 8, "LINT": 8, "UDINT": 4, "TIME": 4, "DT": 4}


def base_of(tname):
    if tname.startswith("STRING("):
        return "STRING", int(tname[7:-1]) + 1
    if tname.startswith("WSTRING("):
        return "WSTRING", 2 * (int(tname[8:-1]) + 1)
    if tname in SIZES:
        return tname, SIZES[tname]
    return None, 0


class Types:
    """Structures, enums and arrays known by name."""

    def __init__(self):
        self.structs = {
            "ST_Motor": (36, [("speed", "REAL", 0), ("running", "BOOL", 4), ("count", "DINT", 8),
                              ("name", "STRING(20)", 12)]),
        }
        self.enums = {"E_Mode": "INT"}

    def parse_array(self, t):
        if not t.startswith("ARRAY ["):
            return None
        dims_s, elem = t[7:].split("] OF ", 1)
        dims = []
        for d in dims_s.split(","):
            lo, hi = d.split("..")
            dims.append((int(lo), int(hi) - int(lo) + 1))
        return dims, elem

    def size(self, t):
        b, s = base_of(t)
        if b:
            return s
        if t in self.enums:
            return self.size(self.enums[t])
        if t in self.structs:
            return self.structs[t][0]
        a = self.parse_array(t)
        if a:
            n = 1
            for _, c in a[0]:
                n *= c
            return n * self.size(a[1])
        raise KeyError(t)

    def adst(self, t):
        b, _ = base_of(t)
        if b:
            return ADST[b]
        if t in self.enums:
            return self.adst(self.enums[t])
        return ADST["BIGTYPE"]


def cstr(s):
    return s.encode("latin-1") + b"\x00"


def symbol_entry(name, ig, io, size, adst, tname, comment=""):
    n, t, c = name.encode("latin-1"), tname.encode("latin-1"), comment.encode("latin-1")
    body = struct.pack("<IIIIIHHH", ig, io, size, adst, 0, len(n), len(t), len(c)) + n + b"\x00" + t + b"\x00" + c + b"\x00"
    return struct.pack("<I", 4 + len(body)) + body


def dt_entry(name, tname, size, offs, adst, dims=(), subs=(), comment=""):
    n, t, c = name.encode("latin-1"), tname.encode("latin-1"), comment.encode("latin-1")
    body = struct.pack("<IIIIIIIHHHHH", 1, 0, 0, size, offs, adst, 0, len(n), len(t), len(c), len(dims), len(subs))
    body += n + b"\x00" + t + b"\x00" + c + b"\x00"
    for lo, cnt in dims:
        body += struct.pack("<iI", lo, cnt)
    for s in subs:
        body += s
    return struct.pack("<I", 4 + len(body)) + body


class Plc:
    def __init__(self, bulk=None, max_notes=1000, extra=()):
        self.lock = threading.RLock()
        self.types = Types()
        self.mem = bytearray(1 << 20)
        self.symbols = {}  # lower name -> (name, offset, type, comment)
        self.state = ADS_RUN
        self.symver = 1
        self.notes = {}  # handle -> [client, ig, io, len, last bytes]
        self.next_handle = 1000
        self.max_notes = max_notes
        self.broke_at_start = False
        self.stats = {"samples": 0, "read": 0, "write": 0, "readwrite": 0, "sum_read": 0, "sum_read_items": 0, "sum_rw": 0,
                      "addnote": 0, "delnote": 0, "routes": [], "connections": 0}
        at = 0
        decl = [("MAIN.counter", "DINT"), ("MAIN.temp", "REAL"), ("MAIN.flag", "BOOL"), ("MAIN.name", "STRING(80)"),
                ("MAIN.wname", "WSTRING(20)"), ("MAIN.big", "LINT"), ("MAIN.t", "TIME"), ("MAIN.stamp", "DT"),
                ("MAIN.mode", "E_Mode"), ("GVL.motor", "ST_Motor"), ("GVL.levels", "ARRAY [1..3] OF INT"),
                ("GVL.grid", "ARRAY [0..1,0..2] OF REAL"), ("GVL.setpoint", "LREAL"),
                ("GVL.motors", "ARRAY [1..2] OF ST_Motor")]
        if bulk:
            ns, count = bulk
            decl += [(f"{ns}.v{i}", "REAL") for i in range(count)]
        decl += [(str(n), str(t)) for n, t in extra]
        for name, t in decl:
            size = self.types.size(t)
            self.symbols[name.lower()] = (name, at, t, "the temperature in degC" if name == "MAIN.temp" else "")
            at += (size + 3) & ~3
        self.poke("MAIN.counter", struct.pack("<i", 42))
        self.poke("MAIN.temp", struct.pack("<f", 21.5))
        self.poke("MAIN.flag", b"\x01")
        self.poke("MAIN.name", b"Line 1")
        self.poke("MAIN.wname", "Grüße".encode("utf-16-le"))
        self.poke("MAIN.big", struct.pack("<q", -5000000000))
        self.poke("MAIN.t", struct.pack("<I", 1500))
        self.poke("MAIN.stamp", struct.pack("<I", 1709214330))  # 2024-02-29T13:45:30Z
        self.poke("MAIN.mode", struct.pack("<h", 2))
        self.poke("GVL.motor", struct.pack("<f?xxxi", 12.5, True, 7) + b"M1")
        self.poke("GVL.levels", struct.pack("<hhh", 7, 8, 9))
        self.poke("GVL.grid", struct.pack("<6f", 0, 1, 2, 10, 11, 12))
        self.poke("GVL.setpoint", struct.pack("<d", 40.0))
        self.poke("GVL.motors", struct.pack("<f?xxxi", 1.5, False, 1) + bytes(24) + struct.pack("<f?xxxi", 2.5, True, 2))

    # ---- symbols

    def resolve(self, path):
        """(offset, size, type) of a symbol path, or None."""
        parts = []
        i = 0
        cur = ""
        while i < len(path):
            ch = path[i]
            if ch == ".":
                if cur:
                    parts.append(("m", cur))
                cur = ""
            elif ch == "[":
                if cur:
                    parts.append(("m", cur))
                cur = ""
                j = path.index("]", i)
                parts.append(("i", [int(x) for x in path[i + 1:j].split(",")]))
                i = j
            else:
                cur += ch
            i += 1
        if cur:
            parts.append(("m", cur))
        # the longest run of leading member parts that is a symbol
        sym, used = None, 0
        name = ""
        for k, (kind, v) in enumerate(parts):
            if kind != "m":
                break
            name = v if not name else name + "." + v
            if name.lower() in self.symbols:
                sym, used = self.symbols[name.lower()], k + 1
        if not sym:
            return None
        off, t = sym[1], sym[2]
        for kind, v in parts[used:]:
            if kind == "m":
                st = self.types.structs.get(t)
                if not st:
                    return None
                m = [x for x in st[1] if x[0].lower() == v.lower()]
                if not m:
                    return None
                off += m[0][2]
                t = m[0][1]
            else:
                a = self.types.parse_array(t)
                if not a or len(a[0]) != len(v):
                    return None
                dims, elem = a
                es = self.types.size(elem)
                flat = 0
                for (lo, cnt), idx in zip(dims, v):
                    if not lo <= idx < lo + cnt:
                        return None
                    flat = flat * cnt + (idx - lo)
                off += flat * es
                t = elem
        return off, self.types.size(t), t, sym[0]

    def poke(self, path, data):
        r = self.resolve(path)
        off, size = r[0], r[1]
        with self.lock:
            self.mem[off:off + size] = (data + bytes(size))[:size]

    def symbol_table(self):
        if getattr(self, "_symtab", None) is None:  # built once: the program does not change
            self._symtab = b"".join(symbol_entry(name, IG_M, off, self.types.size(t), self.types.adst(t), t, comment)
                                    for name, off, t, comment in self.symbols.values())
        return self._symtab

    def datatype_table(self):
        out = b""
        for name, (size, members) in self.types.structs.items():
            subs = [dt_entry(m, mt, self.types.size(mt), mo, self.types.adst(mt)) for m, mt, mo in members]
            out += dt_entry(name, "", size, 0, ADST["BIGTYPE"], subs=subs)
        for name, base in self.types.enums.items():
            out += dt_entry(name, base, self.types.size(base), 0, self.types.adst(base))
        for t in ("ARRAY [1..3] OF INT", "ARRAY [0..1,0..2] OF REAL", "ARRAY [1..2] OF ST_Motor"):
            dims, elem = self.types.parse_array(t)
            out += dt_entry(t, elem, self.types.size(t), 0, self.types.adst(elem), dims=dims)
        return out

    def info(self, path):
        r = self.resolve(path)
        if not r:
            return None
        off, size, t, sym = r
        return symbol_entry(path if path.lower() != sym.lower() else sym, IG_M, off, size, self.types.adst(t), t,
                            self.symbols[sym.lower()][3] if path.lower() == sym.lower() else "")

    # ---- memory

    def read(self, ig, io, n):
        if ig == IG_M:
            if io + n > len(self.mem):
                return 0x703, b""
            with self.lock:
                return 0, bytes(self.mem[io:io + n])
        if ig == 0xF008:
            return 0, bytes([self.symver & 0xFF])[:n]
        if ig == 0xF00F:
            st, dt = self.symbol_table(), self.datatype_table()
            nd = len(self.types.structs) + len(self.types.enums) + 3
            return 0, struct.pack("<IIIIII", len(self.symbols), len(st), nd, len(dt), 0, 0)[:n]
        if ig == 0xF00B:
            return 0, self.symbol_table()[:n]
        if ig == 0xF00E:
            return 0, self.datatype_table()[:n]
        return 0x702, b""

    def write(self, ig, io, data):
        if ig != IG_M:
            return 0x702
        if io + len(data) > len(self.mem):
            return 0x703
        with self.lock:
            self.mem[io:io + len(data)] = data
        return 0


class Client:
    def __init__(self, plc, sock, args):
        self.plc, self.sock, self.args = plc, sock, args
        self.send_lock = threading.Lock()
        self.peer = None  # (netid, port) of the client
        self.me = None
        self.closed = False

    def send(self, target, tport, source, sport, cmd, flags, invoke, data, error=0, trailer=b""):
        hdr = target + struct.pack("<H", tport) + source + struct.pack("<H", sport)
        hdr += struct.pack("<HHIII", cmd, flags, len(data), error, invoke)
        frame = struct.pack("<HI", 0, len(hdr) + len(data)) + hdr + data + trailer
        with self.send_lock:
            try:
                self.sock.sendall(frame)
            except OSError:
                self.closed = True

    def notify(self, samples):
        """samples: [(handle, bytes)] in one stamp."""
        if not self.peer or self.closed:
            return
        ft = int((time.time() + 11644473600) * 10_000_000)
        body = struct.pack("<QI", ft, len(samples))
        for h, d in samples:
            body += struct.pack("<II", h, len(d)) + d
        data = struct.pack("<II", 4 + len(body), 1) + body
        self.plc.stats["samples"] += len(samples)
        self.send(self.peer[0], self.peer[1], self.me[0], self.me[1], 8, 0x0004, 0, data)

    def run(self):
        buf = b""
        while True:
            try:
                chunk = self.sock.recv(65536)
            except OSError:
                break
            if not chunk:
                break
            buf += chunk
            while len(buf) >= 6:
                n = struct.unpack_from("<I", buf, 2)[0]
                if len(buf) < 6 + n:
                    break
                frame, buf = buf[6:6 + n], buf[6 + n:]
                if not self.handle(frame):
                    self.close()
                    return
        self.close()

    def close(self):
        self.closed = True
        with self.plc.lock:
            for h in [h for h, v in self.plc.notes.items() if v[0] is self]:
                del self.plc.notes[h]
        try:
            self.sock.close()
        except OSError:
            pass

    def handle(self, f):
        target, tport = f[0:6], struct.unpack_from("<H", f, 6)[0]
        source, sport = f[8:14], struct.unpack_from("<H", f, 14)[0]
        cmd, flags, dlen, _err, invoke = struct.unpack_from("<HHIII", f, 16)
        d = f[32:32 + dlen]
        netid = ".".join(str(b) for b in source)
        if self.args.require_route and netid not in self.plc.stats["routes"]:
            return False  # the router drops connections without a route
        self.peer, self.me = (source, sport), (target, tport)
        if tport != 851:
            self.send(source, sport, target, tport, cmd, 0x0005, invoke, b"", error=0x6)
            return True
        p = self.plc
        reply = None
        if cmd == 1:
            reply = struct.pack("<IBBH", 0, 3, 1, 4024) + b"Plc30 App".ljust(16, b"\x00")
        elif cmd == 4:
            reply = struct.pack("<IHH", 0, p.state, 0)
        elif cmd == 2:
            ig, io, n = struct.unpack_from("<III", d)
            p.stats["read"] += 1
            code, data = p.read(ig, io, n)
            reply = struct.pack("<II", code, len(data)) + data
        elif cmd == 3:
            ig, io, n = struct.unpack_from("<III", d)
            p.stats["write"] += 1
            reply = struct.pack("<I", p.write(ig, io, d[12:12 + n]))
        elif cmd == 9:
            ig, io, rlen, wlen = struct.unpack_from("<IIII", d)
            w = d[16:16 + wlen]
            p.stats["readwrite"] += 1
            code, data = self.readwrite(ig, io, rlen, w)
            reply = struct.pack("<II", code, len(data)) + data
        elif cmd == 6:
            ig, io, n, mode, _delay, _cycle = struct.unpack_from("<IIIIII", d)
            p.stats["addnote"] += 1
            with p.lock:
                if len([1 for v in p.notes.values() if v[0] is self]) >= p.max_notes:
                    reply = struct.pack("<II", 0x716, 0)
                elif ig not in (IG_M, 0xF008):
                    reply = struct.pack("<II", 0x702, 0)
                else:
                    h = p.next_handle
                    p.next_handle += 1
                    _, cur = p.read(ig, io, n)
                    p.notes[h] = [self, ig, io, n, cur]
                    reply = struct.pack("<II", 0, h)
            if ig == 0xF008 and self.args.break_at_start and not p.broke_at_start:
                p.broke_at_start = True
                self.send(source, sport, target, tport, cmd, 0x0005, invoke, reply, trailer=b"\xff\xff" + bytes(10))
                return False
            self.send(source, sport, target, tport, cmd, 0x0005, invoke, reply)
            if struct.unpack_from("<I", reply)[0] == 0:
                self.notify([(h, cur)])  # the current value comes right after the reply
            return True
        elif cmd == 7:
            h = struct.unpack_from("<I", d)[0]
            p.stats["delnote"] += 1
            with p.lock:
                ok = h in p.notes and p.notes[h][0] is self
                if ok:
                    del p.notes[h]
            reply = struct.pack("<I", 0 if ok else 0x714)
        else:
            reply = struct.pack("<I", 0x701)
        self.send(source, sport, target, tport, cmd, 0x0005, invoke, reply)
        return True

    def readwrite(self, ig, io, rlen, w):
        p = self.plc
        if ig == 0xF009:
            e = p.info(w.split(b"\x00")[0].decode("latin-1"))
            return (0, e) if e else (0x710, b"")
        if ig == 0xF003:
            r = p.resolve(w.split(b"\x00")[0].decode("latin-1"))
            return (0, struct.pack("<I", r[0] + 1)) if r else (0x710, b"")
        if ig == 0xF080:  # sum read: io items of (ig, io, len)
            p.stats["sum_read"] += 1
            p.stats["sum_read_items"] += io
            codes, datas = b"", b""
            for k in range(io):
                sig, sio, n = struct.unpack_from("<III", w, 12 * k)
                code, data = p.read(sig, sio, n)
                codes += struct.pack("<I", code)
                datas += data if not code else bytes(n)
            return 0, codes + datas
        if ig == 0xF081:  # sum write
            codes, off = b"", 12 * io
            for k in range(io):
                sig, sio, n = struct.unpack_from("<III", w, 12 * k)
                codes += struct.pack("<I", p.write(sig, sio, w[off:off + n]))
                off += n
            return 0, codes
        if ig == 0xF082:  # sum read/write: io items of (ig, io, rlen, wlen), then the write data
            p.stats["sum_rw"] += 1
            heads, off = [], 16 * io
            for k in range(io):
                heads.append(struct.unpack_from("<IIII", w, 16 * k))
            res, datas = b"", b""
            for sig, sio, srl, swl in heads:
                code, data = self.readwrite(sig, sio, srl, w[off:off + swl])
                off += swl
                res += struct.pack("<II", code, len(data))
                datas += data
            return 0, res + datas
        return 0x702, b""


def notifier(plc):
    while True:
        time.sleep(0.01)
        by_client = {}
        with plc.lock:
            for h, v in plc.notes.items():
                cl, ig, io, n, last = v
                _, cur = plc.read(ig, io, n)
                if cur != last:
                    v[4] = cur
                    by_client.setdefault(cl, []).append((h, cur))
        for cl, samples in by_client.items():
            cl.notify(samples)


def route_server(plc, port):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind((os.environ.get("EMU_HOST", "127.0.0.1"), port))
    while True:
        data, addr = s.recvfrom(4096)
        if len(data) < 24 or data[:4] != b"\x03\x66\x14\x71":
            continue
        invoke, svc = struct.unpack_from("<II", data, 4)
        if svc != 6:
            continue
        count = struct.unpack_from("<I", data, 20)[0]
        tags, off = {}, 24
        for _ in range(count):
            tag, n = struct.unpack_from("<HH", data, off)
            tags[tag] = data[off + 4:off + 4 + n]
            off += 4 + n
        netid = ".".join(str(b) for b in tags.get(7, b""))
        user = tags.get(13, b"").rstrip(b"\x00").decode()
        pw = tags.get(2, b"").rstrip(b"\x00").decode()
        code = 0 if (user, pw) == ("Administrator", "1") else 0x704
        if not code and netid not in plc.stats["routes"]:
            plc.stats["routes"].append(netid)
        reply = b"\x03\x66\x14\x71" + struct.pack("<II", invoke, 0x80000006) + bytes([127, 0, 0, 1, 1, 1])
        reply += struct.pack("<HI", 10000, 1) + struct.pack("<HHI", 1, 4, code)
        s.sendto(reply, addr)


def main():
    port, state = int(sys.argv[1]), sys.argv[2]

    class Args:
        require_route = "--require-route" in sys.argv
        break_at_start = "--break-at-start" in sys.argv

    bulk, max_notes, udp = None, 1000, None
    if "--bulk" in sys.argv:
        i = sys.argv.index("--bulk")
        bulk = (sys.argv[i + 1], int(sys.argv[i + 2]))
    if "--max-notes" in sys.argv:
        max_notes = int(sys.argv[sys.argv.index("--max-notes") + 1])
    if "--udp" in sys.argv:
        udp = int(sys.argv[sys.argv.index("--udp") + 1])
    extra = []
    if "--symbols" in sys.argv:
        with open(sys.argv[sys.argv.index("--symbols") + 1]) as f:
            extra = json.load(f)
    plc = Plc(bulk, max_notes, extra)
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((os.environ.get("EMU_HOST", "127.0.0.1"), port))
    srv.listen(8)
    threading.Thread(target=notifier, args=(plc,), daemon=True).start()
    if udp:
        threading.Thread(target=route_server, args=(plc, udp), daemon=True).start()

    def accept():
        while True:
            sock, _ = srv.accept()
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            plc.stats["connections"] += 1
            threading.Thread(target=Client(plc, sock, Args).run, daemon=True).start()

    threading.Thread(target=accept, daemon=True).start()
    print("listening", flush=True)
    poke, st, sv = (os.path.join(state, f) for f in ("poke", "state", "symver"))
    plain = [n for n, _, t, _ in plc.symbols.values() if not t.startswith("ARRAY") and t != "ST_Motor"][:64 + len(extra)]
    while True:
        if os.path.exists(poke):
            with open(poke) as f:
                for line in f:
                    name, value = line.split()
                    plc.poke(name, bytes.fromhex(value))
            os.unlink(poke)
        if os.path.exists(st):
            with open(st) as f:
                txt = f.read().strip()
            if txt:
                names = {"run": 5, "stop": 6, "config": 15}
                plc.state = names[txt.lower()] if txt.lower() in names else int(txt)
        if os.path.exists(sv):
            os.unlink(sv)
            with plc.lock:
                plc.symver += 1
        with plc.lock:
            mem = {}
            for n in plain + ["GVL.motor", "GVL.levels"]:
                off, size, _, _ = plc.resolve(n)
                mem[n] = bytes(plc.mem[off:off + size]).hex()
            stats = dict(plc.stats, notifications=len(plc.notes))
        for name, obj in (("mem.json", mem), ("stats.json", stats)):
            tmp = os.path.join(state, name + ".tmp")
            with open(tmp, "w") as f:
                json.dump(obj, f)
            os.replace(tmp, os.path.join(state, name))
        time.sleep(0.05)


if __name__ == "__main__":
    main()
