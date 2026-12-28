"""A Unitronics PLC as a PCOM/TCP server, for the unitronics end-to-end tests (test_e2e.c), the fault
harness and the chaos run.

Python standard library only. It answers the ASCII commands ID, R* / G* (read) and S* (write) and the
binary command 77 (read operands). It checks header, length, checksums and unit id; a request that is
wrong in one of them gets no answer.

Messages, commands and codes were taken from two independent sources; see docs/unitronics.md. It was not checked against a real PLC. What a real PLC does with a request for an
operand it does not have was in none of them; this one does not answer, or, with the file "empty",
answers without values.

usage: unitronics_emulator.py <port> <state dir> [unit id]
It listens on 127.0.0.1, or on $EMU_HOST. The unit id is 0 unless given.

Initial values:
    MI0..MI99 = 0..99, MI100 = -5, ML0 = 100000, ML1 = -5, DW0 = 4000000000, SDW0 = 7, SI0 = 250,
    SL0 = -7, MF0 = 12.5, MF1 = -0.25, SF0 = 1.5, MB5, SB2 and I31 on, T2 = 250 of 1000, C1 = 7 of 9

The test drives it through files in <state dir>:
    poke    "<operand><first> <value>..." per line: written, then removed
    mute    present: requests get no answer (the PLC hangs)
    late    present: every answer comes 0.5 s late
    refuse  present: a read of more than one element is like one past the end
    empty   present: a request past the end is answered without values, not left unanswered
    drop    its connections are closed, then removed
and writes:
    mem.json   {"MI0": "0", ...}, the first 400 MI and 32 of the others, every 50 ms
    stats.json request counters and the largest reads
"""

import json
import os
import re
import socket
import struct
import sys
import threading
import time

SIZES = {"MB": 8192, "SB": 512, "I": 544, "O": 544, "MI": 8192, "SI": 512, "ML": 1024, "SL": 56, "DW": 256, "SDW": 64,
         "MF": 64, "SF": 32, "T": 384, "C": 32, "TP": 384, "CP": 32}
FLOATS = ("MF", "SF")
READ = {"RB": ("MB", 1), "GS": ("SB", 1), "RE": ("I", 1), "RA": ("O", 1), "RW": ("MI", 4), "GF": ("SI", 4),
        "RNL": ("ML", 8), "RNH": ("SL", 8), "RND": ("DW", 8), "RNJ": ("SDW", 8)}
WRITE = {"SB": ("MB", 1), "SS": ("SB", 1), "SA": ("O", 1), "SW": ("MI", 4), "SF": ("SI", 4), "SNL": ("ML", 8),
         "SNH": ("SL", 8), "SND": ("DW", 8), "SNJ": ("SDW", 8), "SNF": ("MF", 8)}
BINARY = {0x07: "MF", 0x08: "SF", 0x12: "C", 0x13: "CP", 0x14: "T", 0x15: "TP"}


class Past(Exception):
    """A request for something the PLC does not have."""


def raw_float(v):
    return struct.unpack(">L", struct.pack(">f", v))[0]


def swap(v):
    return (v << 16 | v >> 16) & 0xFFFFFFFF


def complement(b):
    return struct.pack("<H", -sum(b) & 0xFFFF)


class Plc:
    def __init__(self, unit):
        self.lock, self.unit = threading.Lock(), unit
        m = self.mem = {k: [0] * n for k, n in SIZES.items()}   # floats: as their IEEE bits
        m["MI"][:101] = [*range(100), 0xFFFB]
        m["ML"][:2] = 100000, 0xFFFFFFFB
        m["DW"][0], m["SDW"][0], m["SI"][0], m["SL"][0] = 4000000000, 7, 250, 0xFFFFFFF9
        m["MF"][:2] = raw_float(12.5), raw_float(-0.25)
        m["SF"][0] = raw_float(1.5)
        m["MB"][5] = m["SB"][2] = m["I"][31] = 1
        m["T"][2], m["TP"][2], m["C"][1], m["CP"][1] = 250, 1000, 7, 9
        self.mute = self.late = self.refuse = self.empty = False
        self.conns = set()
        self.stats = {"read": 0, "write": 0, "id": 0, "conns": 0, "max_bits": 0, "max_units": 0, "max_bytes": 0, "bad": 0, "unknown": 0}

    def cells(self, area, start, count, units):
        k = "max_units" if units else "max_bits"
        self.stats["read"] += 1
        self.stats[k] = max(self.stats[k], count * (units or 1))
        if not count or start + count > SIZES[area] or (self.refuse and count > 1):
            raise Past
        return self.mem[area][start:start + count]

    def ascii(self, b):
        t = b.decode("ascii")
        if t[0] != "/" or t[-1] != "\r" or int(t[-3:-1], 16) != sum(b[1:-3]) & 0xFF:
            raise ValueError
        if int(t[1:3], 16) != self.unit:
            raise Past
        code = next((t[3:3 + n] for n in (3, 2) if t[3:3 + n] in {**READ, **WRITE, "ID": 0}), None)
        data, a = "", t[3 + len(code or ""):-3]
        if code == "ID":
            self.stats["id"] += 1
            data = "EMULATED"
        elif code is None:
            self.stats["unknown"] += 1
            raise Past
        else:
            start, count = int(a[:4], 16), int(a[4:6], 16)
            area, digits = (READ if code in READ else WRITE)[code]
            try:
                if code in READ:
                    if len(a) != 6:
                        raise ValueError
                    data = "".join("%0*X" % (digits, v) for v in self.cells(area, start, count, digits // 4))
                else:
                    if len(a) != 6 + count * digits:
                        raise ValueError
                    self.stats["write"] += 1
                    v = [int(a[6 + i * digits:6 + (i + 1) * digits], 16) for i in range(count)]
                    if start + count > SIZES[area]:
                        raise Past
                    self.mem[area][start:start + count] = [swap(x) for x in v] if area in FLOATS else v
            except Past:
                if not self.empty:
                    raise
        body = b"%02X" % self.unit + code[:2].encode() + data.encode()
        return b"/A" + body + b"%02X\r" % (sum(body) & 0xFF)

    def binary(self, b):
        n = struct.unpack("<H", b[20:22])[0]
        d = b[24:-3]
        if b[:6] != b"/_OPLC" or b[6:12] != bytes([self.unit, 0xFE, 1, 0, 0, 0]) or b[-1:] != b"\\" or len(d) != n or \
                b[22:24] != complement(b[:22]) or b[-3:-1] != complement(d):
            raise ValueError
        if b[12] != 77:
            self.stats["unknown"] += 1
            raise Past
        out = b""
        for _ in range(struct.unpack("<H", b[18:20])[0]):
            count, code, mark = struct.unpack("<HBB", d[:4])
            if mark != 0xFF:
                raise ValueError
            starts = 1 if code & 0x80 else count
            at = struct.unpack("<%dH" % starts, d[4:4 + 2 * starts])
            d = d[4 + 2 * starts:]
            area = BINARY[code & 0x7F]
            units = 1 if area[0] == "C" else 2
            try:
                v = self.cells(area, at[0], count, units) if code & 0x80 else [self.cells(area, a, 1, units)[0] for a in at]
            except Past:
                if not self.empty:
                    raise
                v = []
            out += b"".join(struct.pack("<H" if units == 1 else "<L", swap(x) if area in FLOATS else x) for x in v)
        head = b"/_OPLC" + bytes([0xFE, self.unit, 1, 0, 0, 0, 77 | 0x80, 0]) + bytes(6) + struct.pack("<H", len(out))
        return head + complement(head) + out + complement(out) + b"\\"

    def handle(self, mode, b):
        """The payload of the reply, or None."""
        with self.lock:
            if self.mute:
                return None
            try:
                out = {101: self.ascii, 102: self.binary}[mode](b)
                self.stats["max_bytes"] = max(self.stats["max_bytes"], len(out) + 6)
                return out
            except Past:
                return None
            except (ValueError, KeyError, IndexError, struct.error):
                self.stats["bad"] += 1
                return None

    def serve(self, c):
        c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        try:
            while True:
                h = c.recv(6, socket.MSG_WAITALL)
                if len(h) < 6 or h[3]:
                    break
                n = struct.unpack("<H", h[4:])[0]
                b = c.recv(n, socket.MSG_WAITALL)
                if len(b) < n:
                    break
                r = self.handle(h[2], b)
                if self.late:
                    time.sleep(0.5)
                if r is not None:
                    c.sendall(h[:4] + struct.pack("<H", len(r)) + r)
        except OSError:
            pass
        self.conns.discard(c)
        c.close()

    # ---- state files
    def poke(self, line):
        m = re.fullmatch(r"([A-Z]+)(\d+)((?: -?[\d.]+)+)", line.strip())
        with self.lock:
            area = self.mem[m[1]]
            v = [raw_float(float(x)) if m[1] in FLOATS else int(x) & (0xFFFF if m[1] in ("MI", "SI", "C", "CP") else 0xFFFFFFFF)
                 for x in m[3].split()]
            area[int(m[2]):int(m[2]) + len(v)] = v

    def snapshot(self):
        with self.lock:
            return {f"{a}{i}": repr(struct.unpack(">f", struct.pack(">L", v))[0]) if a in FLOATS else str(v)
                    for a, m in self.mem.items() for i, v in enumerate(m[:400 if a == "MI" else 32])}


def write_json(path, obj):
    with open(path + ".tmp", "w") as f:
        json.dump(obj, f)
    os.replace(path + ".tmp", path)


def watch(plc, sdir):
    def path(n):
        return os.path.join(sdir, n)

    while True:
        if os.path.exists(path("poke")):
            with open(path("poke")) as f:
                lines = f.read().splitlines()
            os.remove(path("poke"))
            for line in filter(str.strip, lines):
                plc.poke(line)
        for n in ("mute", "late", "refuse", "empty"):
            setattr(plc, n, os.path.exists(path(n)))
        if os.path.exists(path("drop")):
            for c in list(plc.conns):
                try:
                    c.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
            os.remove(path("drop"))
        write_json(path("mem.json"), plc.snapshot())
        with plc.lock:
            stats = dict(plc.stats)
        stats.update({"mode_" + n: int(getattr(plc, n)) for n in ("mute", "late", "refuse", "empty")})
        write_json(path("stats.json"), stats)
        time.sleep(0.05)


def main():
    port, sdir = int(sys.argv[1]), sys.argv[2]
    plc = Plc(int(sys.argv[3]) if len(sys.argv) > 3 else 0)
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((os.environ.get("EMU_HOST", "127.0.0.1"), port))
    srv.listen(16)
    threading.Thread(target=watch, args=(plc, sdir), daemon=True).start()
    while True:
        c, _ = srv.accept()
        plc.conns.add(c)
        plc.stats["conns"] += 1
        threading.Thread(target=plc.serve, args=(c,), daemon=True).start()


if __name__ == "__main__":
    main()
