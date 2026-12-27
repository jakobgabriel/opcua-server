"""Misbehaving Beckhoff PLCs for the chaos run (ci/chaos.sh). Python standard library only.

usage: ads_chaos.py proxy <port> <target port> <seconds>
       ads_chaos.py garbage <port> <seconds>

proxy    sits between the connector and the ADS emulator (server/connectors/ads/tests/ads_emulator.py)
         and corrupts what the PLC answers: AMS/TCP and AMS lengths that lie, read and
         read/write results whose length field lies, notification streams with lying stamp,
         sample and size counts, symbol and datatype tables with corrupted entry lengths,
         truncated and duplicated frames, error codes, foreign invoke ids, stalls and resets.
         Each connection corrupts a share of the frames of its own (none to 40 %), so some
         run long enough to subscribe and expand and others break within a few frames.
garbage  a "PLC" that answers every request with a random AMS/TCP frame.
"""

import random
import socket
import struct
import sys
import threading
import time

AMS_TCP = 6
AMS_HDR = 32
CMD_READ, CMD_NOTE, CMD_RW = 2, 8, 9
EXTREME32 = [0, 1, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0xFFFFFFF0, 0x10000, 0x100000]
EXTREME16 = [0, 1, 0x7FFF, 0x8000, 0xFFFF]


def recv_frame(sock, buf):
    """One AMS/TCP frame from sock (bytes after buf), or None when the peer is gone."""
    while True:
        if len(buf) >= AMS_TCP:
            n = struct.unpack_from("<I", buf, 2)[0]
            if n > 64 << 20:
                return None, b""
            if len(buf) >= AMS_TCP + n:
                return buf[:AMS_TCP + n], buf[AMS_TCP + n:]
        d = sock.recv(65536)
        if not d:
            return None, b""
        buf += d


def put32(b, off, v):
    if off + 4 <= len(b):
        struct.pack_into("<I", b, off, v & 0xFFFFFFFF)


def put16(b, off, v):
    if off + 2 <= len(b):
        struct.pack_into("<H", b, off, v & 0xFFFF)


def corrupt_tables(b, rnd):
    """Symbol and datatype entries start with their own length and carry name/type/comment
    lengths: overwrite a few aligned fields in the payload with extreme values."""
    data = AMS_TCP + AMS_HDR + 8
    for _ in range(rnd.randint(1, 6)):
        if len(b) <= data + 4:
            return
        off = rnd.randrange(data, len(b) - 2)
        if rnd.random() < 0.5:
            put32(b, off, rnd.choice(EXTREME32))
        else:
            put16(b, off, rnd.choice(EXTREME16))


def mutate(frame, rnd, rate):
    """A list of byte strings to send instead of frame, and whether to close afterwards."""
    b = bytearray(frame)
    if len(b) < AMS_TCP + AMS_HDR or rnd.random() >= rate:
        return [bytes(b)], False
    cmd = struct.unpack_from("<H", b, AMS_TCP + 16)[0]
    data = AMS_TCP + AMS_HDR
    r = rnd.random()
    if r < 0.08:                                            # AMS/TCP length lies
        put32(b, 2, rnd.choice(EXTREME32 + [len(b) - AMS_TCP + rnd.randint(-40, 40)]))
        return [bytes(b)], True
    if r < 0.18:                                            # AMS cbData lies
        put32(b, AMS_TCP + 20, rnd.choice(EXTREME32 + [len(b) - data + rnd.randint(-16, 16)]))
        return [bytes(b)], False
    if r < 0.24:                                            # AMS error code
        put32(b, AMS_TCP + 24, rnd.choice([0x701, 0x705, 0x710, 0x745, 0x1861, 0xFFFFFFFF]))
        return [bytes(b)], False
    if r < 0.30:                                            # an answer to nobody
        put32(b, AMS_TCP + 28, rnd.getrandbits(32))
        return [bytes(b)], False
    if r < 0.48 and cmd in (CMD_READ, CMD_RW):              # the read length lies
        put32(b, data + 4, rnd.choice(EXTREME32 + [max(0, len(b) - data - 8 + rnd.randint(-8, 64))]))
        if rnd.random() < 0.3:
            put32(b, data, rnd.choice([0, 0x701, 0x706, 0x710, 0xFFFFFFFF]))   # ADS result
        return [bytes(b)], False
    if r < 0.62 and cmd == CMD_NOTE:                        # notification counts lie
        which = rnd.random()
        if which < 0.3:
            put32(b, data, rnd.choice(EXTREME32))           # length
        elif which < 0.55:
            put32(b, data + 4, rnd.choice(EXTREME32))       # stamps
        elif which < 0.8:
            put32(b, data + 16, rnd.choice(EXTREME32))      # samples of the first stamp
        else:
            put32(b, data + 24, rnd.choice(EXTREME32))      # size of the first sample
        return [bytes(b)], False
    if r < 0.78 and len(b) > data + 64:                     # symbol/datatype tables, sum results
        corrupt_tables(b, rnd)
        return [bytes(b)], False
    if r < 0.86:                                            # truncated, then gone
        return [bytes(b[:rnd.randrange(1, len(b))])], True
    if r < 0.92:                                            # the same answer twice
        return [bytes(b), bytes(b)], False
    if r < 0.96:                                            # random bytes in the data
        for _ in range(rnd.randint(1, 8)):
            if len(b) > data:
                b[rnd.randrange(data, len(b))] = rnd.getrandbits(8)
        return [bytes(b)], False
    return [], True                                         # reset


def pump(src, dst, rnd, rate, stop):
    buf = b""
    try:
        while not stop.is_set():
            frame, buf = recv_frame(src, buf)
            if frame is None:
                break
            if not rate:
                dst.sendall(frame)
                continue
            if rnd.random() < rate / 10:
                time.sleep(rnd.uniform(0.2, 1.5))           # a stalled PLC
            out, close = mutate(frame, rnd, rate)
            for piece in out:
                if rnd.random() < 0.2 and len(piece) > 2:   # split across segments
                    k = rnd.randrange(1, len(piece))
                    dst.sendall(piece[:k])
                    time.sleep(0.005)
                    dst.sendall(piece[k:])
                else:
                    dst.sendall(piece)
            if close:
                break
    except OSError:
        pass
    stop.set()
    for s in (src, dst):
        try:
            s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        s.close()


def proxy(port, target, seconds, seed):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(8)
    srv.settimeout(0.5)
    end, n = time.time() + seconds, 0
    while time.time() < end:
        try:
            c, _ = srv.accept()
        except socket.timeout:
            continue
        n += 1
        try:
            up = socket.create_connection(("127.0.0.1", target), timeout=2)
            up.settimeout(None)
        except OSError:
            c.close()
            continue
        stop, rnd = threading.Event(), random.Random(seed + n)
        # Each connection has its own temper: some are clean or nearly so and run long
        # enough to load the symbols, subscribe and expand, others break within frames.
        rate = rnd.choice([0.0, 0.002, 0.01, 0.03, 0.1, 0.4])
        threading.Thread(target=pump, args=(c, up, rnd, 0, stop), daemon=True).start()
        threading.Thread(target=pump, args=(up, c, rnd, rate if rate else 1e-9, stop), daemon=True).start()
    print(f"ads proxy: {n} connections", flush=True)


def garbage_reply(req, rnd):
    hdr = bytearray(req[AMS_TCP:AMS_TCP + AMS_HDR].ljust(AMS_HDR, b"\0"))
    hdr[0:8], hdr[8:16] = hdr[8:16], hdr[0:8]               # answer from the target
    put16(hdr, 18, 5 if rnd.random() < 0.7 else rnd.getrandbits(16))
    body = bytes(rnd.getrandbits(8) for _ in range(rnd.choice([0, 4, 8, 12, 40, 300, 3000])))
    if rnd.random() < 0.5 and len(body) >= 8:
        body = struct.pack("<II", 0, rnd.choice(EXTREME32)) + body[8:]
    put32(hdr, 20, len(body) if rnd.random() < 0.6 else rnd.choice(EXTREME32))
    put32(hdr, 24, 0 if rnd.random() < 0.7 else rnd.getrandbits(32))
    n = AMS_HDR + len(body) if rnd.random() < 0.8 else rnd.choice(EXTREME32)
    return struct.pack("<HI", 0, n) + bytes(hdr) + body


def garbage_client(c, rnd):
    buf = b""
    try:
        while True:
            req, buf = recv_frame(c, buf)
            if req is None or rnd.random() < 0.03:
                break
            c.sendall(garbage_reply(req, rnd))
            if rnd.random() < 0.1:                          # unsolicited frames too
                c.sendall(garbage_reply(req, rnd))
    except OSError:
        pass
    c.close()


def garbage(port, seconds, seed):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(8)
    srv.settimeout(0.5)
    end, n = time.time() + seconds, 0
    while time.time() < end:
        try:
            c, _ = srv.accept()
        except socket.timeout:
            continue
        n += 1
        threading.Thread(target=garbage_client, args=(c, random.Random(seed + n)), daemon=True).start()
    print(f"ads garbage: {n} connections", flush=True)


if __name__ == "__main__":
    seed = int(__import__("os").environ.get("SEED", "1"))
    if sys.argv[1] == "proxy":
        proxy(int(sys.argv[2]), int(sys.argv[3]), float(sys.argv[4]), seed)
    elif sys.argv[1] == "garbage":
        garbage(int(sys.argv[2]), float(sys.argv[3]), seed)
    else:
        sys.exit(__doc__)
