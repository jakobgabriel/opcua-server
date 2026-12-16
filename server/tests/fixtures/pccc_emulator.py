#!/usr/bin/env python3
"""An Allen-Bradley MicroLogix / SLC 500 on EtherNet/IP, for the pccc connector tests and the PLC
fault harness.

usage: pccc_emulator.py <port> <state dir> [--no-connected] [--max-bytes <n>]
It listens on 127.0.0.1, or on $EMU_HOST (the laptop lab sets 0.0.0.0).

Standard library only. EtherNet/IP encapsulation over TCP (RegisterSession, UnRegisterSession,
SendRRData, SendUnitData), Forward Open and Forward Close of a class 3 connection to the
Message Router (refused with "service not supported" under --no-connected), Get Attributes All
of the Identity object ("1766-L32BXB B/14.00"), and Execute PCCC (0x4B on the PCCC object 0x67)
with the protected typed logical read (A2), write (AA) and masked write (AB) with three address
fields. A read or write of more than --max-bytes (default 236) answers STS 10. The framing,
file type codes and string byte order were checked against the source of pycomm3.

Data files:
    O0 6 words (O:0 = 4), I1 6 words (I:0 = 3), S2 66 words (S:1 = 1E, run), B3 16 words
    (B3:0 = 5, B3:1 = 0x1000), T4 8 timers (T4:0 PRE 100 ACC 25 EN TT), C5 8 counters
    (C5:0 PRE 10 ACC 3 CU), R6 4 controls (R6:0 LEN 8 POS 2 DN), N7 100 integers
    (N7:0 = 123, N7:1 = -5, N7:2 = 0x28), F8 20 floats (F8:0 = 21.5, F8:1 = -1.25), L9 10 longs
    (L9:0 = 100000), ST10 4 strings (ST10:0 = "Line 1"), A11 4 (A11:0 = "OK"), N12 300 integers
    (N12:299 = 777).

The test drives it through files in <state dir>:
    poke     "<file>:<element> <json value>" per line (e.g. "N7:0 99", "F8:0 1.5"; whole words,
             longs, floats, strings): written, then the file is removed
    mode     "program" (S:1 = 11), "remote-program" (01), "test" (07) or "run"; absent: run
    fault    present: S:1/13, major error halted
    mute     present: requests get no answer (the processor hangs)
    drop     present: every connection is closed, then the file is removed
and writes, every 50 ms:
    mem.json   {"N7": [...], "F8": [...], "B3": [...], "ST10": [...], "T4": [[ctl, pre, acc], ...], ...}
    stats.json request counters: sessions, forward_open, forward_close, rr, unit, reads, writes,
               masked, max_read, refused
"""

import json
import os
import random
import socket
import struct
import sys
import threading
import time

FT = {"O": 0x82, "I": 0x83, "S": 0x84, "B": 0x85, "T": 0x86, "C": 0x87, "R": 0x88, "N": 0x89, "F": 0x8A,
      "ST": 0x8D, "A": 0x8E, "L": 0x91}
SIZE = {"O": 2, "I": 2, "S": 2, "B": 2, "T": 6, "C": 6, "R": 6, "N": 2, "F": 4, "ST": 84, "A": 2, "L": 4}


def swap(b):
    b = bytearray(b)
    if len(b) % 2:
        b.append(0)
    b[0::2], b[1::2] = b[1::2], b[0::2]
    return bytes(b)


class DataFile:
    def __init__(self, letter, number, elements):
        self.letter, self.number = letter, number
        self.esize = SIZE[letter]
        self.data = bytearray(elements * self.esize)

    def words(self, element, values):
        struct.pack_into("<%dh" % len(values), self.data, element * self.esize, *values)

    def put(self, element, value):
        o = element * self.esize
        if self.letter == "F":
            struct.pack_into("<f", self.data, o, float(value))
        elif self.letter == "L":
            struct.pack_into("<i", self.data, o, int(value))
        elif self.letter == "ST":
            s = str(value).encode("ascii", "replace")[:82]
            self.data[o:o + 84] = struct.pack("<H", len(s)) + swap(s.ljust(82, b"\0"))
        elif self.letter == "A":
            self.data[o:o + 2] = swap(str(value).encode("ascii", "replace")[:2].ljust(2, b" "))
        elif self.letter in ("T", "C", "R"):
            self.words(element, [int(v) for v in value])
        else:
            self.words(element, [int(value) - 65536 if int(value) > 32767 else int(value)])

    def dump(self):
        n = len(self.data) // self.esize
        if self.letter == "F":
            return [round(struct.unpack_from("<f", self.data, i * 4)[0], 6) for i in range(n)]
        if self.letter == "L":
            return [struct.unpack_from("<i", self.data, i * 4)[0] for i in range(n)]
        if self.letter == "ST":
            out = []
            for i in range(n):
                ln = min(struct.unpack_from("<H", self.data, i * 84)[0], 82)
                out.append(swap(self.data[i * 84 + 2:i * 84 + 84])[:ln].decode("ascii", "replace"))
            return out
        if self.letter == "A":
            return [swap(self.data[i * 2:i * 2 + 2]).decode("ascii", "replace") for i in range(n)]
        if self.letter in ("T", "C", "R"):
            return [list(struct.unpack_from("<3h", self.data, i * 6)) for i in range(n)]
        return list(struct.unpack_from("<%dh" % n, self.data, 0))


class Processor:
    def __init__(self, max_bytes):
        self.lock = threading.Lock()
        self.max_bytes = max_bytes
        self.files = {}
        for letter, number, n in (("O", 0, 6), ("I", 1, 6), ("S", 2, 66), ("B", 3, 16), ("T", 4, 8), ("C", 5, 8),
                                  ("R", 6, 4), ("N", 7, 100), ("F", 8, 20), ("L", 9, 10), ("ST", 10, 4),
                                  ("A", 11, 4), ("N", 12, 300)):
            self.files[number] = DataFile(letter, number, n)
        f = self.files
        f[0].put(0, 4)
        f[1].put(0, 3)
        f[3].put(0, 5)
        f[3].put(1, 0x1000)
        f[4].put(0, [0xC000 - 65536, 100, 25])
        f[5].put(0, [0x8000 - 65536, 10, 3])
        f[6].put(0, [0x2000, 8, 2])
        f[7].put(0, 123)
        f[7].put(1, -5)
        f[7].put(2, 0x28)
        f[8].put(0, 21.5)
        f[8].put(1, -1.25)
        f[9].put(0, 100000)
        f[10].put(0, "Line 1")
        f[11].put(0, "OK")
        f[12].put(299, 777)
        self.mode, self.fault, self.mute = 0x1E, False, False
        self.stats = {k: 0 for k in ("sessions", "forward_open", "forward_close", "rr", "unit", "reads", "writes",
                                     "masked", "max_read", "refused")}
        self.set_status()

    def set_status(self):
        s1 = self.mode | (0x2000 if self.fault else 0)
        self.files[2].words(1, [s1 - 65536 if s1 > 32767 else s1])

    def pccc(self, fnc, d):
        """(sts, ext, data) for a typed read or write."""
        o = 0

        def num():
            nonlocal o
            if d[o] == 0xFF:
                v = struct.unpack_from("<H", d, o + 1)[0]
                o += 3
            else:
                v = d[o]
                o += 1
            return v
        try:
            size = d[o]
            o += 1
            number = num()
            ftype = d[o]
            o += 1
            element = num()
            sub = d[o]
            o += 1
        except (IndexError, struct.error):
            return 0x10, 0, b""
        f = self.files.get(number)
        if f is None or FT[f.letter] != ftype:
            return 0xF0, 0x06, b""
        if size > self.max_bytes:
            return 0x10, 0, b""
        start = element * f.esize + sub * 2
        if start + size > len(f.data):
            return 0x10, 0, b""
        if fnc == 0xA2:
            self.stats["reads"] += 1
            self.stats["max_read"] = max(self.stats["max_read"], size)
            return 0, 0, bytes(f.data[start:start + size])
        if fnc == 0xAA:
            body = d[o:o + size]
            if len(body) != size:
                return 0x10, 0, b""
            self.stats["writes"] += 1
            f.data[start:start + size] = body
            return 0, 0, b""
        if fnc == 0xAB:
            mask, body = d[o:o + size], d[o + size:o + 2 * size]
            if len(mask) != size or len(body) != size:
                return 0x10, 0, b""
            self.stats["masked"] += 1
            for i in range(size):
                f.data[start + i] = (f.data[start + i] & ~mask[i] & 0xFF) | (body[i] & mask[i])
            return 0, 0, b""
        return 0x10, 0, b""


class Server:
    def __init__(self, port, sdir, connected, max_bytes):
        self.plc = Processor(max_bytes)
        self.sdir, self.connected = sdir, connected
        self.conns = set()
        self.lsock = socket.socket()
        self.lsock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.lsock.bind((os.environ.get("EMU_HOST", "127.0.0.1"), port))
        self.lsock.listen(16)

    def cip(self, msg, conn_state):
        """The CIP reply to a message."""
        plc = self.plc
        if len(msg) < 2:
            return bytes([0x80, 0, 0x08, 0])
        service, words = msg[0], msg[1]
        path, data = msg[2:2 + 2 * words], msg[2 + 2 * words:]
        if service == 0x54 and path == b"\x20\x06\x24\x01":
            if not self.connected or len(data) < 36:
                return bytes([0xD4, 0, 0x08, 0])
            to_id, serial, vendor, orig = struct.unpack_from("<IHHI", data, 6)
            ot_id = random.randint(1, 0xFFFFFFFF)
            conn_state["conn"] = (ot_id, to_id)
            plc.stats["forward_open"] += 1
            return bytes([0xD4, 0, 0, 0]) + struct.pack("<IIHHIIIBB", ot_id, to_id, serial, vendor, orig,
                                                         2000000, 2000000, 0, 0)
        if service == 0x4E and path == b"\x20\x06\x24\x01":
            conn_state.pop("conn", None)
            plc.stats["forward_close"] += 1
            return bytes([0xCE, 0, 0, 0]) + data[2:10] + b"\0\0"
        if service == 0x01 and path == b"\x20\x01\x24\x01":
            name = b"1766-L32BXB B/14.00"
            return bytes([0x81, 0, 0, 0]) + struct.pack("<HHHBBHI", 1, 0x0E, 90, 14, 0, 0x0030, 0x12345678) + \
                bytes([len(name)]) + name
        if service == 0x4B and path == b"\x20\x67\x24\x01":
            if len(data) < 1 or len(data) < data[0] + 5:
                return bytes([0xCB, 0, 0x13, 0])
            rid = data[:data[0]]
            cmd, _sts, tns, fnc = struct.unpack_from("<BBHB", data, len(rid))
            body = data[len(rid) + 5:]
            if cmd != 0x0F:
                sts, ext, out = 0x10, 0, b""
            else:
                with plc.lock:
                    sts, ext, out = plc.pccc(fnc, body)
                    if sts:
                        plc.stats["refused"] += 1
            reply = bytes([0x4F, sts]) + struct.pack("<H", tns) + (bytes([ext]) if sts == 0xF0 else b"") + out
            return bytes([0xCB, 0, 0, 0]) + rid + reply
        return bytes([service | 0x80, 0, 0x08, 0])

    def serve(self, conn):
        state = {}
        session = 0
        try:
            while True:
                head = recv_exact(conn, 24)
                cmd, length, sess, _status, ctx, _opt = struct.unpack("<HHII8sI", head)
                body = recv_exact(conn, length)
                if self.plc.mute:
                    continue
                if cmd == 0x65:
                    session = random.randint(1, 0xFFFFFFFF)
                    self.plc.stats["sessions"] += 1
                    conn.sendall(struct.pack("<HHII8sI", 0x65, 4, session, 0, ctx, 0) + body[:4])
                    continue
                if cmd == 0x66:
                    return
                if cmd not in (0x6F, 0x70) or sess != session:
                    conn.sendall(struct.pack("<HHII8sI", cmd, 0, sess, 0x64 if cmd in (0x6F, 0x70) else 1, ctx, 0))
                    continue
                items = parse_cpf(body)
                if items is None or len(items) < 2:
                    conn.sendall(struct.pack("<HHII8sI", cmd, 0, sess, 3, ctx, 0))
                    continue
                (at, ad), (dt, dd) = items[0], items[1]
                if cmd == 0x6F:
                    self.plc.stats["rr"] += 1
                    reply = self.cip(dd, state)
                    cpf = struct.pack("<IHH", 0, 0, 2) + struct.pack("<HH", 0, 0) + struct.pack("<HH", 0xB2, len(reply)) + reply
                else:
                    ids = state.get("conn")
                    if at != 0xA1 or len(ad) != 4 or not ids or struct.unpack("<I", ad)[0] != ids[0] or len(dd) < 2:
                        conn.sendall(struct.pack("<HHII8sI", cmd, 0, sess, 3, ctx, 0))
                        continue
                    self.plc.stats["unit"] += 1
                    seq = dd[:2]
                    reply = seq + self.cip(dd[2:], state)
                    cpf = struct.pack("<IHH", 0, 0, 2) + struct.pack("<HHI", 0xA1, 4, ids[1]) + \
                        struct.pack("<HH", 0xB1, len(reply)) + reply
                conn.sendall(struct.pack("<HHII8sI", cmd, len(cpf), sess, 0, ctx, 0) + cpf)
        except (OSError, ConnectionError, struct.error):
            pass
        finally:
            self.conns.discard(conn)
            conn.close()

    def run(self):
        threading.Thread(target=self.watch, daemon=True).start()
        while True:
            c, _ = self.lsock.accept()
            c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self.conns.add(c)
            threading.Thread(target=self.serve, args=(c,), daemon=True).start()

    def watch(self):
        plc, sdir = self.plc, self.sdir
        while True:
            path = os.path.join(sdir, "poke")
            if os.path.exists(path):
                try:
                    with open(path) as fh:
                        lines = fh.read().splitlines()
                    os.unlink(path)
                    with plc.lock:
                        for line in lines:
                            if " " not in line:
                                continue
                            addr, val = line.split(" ", 1)
                            letter = addr.rstrip("0123456789:").rstrip("0123456789")
                            number, element = addr[len(letter):].split(":")
                            plc.files[int(number)].put(int(element), json.loads(val))
                except (OSError, ValueError, KeyError, struct.error):
                    pass
            mode = read_text(os.path.join(sdir, "mode"))
            with plc.lock:
                plc.mode = {"program": 0x11, "remote-program": 0x01, "test": 0x07}.get(mode, 0x1E)
                plc.fault = os.path.exists(os.path.join(sdir, "fault"))
                plc.set_status()
                plc.mute = os.path.exists(os.path.join(sdir, "mute"))
                mem = {f.letter + str(n): f.dump() for n, f in plc.files.items()}
                stats = dict(plc.stats)
            if os.path.exists(os.path.join(sdir, "drop")):
                for c in list(self.conns):
                    try:
                        c.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass
                try:
                    os.unlink(os.path.join(sdir, "drop"))
                except OSError:
                    pass
            write_json(os.path.join(sdir, "mem.json"), mem)
            write_json(os.path.join(sdir, "stats.json"), stats)
            time.sleep(0.05)


def parse_cpf(body):
    if len(body) < 8:
        return None
    count = struct.unpack_from("<H", body, 6)[0]
    o, items = 8, []
    for _ in range(min(count, 4)):
        if len(body) - o < 4:
            return None
        t, n = struct.unpack_from("<HH", body, o)
        o += 4
        if n > len(body) - o:
            return None
        items.append((t, bytes(body[o:o + n])))
        o += n
    return items


def recv_exact(conn, n):
    b = b""
    while len(b) < n:
        chunk = conn.recv(n - len(b))
        if not chunk:
            raise ConnectionError("closed")
        b += chunk
    return b


def read_text(path):
    try:
        with open(path) as fh:
            return fh.read().strip()
    except OSError:
        return ""


def write_json(path, obj):
    tmp = path + ".tmp"
    with open(tmp, "w") as fh:
        json.dump(obj, fh)
    os.replace(tmp, path)


def main():
    argv = sys.argv[1:]
    if len(argv) < 2:
        sys.exit(__doc__)
    port, sdir = int(argv[0]), argv[1]
    connected, max_bytes = True, 236
    rest = argv[2:]
    while rest:
        k = rest.pop(0)
        if k == "--no-connected":
            connected = False
        elif k == "--max-bytes" and rest:
            max_bytes = int(rest.pop(0))
        else:
            sys.exit("unknown option " + k)
    os.makedirs(sdir, exist_ok=True)
    Server(port, sdir, connected, max_bytes).run()


if __name__ == "__main__":
    main()
