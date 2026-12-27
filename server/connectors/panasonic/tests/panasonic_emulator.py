"""A Panasonic FP PLC as a MEWTOCOL-COM server, for the panasonic end-to-end tests (test_e2e.c) and
the chaos run.

Python standard library only. It listens for TCP and UDP on the same port and answers RCS, RCP,
RCC, RD, RS, RK, WCS, WCC, WD, WS, WK and RT in standard ('%') and expansion ('<') frames. A frame
ends in CR and carries a checksum, which it checks.

Its commands, frame lengths, byte order and error codes were checked against the source of two
independent MEWTOCOL-COM clients for Node.js; see docs/panasonic-fp.md. It was not checked against a
real PLC.

usage: panasonic_emulator.py <port> <state dir>
It listens on 127.0.0.1, or on $EMU_HOST. It is station 1.

Memory: relays X Y (110 words), R (886), L (640); registers DT FL (32768), LD (8448); timers and
counters 0..1023 with contact (T, C), preset (SV) and elapsed value (EV). An access past the end
answers error 61.

Initial values:
    DT0..DT99 = 0..99, DT100..DT101 = 12.5 as float32 (low word first), DT300 = 0x1234 (BCD),
    DT302..DT304 = "Line 1", R5 on, X1F on, LD16 = 1, FL5 = 5, timer 0: contact on, EV0 = 100,
    SV0 = 250; counter 1008: contact off, EV1008 = 7, SV1008 = 10.

The test drives it through files in <state dir>:
    poke      "<area letter><first word> <value>..." per line (areas X Y R L of relay words, D LD F
              registers, S and K timers): written, then removed
    mode      1 RUN (default), 0 PROG
    error     the self-diagnostic error code (default 0)
    mute      present: commands get no answer (the PLC hangs)
    late      present: every answer comes 0.5 s late
    refuse    present: a read of more than one word or contact answers error 61
    protect   present: writes answer error 65
    standard  present: expansion frames get no answer, as from an old PLC
    drop      present: every TCP connection is closed, then the file is removed
and writes:
    mem.json   {"DT0": "0", ...} DT0..DT399, R0..RF, EV0, SV0, every 50 ms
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

LIMIT = {"%": 118, "<": 2048}  # characters of a frame with its CR


class Refused(Exception):
    pass


def bcc(data):
    x = 0
    for c in data:
        x ^= c
    return b"%02X" % x


def words(data):
    """Hexadecimal text, the low byte of each word first -> words."""
    if len(data) % 4 or re.search(r"[^0-9A-Fa-f]", data):
        raise Refused(41)
    return [int(data[i + 2:i + 4] + data[i:i + 2], 16) for i in range(0, len(data), 4)]


class Plc:
    def __init__(self):
        self.lock = threading.Lock()
        self.mem = {"X": [0] * 110, "Y": [0] * 110, "R": [0] * 886, "L": [0] * 640, "D": [0] * 32768, "LD": [0] * 8448,
                    "F": [0] * 32768, "S": [0] * 1024, "K": [0] * 1024}
        self.contacts = [0] * 1024
        self.mode, self.error = 1, 0
        self.mute = self.late = self.refuse = self.protect = self.standard = False
        self.conns = set()
        self.stats = {"read": 0, "write": 0, "status": 0, "max_read": 0, "max_contacts": 0, "expansion": 0, "connections": 0,
                      "udp": 0, "dropped": 0, "unknown": 0}
        dt = self.mem["D"]
        dt[:100] = range(100)
        dt[100:102] = struct.unpack("<HH", struct.pack("<f", 12.5))
        dt[300] = 0x1234
        dt[302:305] = struct.unpack("<HHH", b"Line 1")
        self.mem["R"][0] = 1 << 5
        self.mem["X"][1] = 1 << 15
        self.mem["LD"][16] = 1
        self.mem["F"][5] = 5
        self.contacts[0], self.mem["K"][0], self.mem["S"][0] = 1, 100, 250
        self.mem["K"][1008], self.mem["S"][1008] = 7, 10

    # ---- commands
    def bit(self, spec):
        """A contact of RCS, RCP and WCS, e.g. R010A or T0005 -> (area, index, bit)."""
        m = re.fullmatch(r"([XYRL])(\d{3})([0-9A-F])|([TC])(\d{4})", spec)
        if not m:
            raise Refused(41)
        if m[4]:
            if int(m[5]) >= len(self.contacts):
                raise Refused(61)
            return m[4], int(m[5]), 0
        if int(m[2]) >= len(self.mem[m[1]]):
            raise Refused(61)
        return m[1], int(m[2]), int(m[3], 16)

    def get_bit(self, spec):
        area, i, b = self.bit(spec)
        return self.contacts[i] if area in "TC" else self.mem[area][i] >> b & 1

    def span(self, cmd):
        """The memory, the first and last index of a word command, and the rest of it."""
        m = re.fullmatch(r"[RW](?:CC([XYRL])(\d{4})(\d{4})|D([DLF])(\d{5})(\d{5})|([SK])(\d{4})(\d{4}))(.*)", cmd)
        if not m:
            raise Refused(41)
        area = m[1] or m[7] or {"D": "D", "L": "LD", "F": "F"}[m[4]]
        a, b = int(m[2] or m[5] or m[8]), int(m[3] or m[6] or m[9])
        if b < a or b >= len(self.mem[area]):
            raise Refused(61)
        return area, a, b, m[10]

    def command(self, cmd):
        s = self.stats
        if cmd == "RT":
            s["status"] += 1
            return "2030" + "32" + "%02X" % self.mode + "00" + ("01" if self.error else "00") + struct.pack("<H", self.error).hex().upper()
        if cmd.startswith(("RCS", "RCP")):
            s["read"] += 1
            if cmd[2] == "S":
                return str(self.get_bit(cmd[3:]))
            n = int(cmd[3:4]) if cmd[3:4].isdigit() else 0
            if not 1 <= n <= 8 or len(cmd) != 4 + 5 * n:
                raise Refused(41)
            s["max_contacts"] = max(s["max_contacts"], n)
            if self.refuse and n > 1:
                raise Refused(61)
            return "".join(str(self.get_bit(cmd[4 + 5 * i:9 + 5 * i])) for i in range(n))
        if cmd.startswith(("RCC", "RD", "RS", "RK")):
            s["read"] += 1
            area, a, b, rest = self.span(cmd)
            if rest:
                raise Refused(41)
            s["max_read"] = max(s["max_read"], b - a + 1)
            if self.refuse and b > a:
                raise Refused(61)
            return "".join("%02X%02X" % (w & 255, w >> 8) for w in self.mem[area][a:b + 1])
        if cmd.startswith(("WCS", "WCC", "WD", "WS", "WK")):
            s["write"] += 1
            if self.protect:
                raise Refused(65)
            if cmd[2] == "S" and cmd[1] == "C":
                area, i, b = self.bit(cmd[3:8])
                if area in "XTC" or cmd[8:] not in ("0", "1"):
                    raise Refused(41)
                self.mem[area][i] = self.mem[area][i] & ~(1 << b) | int(cmd[8:]) << b
                return ""
            area, a, b, rest = self.span(cmd)
            v = words(rest)
            if len(v) != b - a + 1 or area == "X":
                raise Refused(60)
            self.mem[area][a:b + 1] = v
            return ""
        s["unknown"] += 1
        raise Refused(42)

    def handle(self, line):
        """A frame without its CR -> the reply without its CR, or None for no answer."""
        head, body, check = line[:1].decode("latin-1"), line[:-2], line[-2:]
        with self.lock:
            if self.mute or head not in LIMIT or line[1:3] not in (b"01", b"EE") or line[3:4] != b"#":
                return None
            if head == "<":
                if self.standard:
                    return None
                self.stats["expansion"] += 1
            try:
                if len(line) + 1 > LIMIT[head]:
                    raise Refused(27)
                if check not in (b"**", bcc(body)):
                    raise Refused(40)
                cmd = body[4:].decode("ascii", "replace")
                r = "$" + cmd[:2] + self.command(cmd)
                if len(r) + 6 > LIMIT[head]:
                    raise Refused(27)
            except Refused as e:
                r = "!%02d" % e.args[0]
        r = (head + "01" + r).encode()
        return r + bcc(r)

    # ---- state files
    def poke(self, line):
        m = re.fullmatch(r"([A-Z]+)(\d+)((?: \d+)+)", line.strip())
        with self.lock:
            v = [int(x) for x in m[3].split()]
            self.mem[m[1]][int(m[2]):int(m[2]) + len(v)] = v

    def snapshot(self):
        with self.lock:
            out = {f"DT{i}": str(v) for i, v in enumerate(self.mem["D"][:400])}
            out.update({f"R{i:X}": str(self.mem["R"][0] >> i & 1) for i in range(16)})
            out.update({"WR1": str(self.mem["R"][1]), "EV0": str(self.mem["K"][0]), "SV0": str(self.mem["S"][0])})
        return out


def write_json(path, obj):
    with open(path + ".tmp", "w") as f:
        json.dump(obj, f)
    os.replace(path + ".tmp", path)


def answer(plc, line):
    r = plc.handle(line)
    if r is not None and plc.late:
        time.sleep(0.5)
    return None if r is None else r + b"\r"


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
            buf += d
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
        for n in ("mute", "late", "refuse", "protect", "standard"):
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
