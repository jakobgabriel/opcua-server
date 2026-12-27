"""A Saia PCD as an Ether-S-Bus server, for the saia end-to-end tests (test_e2e.c), the fault harness
and the chaos run.

Python standard library only. It answers on UDP: read registers, timers, counters, flags, inputs,
outputs and data blocks, write all but inputs and data blocks, CPU status, station number and
firmware. It checks length, checksum and station; a request to another station gets no answer.

Telegrams, commands and codes were checked against Wireshark's dissector and two independent
clients; see docs/saia-pcd.md. It was not checked against a real PCD.

usage: saia_emulator.py <port> <state dir> [station]
It listens on 127.0.0.1, or on $EMU_HOST. The station number is 10 unless given.

Memory: R 0..4095, T and C 0..1599, F 0..8191, I and O 0..511, DB10 with 100 elements. A request
past the end, or for another data block, is answered with NAK 1.

Initial values:
    R0..R99 = 0..99, R100 = 12.5 as ffp, R101 = 12.5 as float32, R102 = -5, F5 on, I31 on,
    T3 = 250, C1400 = 7, DB10.0..99 = 1000..1099

The test drives it through files in <state dir>:
    poke      "<R|T|C|F|I|O|DB10><first> <value>..." per line (DB10 as "DB10.<first>"): written,
              then removed
    mode      the CPU's status letter: R (default), S STOP, H HALT, C conditional RUN
    mute      present: requests get no answer (the PLC hangs)
    late      present: every answer comes 0.5 s late
    lose      present: the first of every two equal requests in a row is lost
    refuse    present: a read of more than one element answers NAK 1
    protect   present: writes answer NAK 2 (password)
    nostation present: the station number is not told (NAK 1)
and writes:
    mem.json   {"R0": "0", ...} R0..R399, F0..F31, O0..O31, T3, C1400, every 50 ms
    stats.json request counters, the largest reads, repeated requests
"""

import json
import os
import re
import socket
import struct
import sys
import threading
import time

READ = {0x06: "R", 0x07: "T", 0x00: "C", 0x02: "F", 0x03: "I", 0x05: "O"}
WRITE = {0x0E: "R", 0x0F: "T", 0x0A: "C", 0x0B: "F", 0x0D: "O"}
BITS = "FIO"


class Nak(Exception):
    pass


def crc16(data):
    c = 0
    for b in data:
        c ^= b << 8
        for _ in range(8):
            c = (c << 1 ^ 0x1021 if c & 0x8000 else c << 1) & 0xFFFF
    return c


def telegram(seq, kind, data):
    b = struct.pack(">LBBHB", len(data) + 11, 0, 0, seq, kind) + data
    return b + struct.pack(">H", crc16(b))


class Plc:
    def __init__(self, station):
        self.lock = threading.Lock()
        self.station = station
        self.mem = {"R": [0] * 4096, "T": [0] * 1600, "C": [0] * 1600, "F": [0] * 8192, "I": [0] * 512, "O": [0] * 512,
                    "DB10": list(range(1000, 1100))}
        self.status = "R"
        self.mute = self.late = self.lose = self.refuse = self.protect = self.nostation = False
        self.last, self.lost = None, False
        self.stats = {"read": 0, "write": 0, "status": 0, "max_words": 0, "max_bits": 0, "repeated": 0, "bad": 0, "unknown": 0}
        r = self.mem["R"]
        r[:100] = range(100)
        r[100] = 0xC8000044                       # ffp: 0xC80000 * 2^(0x44 - 88)
        r[101] = struct.unpack(">L", struct.pack(">f", 12.5))[0]
        r[102] = 0xFFFFFFFB
        self.mem["F"][5] = self.mem["I"][31] = 1
        self.mem["T"][3], self.mem["C"][1400] = 250, 7

    def read(self, area, start, count):
        m = self.mem.get(area)
        if m is None or start + count > len(m) or (self.refuse and count > 1):
            raise Nak(1)
        v = m[start:start + count]
        k = "max_bits" if area in BITS else "max_words"
        self.stats["read"] += 1
        self.stats[k] = max(self.stats[k], count)
        if area in BITS:
            if count > 128:
                raise Nak(1)
            return bytes(sum(b << i for i, b in enumerate(v[j:j + 8])) for j in range(0, count, 8))
        if count > 32:
            raise Nak(1)
        return struct.pack(">%dL" % count, *v)

    def write(self, area, d):
        self.stats["write"] += 1
        if self.protect:
            raise Nak(2)
        if len(d) < 3 or d[0] != len(d) - 2:
            raise Nak(1)
        start = struct.unpack(">H", d[1:3])[0]
        if area in BITS:
            v = [d[4 + i // 8] >> i % 8 & 1 for i in range(d[3] + 1)]
        else:
            v = list(struct.unpack(">%dL" % ((len(d) - 3) // 4), d[3:]))
        if start + len(v) > len(self.mem[area]):
            raise Nak(1)
        self.mem[area][start:start + len(v)] = v

    def command(self, cmd, d):
        """The data of the reply, or None for an ACK."""
        if cmd in READ:
            n, first = struct.unpack(">BH", d)
            return self.read(READ[cmd], first, n + 1)
        if cmd == 0x96:
            n, db, first = struct.unpack(">BHH", d)
            return self.read("DB%d" % db, first, n + 1)
        if cmd in WRITE:
            return self.write(WRITE[cmd], d)
        if cmd == 0x1B:
            self.stats["status"] += 1
            return self.status.encode()
        if cmd == 0x1D and not self.nostation:
            return bytes([self.station])
        if cmd == 0x20:
            return b"D3M560A1\0"
        self.stats["unknown"] += 1
        raise Nak(1)

    def handle(self, b):
        with self.lock:
            if len(b) < 13 or struct.unpack(">L", b[:4])[0] != len(b) or b[4:6] != b"\0\0" or b[8] != 0 or \
                    crc16(b[:-2]) != struct.unpack(">H", b[-2:])[0]:
                self.stats["bad"] += 1
                return None
            if self.mute or b[9] not in (self.station, 255):
                return None
            again = b == self.last
            self.stats["repeated"] += again
            self.last = b
            if self.lose and not again:
                return None
            seq = struct.unpack(">H", b[6:8])[0]
            try:
                d = self.command(b[10], b[11:-2])
                return telegram(seq, 2, b"\0\0") if d is None else telegram(seq, 1, d)
            except (struct.error, IndexError):
                return telegram(seq, 2, b"\0\1")
            except Nak as e:
                return telegram(seq, 2, struct.pack(">H", e.args[0]))

    # ---- state files
    def poke(self, line):
        m = re.fullmatch(r"(DB10|[RTCFIO])\.?(\d+)((?: -?\d+)+)", line.strip())
        with self.lock:
            v = [int(x) & 0xFFFFFFFF for x in m[3].split()]
            self.mem[m[1]][int(m[2]):int(m[2]) + len(v)] = v

    def snapshot(self):
        with self.lock:
            out = {f"R{i}": str(v) for i, v in enumerate(self.mem["R"][:400])}
            for a in "FO":
                out.update({f"{a}{i}": str(v) for i, v in enumerate(self.mem[a][:32])})
            out.update({"T3": str(self.mem["T"][3]), "C1400": str(self.mem["C"][1400])})
        return out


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
        try:
            with open(path("mode")) as f:
                plc.status = f.read().strip()[:1] or "R"
        except OSError:
            plc.status = "R"
        for n in ("mute", "late", "lose", "refuse", "protect", "nostation"):
            setattr(plc, n, os.path.exists(path(n)))
        write_json(path("mem.json"), plc.snapshot())
        with plc.lock:
            stats = dict(plc.stats)
        write_json(path("stats.json"), stats)
        time.sleep(0.05)


def main():
    port, sdir = int(sys.argv[1]), sys.argv[2]
    plc = Plc(int(sys.argv[3]) if len(sys.argv) > 3 else 10)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((os.environ.get("EMU_HOST", "127.0.0.1"), port))
    threading.Thread(target=watch, args=(plc, sdir), daemon=True).start()
    while True:
        try:
            d, peer = sock.recvfrom(4096)
        except ConnectionError:
            continue
        r = plc.handle(d)
        if r is None:
            continue
        if plc.late:
            time.sleep(0.5)
        sock.sendto(r, peer)


if __name__ == "__main__":
    main()
