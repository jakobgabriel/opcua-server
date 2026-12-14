"""An Omron CJ2 PLC as a FINS server, for the fins end-to-end tests (test_e2e.c).

Python standard library only. It listens for FINS/TCP and FINS/UDP on the same port and
answers Memory Area Read (01 01), Memory Area Write (01 02, words and bits), Controller
Data Read (05 01) and Controller Status Read (06 01). FINS/TCP starts with the node
address handshake; the PLC is node --node, and a client asking for node 0 gets 239,
240, ... Frames to another node (DA1) are not answered, as on a real network.

Its framing and area codes were checked against the source of two independent FINS clients: libfins
(C, MIT) and the Python "fins" package; see docs/omron-fins.md.

usage: fins_emulator.py <port> <state dir> [--node <n>] [--max-conns <n>]
It listens on 127.0.0.1, or on $EMU_HOST (the laptop lab, lab/plcsim, sets 0.0.0.0).

Memory (CS/CJ codes): CIO 0xB0, W 0xB1, H 0xB2, A 0xB3 (6144 words each), D 0x82 (32768
words), EM banks 0..2 0xA0.. (32768 words), timer/counter PV 0x89 and completion flags
0x09 (timers 0..4095 at 0, counters at 0x8000). Bit codes (0x30.., 0x02, 0x20..) write
single bits. An access past the end of an area answers end code 11 03.

Initial values:
    D0..D99 = 0..99, D100..D101 = 12.5 as REAL (low word first), D300 = 0x1234 (BCD),
    D302..D304 = "Line 1", CIO0 = 0x0020 (bit 5), W10 = 0x0001, H5 = 5, E0_100 = 777,
    T0 = 100, C2 = 7, TF0 on, CF2 off.

The test drives it through files in <state dir>:
    poke     "<area><word> <hex words>" per line (e.g. "D10 002A"): written, then removed
    mode     the CPU mode to report: 0 PROGRAM, 2 MONITOR, 4 RUN (default)
    mute     present: requests get no answer (the PLC hangs)
    refuse   present: Memory Area Read of more than one word answers 11 04
    drop     present: every FINS/TCP connection is closed (as an Ethernet unit closes idle
             connections), then the file is removed
    fatal    "<hex flags>": the fatal error flags Controller Status Read reports
and reads:
    mem.json   {"D0": "0000", ...} words D0..D399, CIO0..9, W0..19, H0..9, E0_100..109, every 50 ms
    stats.json request counters, the largest read, handshakes, nodes, connections
"""

import json
import os
import socket
import struct
import sys
import threading
import time

AREAS = {  # word code -> (name, words)
    0xB0: ("CIO", 6144), 0xB1: ("W", 6144), 0xB2: ("H", 6144), 0xB3: ("A", 6144),
    0x82: ("D", 32768), 0xA0: ("E0_", 32768), 0xA1: ("E1_", 32768), 0xA2: ("E2_", 32768),
    0x89: ("TC", 65536),
}
BIT_TO_WORD = {0x30: 0xB0, 0x31: 0xB1, 0x32: 0xB2, 0x33: 0xB3, 0x02: 0x82, 0x20: 0xA0, 0x21: 0xA1, 0x22: 0xA2}
FLAGS = 0x09
NAMES = {"CIO": 0xB0, "W": 0xB1, "H": 0xB2, "A": 0xB3, "D": 0x82, "E0_": 0xA0, "E1_": 0xA1, "E2_": 0xA2,
         "T": 0x89}


class Plc:
    def __init__(self, node):
        self.node = node
        self.lock = threading.Lock()
        self.mem = {code: bytearray(2 * words) for code, (_, words) in AREAS.items()}
        self.flags = bytearray(65536)
        self.mode = 4
        self.mute = False
        self.refuse = False
        self.fatal = 0
        self.conns = set()
        self.stats = {"read": 0, "write": 0, "cpu_data": 0, "cpu_status": 0, "max_read": 0, "handshakes": 0,
                      "nodes": [], "connections": 0, "open": 0, "udp": 0, "wrong_node": 0, "refused_conns": 0, "dropped": 0,
                      "src_nodes": []}
        d = self.mem[0x82]
        for i in range(100):
            struct.pack_into(">H", d, 2 * i, i)
        hi, lo = struct.unpack(">HH", struct.pack(">f", 12.5))
        struct.pack_into(">HH", d, 200, lo, hi)  # low word first
        struct.pack_into(">H", d, 600, 0x1234)
        d[604:610] = b"Line 1"
        struct.pack_into(">H", self.mem[0xB0], 0, 0x0020)
        struct.pack_into(">H", self.mem[0xB1], 20, 0x0001)
        struct.pack_into(">H", self.mem[0xB2], 10, 5)
        struct.pack_into(">H", self.mem[0xA0], 200, 777)
        struct.pack_into(">H", self.mem[0x89], 0, 100)
        struct.pack_into(">H", self.mem[0x89], 2 * (0x8000 + 2), 7)
        self.flags[0] = 1

    # ---- commands
    def handle(self, frame):
        """A FINS command frame -> the response frame, or None for no answer."""
        if len(frame) < 12 or frame[0] & 0x40:
            return None
        icf, rsv, gct, dna, da1, da2, sna, sa1, sa2, sid = frame[:10]
        if da1 not in (self.node, 0):
            self.stats["wrong_node"] += 1
            return None
        if sa1 not in self.stats["src_nodes"]:
            self.stats["src_nodes"].append(sa1)
        cmd = frame[10:12]
        body = frame[12:]
        with self.lock:
            if self.mute:
                return None
            end, data = self.command(cmd, body)
        head = bytes([0xC0, 0, 2, sna, sa1, sa2, dna, self.node, da2, sid])
        return head + cmd + struct.pack(">H", end) + data

    def command(self, cmd, body):
        if cmd == b"\x01\x01":
            if len(body) != 6:
                return 0x1002, b""
            code, addr, bit, count = body[0], struct.unpack(">H", body[1:3])[0], body[3], struct.unpack(">H", body[4:6])[0]
            self.stats["read"] += 1
            self.stats["max_read"] = max(self.stats["max_read"], count)
            if self.refuse and count > 1:
                return 0x1104, b""
            if code == FLAGS:
                if addr + count > len(self.flags):
                    return 0x1103, b""
                return 0, bytes(self.flags[addr:addr + count])
            if code not in AREAS:
                return 0x1101, b""
            if count < 1 or count > 999:
                return 0x1104, b""
            m = self.mem[code]
            if 2 * (addr + count) > len(m):
                return 0x1103, b""
            return 0, bytes(m[2 * addr:2 * (addr + count)])
        if cmd == b"\x01\x02":
            if len(body) < 6:
                return 0x1002, b""
            code, addr, bit, count = body[0], struct.unpack(">H", body[1:3])[0], body[3], struct.unpack(">H", body[4:6])[0]
            data = body[6:]
            self.stats["write"] += 1
            if code in BIT_TO_WORD:
                if len(data) != count or bit > 15:
                    return 0x1003, b""
                m = self.mem[BIT_TO_WORD[code]]
                for i, b in enumerate(data):
                    w, bt = addr + (bit + i) // 16, (bit + i) % 16
                    if 2 * w + 2 > len(m):
                        return 0x1103, b""
                    v = struct.unpack_from(">H", m, 2 * w)[0]
                    v = v | (1 << bt) if b & 1 else v & ~(1 << bt)
                    struct.pack_into(">H", m, 2 * w, v)
                return 0, b""
            if code in (FLAGS, 0x89):
                return 0x2101, b""  # read-only here
            if code not in AREAS:
                return 0x1101, b""
            if len(data) != 2 * count:
                return 0x1003, b""
            m = self.mem[code]
            if 2 * (addr + count) > len(m):
                return 0x1103, b""
            m[2 * addr:2 * (addr + count)] = data
            return 0, b""
        if cmd == b"\x05\x01":
            self.stats["cpu_data"] += 1
            return 0, b"CJ2M-CPU31".ljust(20) + b"02.00".ljust(20) + bytes(118)
        if cmd == b"\x06\x01":
            self.stats["cpu_status"] += 1
            return 0, bytes([1 if self.mode else 0, self.mode]) + struct.pack(">H", self.fatal) + bytes(22)
        return 0x0401, b""  # undefined command

    # ---- state files
    def poke(self, line):
        name, hexwords = line.split(None, 1)
        for prefix in sorted(NAMES, key=len, reverse=True):
            if name.startswith(prefix):
                code, word = NAMES[prefix], int(name[len(prefix):])
                data = bytes.fromhex(hexwords.replace(" ", ""))
                with self.lock:
                    self.mem[code][2 * word:2 * word + len(data)] = data
                return

    def snapshot(self):
        out = {}
        with self.lock:
            for name, code, start, n in (("D", 0x82, 0, 400), ("CIO", 0xB0, 0, 10), ("W", 0xB1, 0, 20),
                                         ("H", 0xB2, 0, 10), ("E0_", 0xA0, 100, 10)):
                m = self.mem[code]
                for w in range(start, start + n):
                    out[f"{name}{w}"] = m[2 * w:2 * w + 2].hex()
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


def tcp_frame(command, error, body=b""):
    return b"FINS" + struct.pack(">III", 8 + len(body), command, error) + body


def serve_tcp(plc, conn, args):
    with plc.lock:
        plc.stats["connections"] += 1
        plc.stats["open"] += 1
        over = args["max_conns"] and plc.stats["open"] > args["max_conns"]
    try:
        head = recv_exact(conn, 16)
        if head[:4] != b"FINS":
            conn.sendall(tcp_frame(3, 1))
            return
        length, command, _ = struct.unpack(">III", head[4:16])
        body = recv_exact(conn, length - 8)
        if command != 0 or len(body) < 4:
            conn.sendall(tcp_frame(3, 3))
            return
        if over:
            plc.stats["refused_conns"] += 1
            conn.sendall(tcp_frame(1, 0x20, bytes(8)))
            return
        client = body[3]
        if client == 0:
            with plc.lock:
                client = 239 + len(plc.stats["nodes"]) % 15
        with plc.lock:
            plc.stats["handshakes"] += 1
            plc.stats["nodes"].append(client)
        conn.sendall(tcp_frame(1, 0, struct.pack(">II", client, plc.node)))
        with plc.lock:
            plc.conns.add(conn)
        while True:
            head = recv_exact(conn, 16)
            if head[:4] != b"FINS":
                conn.sendall(tcp_frame(3, 1))
                return
            length, command, _ = struct.unpack(">III", head[4:16])
            if length < 8 or length > 8 + 2048:
                conn.sendall(tcp_frame(3, 2))
                return
            body = recv_exact(conn, length - 8)
            if command != 2:
                conn.sendall(tcp_frame(3, 3))
                return
            resp = plc.handle(body)
            if resp is not None:
                conn.sendall(tcp_frame(2, 0, resp))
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
            data, peer = sock.recvfrom(4096)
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
            plc.mode = 4
        plc.mute = os.path.exists(os.path.join(sdir, "mute"))
        plc.refuse = os.path.exists(os.path.join(sdir, "refuse"))
        p = os.path.join(sdir, "fatal")
        if os.path.exists(p):
            with open(p) as f:
                txt = f.read().strip()
            try:
                plc.fatal = int(txt, 16) & 0xFFFF
            except ValueError:
                pass
        else:
            plc.fatal = 0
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
    args = {"node": 1, "max_conns": 0}
    rest = sys.argv[3:]
    while rest:
        flag = rest.pop(0)
        if flag == "--node":
            args["node"] = int(rest.pop(0))
        elif flag == "--max-conns":
            args["max_conns"] = int(rest.pop(0))
    plc = Plc(args["node"])
    tcp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    tcp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    tcp.bind((os.environ.get("EMU_HOST", "127.0.0.1"), port))
    tcp.listen(16)
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.bind((os.environ.get("EMU_HOST", "127.0.0.1"), port))
    threading.Thread(target=serve_udp, args=(plc, udp), daemon=True).start()
    threading.Thread(target=watch, args=(plc, sdir), daemon=True).start()
    while True:
        conn, _ = tcp.accept()
        threading.Thread(target=serve_tcp, args=(plc, conn, args), daemon=True).start()


if __name__ == "__main__":
    main()
