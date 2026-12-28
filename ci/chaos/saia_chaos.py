"""Misbehaving Saia PCDs for the chaos run (ci/chaos.sh). Python standard library only.

usage: saia_chaos.py proxy <port> <target port> <seconds>
       saia_chaos.py garbage <port> <seconds>

proxy    sits between the connectors and the PCD emulator (server/connectors/saia/tests/saia_emulator.py) and
         corrupts what the PLC answers over Ether-S-Bus: too few and too many data, NAKs, other
         sequence numbers and kinds (with a right length and checksum), wrong lengths and checksums,
         truncated, duplicated, swapped, lost and late datagrams. Each client gets a share of
         corrupted replies of its own (none to 40 %).
garbage  a "PLC" on UDP <port>: answers every request with a random reply (often a valid telegram with
         the right sequence number and the right number of elements), random bytes, or nothing.
"""

import random
import select
import socket
import struct
import sys
import time


def crc16(data):
    c = 0
    for b in data:
        c ^= b << 8
        for _ in range(8):
            c = (c << 1 ^ 0x1021 if c & 0x8000 else c << 1) & 0xFFFF
    return c


def telegram(seq, kind, data):
    b = struct.pack(">LBBHB", len(data) + 11, 0, 0, seq & 0xFFFF, kind) + data
    return b + struct.pack(">H", crc16(b))


def rand_bytes(rnd, n):
    return bytes(rnd.getrandbits(8) for _ in range(n))


def mutate(b, rnd, rate):
    """The datagrams to send instead of a reply, each with its delay."""
    if rnd.random() >= rate or len(b) < 11:
        return [(0, b)]
    seq, kind, data = struct.unpack(">H", b[6:8])[0], b[8], b[9:-2]
    r = rnd.random()
    if r < 0.15:                                  # too few or too many data
        data = data[:rnd.randrange(len(data) + 1)] if rnd.random() < 0.5 else data + rand_bytes(rnd, rnd.choice([1, 4, 128, 1400]))
        return [(0, telegram(seq, kind, data))]
    if r < 0.25:                                  # a refusal
        return [(0, telegram(seq, 2, struct.pack(">H", rnd.choice([0, 1, 2, 3, 4, 5, 65535]))))]
    if r < 0.35:                                  # the reply to something else
        return [(0, telegram(seq + rnd.choice([-1, 1, 255, 256]), kind, data))]
    if r < 0.45:                                  # another kind of telegram
        return [(0, telegram(seq, rnd.choice([0, 1, 2, 3, 255]), data))]
    if r < 0.52:                                  # a wrong length
        return [(0, struct.pack(">L", rnd.choice([0, 1, 10, len(b) - 1, len(b) + 1, 0x7FFFFFFF, 0xFFFFFFFF])) + b[4:])]
    if r < 0.62:                                  # flipped bits
        k = rnd.randrange(len(b))
        return [(0, b[:k] + bytes([b[k] ^ 1 << rnd.randrange(8)]) + b[k + 1:])]
    if r < 0.70:                                  # cut off
        return [(0, b[:rnd.randrange(len(b) + 1)])]
    if r < 0.80:                                  # several times
        return [(0, b)] * rnd.randint(2, 5)
    if r < 0.90:                                  # late, after the next request
        return [(rnd.choice([0.2, 0.6, 1.5]), b)]
    return []                                     # lost


def proxy(port, target, seconds):
    srv = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    srv.bind(("127.0.0.1", port))
    clients, late, deadline, n = {}, [], time.time() + seconds, 0   # peer -> (socket to the PLC, random, rate)
    while time.time() < deadline:
        socks = [srv] + [c[0] for c in clients.values()]
        ready, _, _ = select.select(socks, [], [], 0.05)
        for s in ready:
            try:
                d, peer = s.recvfrom(4096)
            except OSError:                       # the emulator is away
                continue
            if s is srv:
                if peer not in clients:
                    if len(clients) > 200:        # the connector takes a new port each time it reconnects
                        clients.pop(next(iter(clients)))[0].close()
                    n += 1
                    rnd = random.Random(n)
                    up = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                    up.connect(("127.0.0.1", target))
                    clients[peer] = (up, rnd, rnd.choice([0.0, 0.05, 0.15, 0.4]))
                try:
                    clients[peer][0].send(d)
                except OSError:
                    pass
                continue
            for p, (up, rnd, rate) in list(clients.items()):
                if up is s:
                    late += [(time.time() + wait, m, p) for wait, m in mutate(d, rnd, rate)]
        now = time.time()
        for _, m, p in [x for x in late if x[0] <= now]:
            try:
                srv.sendto(m, p)
            except OSError:
                pass
        late = [x for x in late if x[0] > now]


def random_reply(rnd, req):
    if rnd.random() > 0.8 or len(req) < 13:
        return rand_bytes(rnd, rnd.choice([0, 1, 5, 13, 60, 1472, 9000]))
    seq, cmd = struct.unpack(">H", req[6:8])[0], req[10]
    if rnd.random() < 0.15:
        return telegram(seq, 2, struct.pack(">H", rnd.randint(0, 6)))
    n = rnd.choice([0, 1, 2, 4, 12, 128, 1400])
    if rnd.random() < 0.8:                        # as much as was asked for
        count = req[11] + 1
        n = {0x1B: 1, 0x1D: 1, 0x20: 9}.get(cmd, (count + 7) // 8 if cmd in (2, 3, 5) else 4 * count)
    data = rand_bytes(rnd, n)
    if cmd == 0x1B and rnd.random() < 0.8:
        data = rnd.choice([b"R", b"R", b"S", b"H", b"C", b"D", b"X", b"\0"])
    return telegram(seq, 1, data)


def garbage(port, seconds):
    rnd = random.Random(7)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1", port))
    sock.settimeout(0.5)
    deadline = time.time() + seconds
    while time.time() < deadline:
        try:
            d, peer = sock.recvfrom(8192)
            if rnd.random() < 0.9:
                sock.sendto(random_reply(rnd, d), peer)
        except OSError:
            pass


def main():
    if sys.argv[1] == "proxy":
        proxy(int(sys.argv[2]), int(sys.argv[3]), float(sys.argv[4]))
    elif sys.argv[1] == "garbage":
        garbage(int(sys.argv[2]), float(sys.argv[3]))
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
