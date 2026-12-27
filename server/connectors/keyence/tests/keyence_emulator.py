"""A Keyence KV PLC as a Host Link (upper link) server, for the keyence end-to-end tests
(test_e2e.c) and the chaos run.

Python standard library only. It listens for TCP and UDP on the same port and answers ?K, ?M,
?E, RD, RDS, WR and WRS. A command is a line that ends in CR, a reply one that ends in CR LF.

Its syntax, limits, error codes and device notation were checked against the source of an
independent Host Link client, the Python "plc-comm-kv-hostlink" package (MIT); see
docs/keyence-kv.md. It was not checked against a real PLC.

usage: keyence_emulator.py <port> <state dir>
It listens on 127.0.0.1, or on $EMU_HOST.

Memory: relays R MR LR (1000 channels) CR (80) B VB (hex, 16384), X Y M L other names of R MR LR;
words DM EM FM (32768; D E F other names), ZF (65536), W (hex, 16384), TM (512), CM VM (6000);
timers T/TC/TS and counters C/CC/CS (512), Z1..Z12, AT0..AT7. An access past the end answers E0.

Initial values:
    DM0..DM99 = 0..99, DM100..DM101 = 12.5 as float32 (low word first), DM300 = 0x1234 (BCD),
    DM302..DM304 = "Line 1", MR5 on, R115 on, W10 = 1, EM5 = 5, ZF100000 is past the end,
    timer 0: contact on, current 100, preset 250; counter 2: contact off, current 7.

The test drives it through files in <state dir>:
    poke     "<device><number> <value>..." per line: written, then removed
    mode     what ?M reports: 1 RUN (default), 0 PROGRAM
    error    what ?E reports (default 0)
    mute     present: commands get no answer (the PLC hangs)
    late     present: every answer comes 0.5 s late
    refuse   present: an RDS of more than one point answers E1
    protect  present: writes answer E4
    drop     present: every TCP connection is closed, then the file is removed
and writes:
    mem.json   {"DM0": "0", ...} DM0..DM399, W0..W1F, MR0..MR15, every 50 ms
    stats.json command counters, the largest read, connections
"""

import json
import os
import re
import socket
import struct
import sys
import threading
import time

BITS = {"R": 16000, "MR": 16000, "LR": 16000, "CR": 1280, "B": 16384, "VB": 16384}
WORDS = {"DM": 32768, "EM": 32768, "FM": 32768, "ZF": 65536, "W": 16384, "TM": 512, "CM": 6000, "VM": 6000}
ALIAS = {"X": "R", "Y": "R", "M": "MR", "L": "LR", "D": "DM", "E": "EM", "F": "FM"}
TIMERS = {"T": ("T", None), "TC": ("T", 1), "TS": ("T", 2), "C": ("C", None), "CC": ("C", 1), "CS": ("C", 2)}
NAMES = sorted([*BITS, *WORDS, *ALIAS, *TIMERS, "Z", "AT"], key=len, reverse=True)
DEVICE = re.compile(r"^(%s)([0-9A-F]+)(\.[USDLH])?$" % "|".join(NAMES))
E0, E1, E4 = "E0", "E1", "E4"


class Refused(Exception):
    pass


def number(name, digits):
    """The device number behind the digits a PLC shows, e.g. MR1015 -> 175."""
    if name in ("B", "VB", "W"):
        return int(digits, 16)
    if name in ("X", "Y"):
        if digits[:-1] and not digits[:-1].isdigit():
            raise Refused(E0)
        return int(digits[:-1] or "0") * 16 + int(digits[-1], 16)
    if not digits.isdigit():
        raise Refused(E0)
    n = int(digits)
    if name in ("R", "MR", "LR", "CR"):
        if n % 100 > 15:
            raise Refused(E0)
        return n // 100 * 16 + n % 100
    return n


class Plc:
    def __init__(self):
        self.lock = threading.Lock()
        self.bits = {k: bytearray(n) for k, n in BITS.items()}
        self.words = {k: [0] * n for k, n in WORDS.items()}
        self.timers = {k: [[0, 0, 0] for _ in range(512)] for k in "TC"}
        self.z = [0] * 13
        self.at = [11 * i for i in range(8)]
        self.mode, self.error = 1, 0
        self.mute = self.late = self.refuse = self.protect = False
        self.conns = set()
        self.stats = {"read": 0, "write": 0, "model": 0, "status": 0, "max_read": 0, "connections": 0, "udp": 0,
                      "dropped": 0, "unknown": 0}
        dm = self.words["DM"]
        dm[:100] = range(100)
        dm[100:102] = struct.unpack("<HH", struct.pack("<f", 12.5))
        dm[300] = 0x1234
        dm[302:305] = struct.unpack(">HHH", b"Line 1")
        self.bits["MR"][5] = 1
        self.bits["R"][31] = 1
        self.words["W"][0x10] = 1
        self.words["EM"][5] = 5
        self.timers["T"][0] = [1, 100, 250]
        self.timers["C"][2] = [0, 7, 10]

    # ---- device memory
    def locate(self, token):
        m = DEVICE.match(token)
        if not m:
            raise Refused(E1 if not re.match(r"^[A-Z]+[0-9A-F]+", token) else E0)
        name = ALIAS.get(m[1], m[1])
        return name, number(m[1], m[2]), (m[3] or "")[1:]

    def read(self, name, n, fmt, count):
        """count points of a device as reply tokens."""
        def text(v, wide):
            if fmt == "H":
                return "%04X" % (v & 0xFFFF)
            if fmt in "SL" and fmt:
                bits = 32 if fmt == "L" else 16
                v &= (1 << bits) - 1
                v -= (v >> (bits - 1)) << bits
                return "%+0*d" % (11 if wide else 6, v)
            return "%0*d" % (10 if wide else 5, v)

        wide = fmt in ("D", "L")
        if name in self.bits:
            m, step = self.bits[name], 1 if not fmt else 32 if wide else 16
            if n + step * count > len(m):
                raise Refused(E0)
            if not fmt:
                return [str(b) for b in m[n:n + count]]
            return [text(sum(b << i for i, b in enumerate(m[n + step * k:n + step * (k + 1)])), wide) for k in range(count)]
        if name in self.words:
            m, step = self.words[name], 2 if wide else 1
            if n + step * count > len(m):
                raise Refused(E0)
            return [text(m[n + step * k] | (m[n + step * k + 1] << 16 if wide else 0), wide) for k in range(count)]
        fmt = fmt or "D"
        if name in TIMERS:
            kind, field = TIMERS[name]
            m = self.timers[kind]
            if n + count > len(m):
                raise Refused(E0)
            if field:
                return [text(t[field], True) for t in m[n:n + count]]
            return [x for t in m[n:n + count] for x in (str(t[0]), text(t[1], True), text(t[2], True))]
        m, first = (self.z, 1) if name == "Z" else (self.at, 0)
        if n < first or n + count > len(m):
            raise Refused(E0)
        return [text(v, True) for v in m[n:n + count]]

    def write(self, name, n, fmt, values):
        wide = fmt in ("D", "L")
        if name in self.bits:
            m = self.bits[name]
            if not fmt:
                if n + len(values) > len(m):
                    raise Refused(E0)
                m[n:n + len(values)] = bytes(1 if v else 0 for v in values)
                return
            step = 32 if wide else 16
            if n + step * len(values) > len(m):
                raise Refused(E0)
            for k, v in enumerate(values):
                m[n + step * k:n + step * (k + 1)] = bytes((v >> i) & 1 for i in range(step))
        elif name in self.words:
            m = self.words[name]
            flat = [w for v in values for w in ((v & 0xFFFF, v >> 16 & 0xFFFF) if wide else (v & 0xFFFF,))]
            if n + len(flat) > len(m):
                raise Refused(E0)
            m[n:n + len(flat)] = flat
        elif name in TIMERS and TIMERS[name][1]:
            kind, field = TIMERS[name]
            if n + len(values) > 512:
                raise Refused(E0)
            for k, v in enumerate(values):
                self.timers[kind][n + k][field] = v & 0xFFFFFFFF
        elif name == "Z":
            if n < 1 or n + len(values) > len(self.z):
                raise Refused(E0)
            self.z[n:n + len(values)] = [v & 0xFFFFFFFF for v in values]
        else:
            raise Refused(E1)

    # ---- commands
    def limit(self, name, fmt):
        if name in TIMERS:
            return 120
        wide = fmt in ("D", "L")
        return {"Z": 12, "AT": 8, "TM": 256 if wide else 512}.get(name, 500 if wide else 1000)

    def value(self, text, fmt):
        try:
            return int(text, 16 if fmt == "H" else 10)
        except ValueError:
            raise Refused(E1)

    def handle(self, line):
        """A command line -> the reply line, or None for no answer."""
        with self.lock:
            if self.mute:
                return None
            try:
                return self.command(line.split(" "))
            except Refused as e:
                return e.args[0]

    def command(self, a):
        s = self.stats
        if a == ["?K"]:
            s["model"] += 1
            return "57"
        if a == ["?M"]:
            s["status"] += 1
            return str(self.mode)
        if a == ["?E"]:
            return "%03d" % self.error
        if a[0] == "RD" and len(a) == 2 or a[0] == "RDS" and len(a) == 3 and a[2].isdigit():
            name, n, fmt = self.locate(a[1])
            count = int(a[2]) if len(a) == 3 else 1
            s["read"] += 1
            s["max_read"] = max(s["max_read"], count)
            if count < 1 or count > self.limit(name, fmt) or (self.refuse and count > 1):
                raise Refused(E1)
            return " ".join(self.read(name, n, fmt, count))
        if a[0] == "WR" and len(a) == 3 or a[0] == "WRS" and len(a) > 3 and a[2] == str(len(a) - 3):
            name, n, fmt = self.locate(a[1])
            values = [self.value(v, fmt) for v in (a[2:] if a[0] == "WR" else a[3:])]
            s["write"] += 1
            if len(values) > self.limit(name, fmt):
                raise Refused(E1)
            if self.protect:
                raise Refused(E4)
            self.write(name, n, fmt, values)
            return "OK"
        s["unknown"] += 1
        raise Refused(E1)

    # ---- state files
    def poke(self, line):
        token, *values = line.split()
        with self.lock:
            name, n, _ = self.locate(token)
            self.write(name, n, "", [int(v) for v in values])

    def snapshot(self):
        with self.lock:
            out = {f"DM{i}": str(v) for i, v in enumerate(self.words["DM"][:400])}
            out.update({f"W{i:X}": str(v) for i, v in enumerate(self.words["W"][:32])})
            out.update({f"MR{i}": str(v) for i, v in enumerate(self.bits["MR"][:16])})
        return out


def write_json(path, obj):
    with open(path + ".tmp", "w") as f:
        json.dump(obj, f)
    os.replace(path + ".tmp", path)


def answer(plc, line):
    r = plc.handle(line.decode("ascii", "replace"))
    if r is not None and plc.late:
        time.sleep(0.5)
    return None if r is None else r.encode() + b"\r\n"


def serve_tcp(plc, conn):
    with plc.lock:
        plc.stats["connections"] += 1
        plc.conns.add(conn)
    buf = b""
    try:
        while True:
            d = conn.recv(4096)
            if not d:
                break
            buf += d.replace(b"\n", b"")
            while b"\r" in buf:
                line, buf = buf.split(b"\r", 1)
                r = answer(plc, line)
                if r:
                    conn.sendall(r)
    except OSError:
        pass
    finally:
        with plc.lock:
            plc.conns.discard(conn)
        conn.close()


def serve_udp(plc, sock):
    while True:
        d, peer = sock.recvfrom(4096)
        with plc.lock:
            plc.stats["udp"] += 1
        r = answer(plc, d.strip(b"\r\n"))
        if r:
            sock.sendto(r, peer)


def watch(plc, sdir):
    def path(n):
        return os.path.join(sdir, n)

    def value(n, default):
        try:
            with open(path(n)) as f:
                return int(f.read())
        except (OSError, ValueError):
            return default

    while True:
        if os.path.exists(path("poke")):
            with open(path("poke")) as f:
                lines = f.read().splitlines()
            os.remove(path("poke"))
            for line in filter(str.strip, lines):
                plc.poke(line)
        plc.mode, plc.error = value("mode", 1), value("error", 0)
        for n in ("mute", "late", "refuse", "protect"):
            setattr(plc, n, os.path.exists(path(n)))
        if os.path.exists(path("drop")):
            with plc.lock:
                for c in list(plc.conns):
                    try:
                        c.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass
                plc.stats["dropped"] += 1
            os.remove(path("drop"))
        write_json(path("mem.json"), plc.snapshot())
        with plc.lock:
            stats = dict(plc.stats)
        write_json(path("stats.json"), stats)
        time.sleep(0.05)


def main():
    port, sdir = int(sys.argv[1]), sys.argv[2]
    plc = Plc()
    host = os.environ.get("EMU_HOST", "127.0.0.1")
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.bind((host, port))
    tcp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    tcp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    tcp.bind((host, port))
    tcp.listen(16)
    threading.Thread(target=serve_udp, args=(plc, udp), daemon=True).start()
    threading.Thread(target=watch, args=(plc, sdir), daemon=True).start()
    while True:
        conn, _ = tcp.accept()
        threading.Thread(target=serve_tcp, args=(plc, conn), daemon=True).start()


if __name__ == "__main__":
    main()
