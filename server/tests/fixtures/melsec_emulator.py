"""A Mitsubishi MELSEC PLC as an MC protocol server (binary 3E and 4E frames), for the melsec
end-to-end tests (test_e2e.c) and the chaos run.

Python standard library only. It listens for TCP and UDP on the same port and answers
Batch Read (04 01) and Batch Write (14 01) in word and bit units, and Read CPU Model Name
(01 01). The request format follows --series: ql and fx5 take 3-byte device numbers and
1-byte device codes (subcommands 0000/0001), iqr 4-byte numbers and 2-byte codes
(subcommands 0002/0003); the other format answers C059, as a real CPU does.

Its framing and device codes were checked against the source of an independent MC protocol
client, the Python "pymcprotocol" package (MIT); see docs/mitsubishi-melsec.md.

usage: melsec_emulator.py <port> <state dir> [--series ql|iqr|fx5] [--max-conns <n>]
It listens on 127.0.0.1, or on $EMU_HOST.

Memory: bit devices X Y B SB DX DY (8192 points), M L F V S SM (8192), TS TC SS SC CS CC (2048);
word devices D SD R (32768 words), W SW (8192), ZR (65536), Z (20), TN SN CN (2048). An access
past the end answers C056. SD203 reports the operating status.

Initial values:
    D0..D99 = 0..99, D100..D101 = 12.5 as float32 (low word first), D300 = 0x1234 (BCD),
    D302..D304 = "Line 1", M5 on, X1F on, Y10 on, W10 = 1, R5 = 5, ZR100 = 777,
    TN0 = 100, CN2 = 7, TS0 on, CC2 off.

The test drives it through files in <state dir>:
    poke     "<device><number> <hex bytes>" per line, the bytes as on the wire (words low
             byte first; e.g. "D10 2A00"): written, then removed
    mode     the status SD203 reports: 0 RUN (default), 2 STOP, 3 PAUSE
    mute     present: requests get no answer (the PLC hangs)
    refuse   present: a Batch Read of more than one word or point answers C051
    drop     present: every TCP connection is closed, then the file is removed
and writes:
    mem.json   {"D0": "0000", ...} words D0..D399 (as on the wire), M0..M15 and Y0..Y1F as
               "0"/"1", W0..W1F, every 50 ms
    stats.json request counters, the largest read, frames seen, connections
"""

import json
import os
import socket
import struct
import sys
import threading
import time

# code -> (name, bit device, size, hex numbering)
DEVICES = {
    0x9C: ("X", True, 8192, True), 0x9D: ("Y", True, 8192, True), 0xA0: ("B", True, 8192, True),
    0xA1: ("SB", True, 8192, True), 0xA2: ("DX", True, 8192, True), 0xA3: ("DY", True, 8192, True),
    0x90: ("M", True, 8192, False), 0x92: ("L", True, 8192, False), 0x93: ("F", True, 8192, False),
    0x94: ("V", True, 8192, False), 0x98: ("S", True, 8192, False), 0x91: ("SM", True, 8192, False),
    0xC1: ("TS", True, 2048, False), 0xC0: ("TC", True, 2048, False), 0xC7: ("SS", True, 2048, False),
    0xC6: ("SC", True, 2048, False), 0xC4: ("CS", True, 2048, False), 0xC3: ("CC", True, 2048, False),
    0xA8: ("D", False, 32768, False), 0xA9: ("SD", False, 32768, False), 0xAF: ("R", False, 32768, False),
    0xB4: ("W", False, 8192, True), 0xB5: ("SW", False, 8192, True), 0xB0: ("ZR", False, 65536, True),
    0xCC: ("Z", False, 20, False), 0xC2: ("TN", False, 2048, False), 0xC8: ("SN", False, 2048, False),
    0xC5: ("CN", False, 2048, False),
}
BY_NAME = {v[0]: k for k, v in DEVICES.items()}
MODELS = {"ql": (b"Q03UDVCPU", 0x0366), "iqr": (b"R04CPU", 0x4800), "fx5": (b"FX5U-32MR/ES", 0x4A21)}


class Plc:
    def __init__(self, series):
        self.series = series
        self.lock = threading.Lock()
        self.bits = {c: bytearray(n) for c, (_, bit, n, _) in DEVICES.items() if bit}
        self.words = {c: bytearray(2 * n) for c, (_, bit, n, _) in DEVICES.items() if not bit}
        self.mode = 0
        self.mute = False
        self.refuse = False
        self.conns = set()
        self.stats = {"read": 0, "write": 0, "model": 0, "status": 0, "max_read": 0, "frames": [], "connections": 0,
                      "open": 0, "udp": 0, "refused_conns": 0, "dropped": 0, "bit_reads": 0, "bit_writes": 0}
        d = self.words[0xA8]
        for i in range(100):
            struct.pack_into("<H", d, 2 * i, i)
        d[200:204] = struct.pack("<f", 12.5)  # low word first, low byte first
        struct.pack_into("<H", d, 600, 0x1234)
        d[604:610] = b"Line 1"
        self.bits[0x90][5] = 1
        self.bits[0x9C][0x1F] = 1
        self.bits[0x9D][0x10] = 1
        struct.pack_into("<H", self.words[0xB4], 2 * 0x10, 1)
        struct.pack_into("<H", self.words[0xAF], 10, 5)
        struct.pack_into("<H", self.words[0xB0], 2 * 0x100, 777)
        struct.pack_into("<H", self.words[0xC2], 0, 100)
        struct.pack_into("<H", self.words[0xC5], 4, 7)
        self.bits[0xC1][0] = 1

    # ---- device memory
    def read_words(self, code, num, count):
        if code in self.bits:  # 16 points a word, the first point in bit 0
            m = self.bits[code]
            if num + 16 * count > len(m):
                return None
            out = bytearray()
            for w in range(count):
                v = sum(m[num + 16 * w + b] << b for b in range(16))
                out += struct.pack("<H", v)
            return bytes(out)
        m = self.words[code]
        if 2 * (num + count) > len(m):
            return None
        if code == 0xA9 and num <= 203 < num + count:
            struct.pack_into("<H", m, 2 * 203, self.mode)
            self.stats["status"] += 1
        return bytes(m[2 * num:2 * (num + count)])

    def write_words(self, code, num, data):
        count = len(data) // 2
        if code in self.bits:
            m = self.bits[code]
            if num + 16 * count > len(m):
                return False
            for w in range(count):
                v = struct.unpack_from("<H", data, 2 * w)[0]
                for b in range(16):
                    m[num + 16 * w + b] = (v >> b) & 1
            return True
        m = self.words[code]
        if 2 * (num + count) > len(m):
            return False
        m[2 * num:2 * (num + count)] = data
        return True

    # ---- frames
    def handle(self, frame):
        """A request frame -> the response frame, or None for no answer."""
        if len(frame) < 2:
            return None
        if frame[:2] == b"\x50\x00":
            head, serial = frame[2:7], None
            rest = frame[7:]
            kind = "3e"
        elif frame[:2] == b"\x54\x00" and len(frame) >= 6:
            serial = frame[2:4]
            head = frame[6:11]
            rest = frame[11:]
            kind = "4e"
        else:
            return None
        if len(rest) < 8:
            return None
        length = struct.unpack_from("<H", rest, 0)[0]
        body = rest[2:]
        if length != len(body):
            end, data = 0xC057, b""
        else:
            cmd, sub = struct.unpack_from("<HH", body, 2)
            with self.lock:
                if self.mute:
                    return None
                if kind not in self.stats["frames"]:
                    self.stats["frames"].append(kind)
                end, data = self.command(cmd, sub, body[6:])
        if end:  # error information: the route, then the command and subcommand
            data = head + body[2:6]
        payload = struct.pack("<H", end) + data
        if serial is None:
            return b"\xD0\x00" + head + struct.pack("<H", len(payload)) + payload
        return b"\xD4\x00" + serial + b"\x00\x00" + head + struct.pack("<H", len(payload)) + payload

    def device(self, req):
        """(code, number, count, rest) of a device part, or None."""
        if self.series == "iqr":
            if len(req) < 8:
                return None
            num, code, count = struct.unpack_from("<IHH", req, 0)
            return code, num, count, req[8:]
        if len(req) < 6:
            return None
        num = req[0] | req[1] << 8 | req[2] << 16
        return req[3], num, struct.unpack_from("<H", req, 4)[0], req[6:]

    def command(self, cmd, sub, req):
        if cmd == 0x0101:
            self.stats["model"] += 1
            name, code = MODELS[self.series]
            return 0, name.ljust(16) + struct.pack("<H", code)
        if cmd not in (0x0401, 0x1401):
            return 0xC059, b""
        base = 2 if self.series == "iqr" else 0
        if sub not in (base, base + 1):
            return 0xC059, b""
        bits = sub == base + 1
        dev = self.device(req)
        if dev is None:
            return 0xC061, b""
        code, num, count, data = dev
        if code not in DEVICES:
            return 0xC05A, b""
        if cmd == 0x0401:
            self.stats["read"] += 1
            self.stats["max_read"] = max(self.stats["max_read"], count)
            if self.refuse and count > 1:
                return 0xC051, b""
            if bits:
                self.stats["bit_reads"] += 1
                if code not in self.bits:
                    return 0xC05C, b""
                if count < 1 or count > 7168:
                    return 0xC051, b""
                m = self.bits[code]
                if num + count > len(m):
                    return 0xC056, b""
                out = bytearray((count + 1) // 2)
                for i in range(count):
                    out[i // 2] |= m[num + i] << (4 if i % 2 == 0 else 0)
                return 0, bytes(out)
            if count < 1 or count > 960:
                return 0xC051, b""
            out = self.read_words(code, num, count)
            return (0xC056, b"") if out is None else (0, out)
        self.stats["write"] += 1
        if bits:
            self.stats["bit_writes"] += 1
            if code not in self.bits:
                return 0xC05C, b""
            if len(data) != (count + 1) // 2:
                return 0xC061, b""
            m = self.bits[code]
            if num + count > len(m):
                return 0xC056, b""
            for i in range(count):
                m[num + i] = (data[i // 2] >> (4 if i % 2 == 0 else 0)) & 1
            return 0, b""
        if len(data) != 2 * count:
            return 0xC061, b""
        return (0, b"") if self.write_words(code, num, data) else (0xC056, b"")

    # ---- state files
    def poke(self, line):
        name, hexbytes = line.split(None, 1)
        for prefix in sorted(BY_NAME, key=len, reverse=True):
            if name.startswith(prefix):
                code = BY_NAME[prefix]
                num = int(name[len(prefix):], 16 if DEVICES[code][3] else 10)
                data = bytes.fromhex(hexbytes.replace(" ", ""))
                with self.lock:
                    if code in self.bits:
                        for i, b in enumerate(data):
                            self.bits[code][num + i] = b & 1
                    else:
                        self.words[code][2 * num:2 * num + len(data)] = data
                return

    def snapshot(self):
        out = {}
        with self.lock:
            m = self.words[0xA8]
            for w in range(400):
                out[f"D{w}"] = m[2 * w:2 * w + 2].hex()
            m = self.words[0xB4]
            for w in range(32):
                out[f"W{w:X}"] = m[2 * w:2 * w + 2].hex()
            for i in range(16):
                out[f"M{i}"] = str(self.bits[0x90][i])
            for i in range(32):
                out[f"Y{i:X}"] = str(self.bits[0x9D][i])
        return out


def write_json(path, obj):
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(obj, f)
    os.replace(tmp, path)


def recv_exact(conn, n):
    b = b""
    while len(b) < n:
        chunk = conn.recv(n - len(b))
        if not chunk:
            raise ConnectionError("closed")
        b += chunk
    return b


def serve_tcp(plc, conn, args):
    with plc.lock:
        plc.stats["connections"] += 1
        plc.stats["open"] += 1
        over = args["max_conns"] and plc.stats["open"] > args["max_conns"]
    try:
        if over:
            plc.stats["refused_conns"] += 1
            return
        with plc.lock:
            plc.conns.add(conn)
        while True:
            sub = recv_exact(conn, 2)
            if sub == b"\x50\x00":
                head = sub + recv_exact(conn, 7)
                length = struct.unpack_from("<H", head, 7)[0]
            elif sub == b"\x54\x00":
                head = sub + recv_exact(conn, 11)
                length = struct.unpack_from("<H", head, 11)[0]
            else:
                return  # not MC protocol binary: a real module drops the connection
            resp = plc.handle(head + recv_exact(conn, length))
            if resp is not None:
                conn.sendall(resp)
    except (ConnectionError, OSError):
        pass
    finally:
        with plc.lock:
            plc.stats["open"] -= 1
            plc.conns.discard(conn)
        conn.close()


def serve_udp(plc, sock):
    while True:
        try:
            data, peer = sock.recvfrom(8192)
        except OSError:
            return
        with plc.lock:
            plc.stats["udp"] += 1
        resp = plc.handle(data)
        if resp is not None:
            sock.sendto(resp, peer)


def watch(plc, sdir):
    while True:
        p = os.path.join(sdir, "poke")
        if os.path.exists(p):
            with open(p) as f:
                for line in f:
                    if line.strip():
                        plc.poke(line.strip())
            os.remove(p)
        p = os.path.join(sdir, "mode")
        if os.path.exists(p):
            with open(p) as f:
                txt = f.read().strip()
            if txt.isdigit():
                plc.mode = int(txt)
        else:
            plc.mode = 0
        plc.mute = os.path.exists(os.path.join(sdir, "mute"))
        plc.refuse = os.path.exists(os.path.join(sdir, "refuse"))
        p = os.path.join(sdir, "drop")
        if os.path.exists(p):
            with plc.lock:
                for c in list(plc.conns):
                    try:
                        c.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass
                plc.stats["dropped"] += 1
            os.remove(p)
        write_json(os.path.join(sdir, "mem.json"), plc.snapshot())
        with plc.lock:
            stats = json.loads(json.dumps(plc.stats))
        write_json(os.path.join(sdir, "stats.json"), stats)
        time.sleep(0.05)


def main():
    port, sdir = int(sys.argv[1]), sys.argv[2]
    args = {"series": "ql", "max_conns": 0}
    rest = sys.argv[3:]
    while rest:
        flag = rest.pop(0)
        if flag == "--series":
            args["series"] = rest.pop(0)
        elif flag == "--max-conns":
            args["max_conns"] = int(rest.pop(0))
    plc = Plc(args["series"])
    host = os.environ.get("EMU_HOST", "127.0.0.1")
    tcp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    tcp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    tcp.bind((host, port))
    tcp.listen(16)
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.bind((host, port))
    threading.Thread(target=serve_udp, args=(plc, udp), daemon=True).start()
    threading.Thread(target=watch, args=(plc, sdir), daemon=True).start()
    while True:
        conn, _ = tcp.accept()
        threading.Thread(target=serve_tcp, args=(plc, conn, args), daemon=True).start()


if __name__ == "__main__":
    main()
