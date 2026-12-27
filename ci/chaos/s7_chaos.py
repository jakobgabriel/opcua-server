#!/usr/bin/env python3
"""Misbehaving S7 peers for ci/chaos.sh (Python stdlib only).

s7_chaos.py s7 PORT SECONDS
    An S7comm "PLC" (ISO-on-TCP, what the s7 connector talks to): it accepts the connection and the PDU
    negotiation, then answers reads and writes correctly about half the time and otherwise with
    error classes, wrong item counts and return codes, short or oversized data, wrong PDU
    references, broken TPKT lengths, garbage, late answers or a hang-up.

s7_chaos.py proxy PORT TARGET_PORT SECONDS
    A proxy in front of a real S7CommPlus PLC (the emulator of server/connectors/s7plus/tests/s7plus_emulator.py)
    that corrupts the PLC's replies: flipped and inserted bytes, truncated, duplicated or
    split frames, stalls and hang-ups. Sessions get far enough to reach the connector's own
    S7CommPlus parser for every kind of reply.
"""
import os, random, socket, struct, sys, threading, time

MODE = sys.argv[1]


def tpkt(payload):
    return struct.pack(">BBH", 3, 0, len(payload) + 4) + payload


def recv_tpkt(c):
    head = b""
    while len(head) < 4:
        b = c.recv(4 - len(head))
        if not b:
            return None
        head += b
    n = struct.unpack(">H", head[2:4])[0] - 4
    body = b""
    while len(body) < n:
        b = c.recv(n - len(body))
        if not b:
            return None
        body += b
    return body


# ---- s7: a fake S7comm PLC ----

COTP_CC = bytes.fromhex("11d00001000100c0010ac1020100c2020102")
DT = b"\x02\xf0\x80"


def s7_reply(rnd, req):
    """Answer one S7 job (req = the S7 PDU after the COTP DT header)."""
    if len(req) < 10 or req[0] != 0x32:
        return os.urandom(rnd.randrange(1, 40))
    rosctr, ref = req[1], req[4:6]
    plen = struct.unpack(">H", req[6:8])[0]
    par = req[10:10 + plen]
    if rosctr == 0x07:  # userdata (SZL, block lists): a short, mostly broken answer
        data = bytes([0xFF, 0x09]) + struct.pack(">H", 8) + os.urandom(rnd.choice([0, 4, 8, 64]))
        p = bytes.fromhex("000112081284010100000000") if rnd.random() < 0.5 else os.urandom(12)
        return b"\x32\x07\x00\x00" + ref + struct.pack(">HH", len(p), len(data)) + p + data
    fn = par[0] if par else 0
    err = b"\x00\x00"
    k = rnd.random()
    if fn == 0xF0:  # setup communication
        jobs = rnd.choice([1, 1, 3, 8, 0, 255])  # parallel jobs: the connector pipelines up to 8 requests
        p = bytes([0xF0, 0x00]) + struct.pack(">HHH", jobs, jobs, rnd.choice([240, 240, 480, 0, 18, 65535]))
        data = b""
    elif fn == 0x04 and len(par) >= 2:  # read var
        n = par[1]
        items = []
        for i in range(n):
            it = par[2 + 12 * i:14 + 12 * i]
            ln = struct.unpack(">H", it[4:6])[0] if len(it) == 12 else 1
            size = {0x01: 1, 0x02: 1, 0x03: 1, 0x04: 2, 0x05: 2, 0x06: 4, 0x07: 4, 0x08: 4}.get(it[3] if len(it) == 12 else 2, 1)
            nbytes = ln * size
            j = rnd.random()
            if k < 0.5 or j < 0.6:
                body = os.urandom(nbytes)
                tsize = 0x03 if it and len(it) == 12 and it[3] == 0x01 else 0x04
                ln_field = nbytes * 8 if tsize == 0x04 else nbytes
                rc = 0xFF
            elif j < 0.75:
                body, tsize, ln_field, rc = b"", 0x00, 0, rnd.choice([0x05, 0x06, 0x07, 0x0A, 0x01, 0x03])
            elif j < 0.9:
                body = os.urandom(rnd.randrange(0, nbytes + 1))
                tsize, ln_field, rc = 0x04, rnd.choice([nbytes * 8, 0xFFFF, 1, 0]), 0xFF
            else:
                body = os.urandom(rnd.randrange(0, 600))
                tsize, ln_field, rc = rnd.choice([0x03, 0x04, 0x09, 0x05, 0x99]), rnd.randrange(65536), 0xFF
            items.append(bytes([rc, tsize]) + struct.pack(">H", ln_field) + body + (b"\x00" if len(body) % 2 and i < n - 1 else b""))
        count = n if rnd.random() < 0.85 else rnd.randrange(256)
        if rnd.random() < 0.1:
            items = items[: rnd.randrange(len(items) + 1)]
        p = bytes([0x04, count])
        data = b"".join(items)
    elif fn == 0x05 and len(par) >= 2:  # write var
        n = par[1]
        p = bytes([0x05, n if rnd.random() < 0.85 else rnd.randrange(256)])
        data = bytes(0xFF if rnd.random() < 0.7 else rnd.choice([0x05, 0x07, 0x0A, 0x03]) for _ in range(n))
    else:
        p, data = bytes([fn, 0]), b""
    if k > 0.9:
        err = bytes([rnd.choice([0x81, 0x82, 0x83, 0x84, 0x85, 0x87, 0xD2]), rnd.randrange(256)])
    if rnd.random() < 0.05:
        ref = os.urandom(2)
    return b"\x32\x03\x00\x00" + ref + struct.pack(">HH", len(p), len(data)) + err + p + data


def serve_s7(c, end, seed):
    rnd = random.Random(seed)
    c.settimeout(5)
    try:
        if recv_tpkt(c) is None:
            return
        c.sendall(tpkt(COTP_CC if rnd.random() < 0.95 else os.urandom(rnd.randrange(1, 30))))
        while time.time() < end:
            body = recv_tpkt(c)
            if body is None or len(body) < 3:
                return
            ans = DT + s7_reply(rnd, body[3:])
            k = rnd.random()
            if k < 0.04:
                return  # hang up
            if k < 0.08:
                time.sleep(2)  # longer than the connector's timeout
                continue
            if k < 0.12:
                frame = struct.pack(">BBH", 3, 0, rnd.choice([0, 1, 3, 4, 7, 65535])) + ans
            elif k < 0.16:
                frame = os.urandom(rnd.randrange(1, 300))
            elif k < 0.20:
                frame = tpkt(ans)[: rnd.randrange(1, len(ans) + 4)]
            elif k < 0.24:
                frame = tpkt(b"\x02\xf0\x00" + ans[3:])  # not the last fragment
            else:
                frame = tpkt(ans)
            if rnd.random() < 0.2:  # trickle it out
                for i in range(0, len(frame), 3):
                    c.sendall(frame[i:i + 3])
                    time.sleep(0.001)
            else:
                c.sendall(frame)
    except OSError:
        pass
    finally:
        c.close()


# ---- proxy: corrupts the replies of a real S7CommPlus PLC ----

def mutate(rnd, chunk):
    k = rnd.random()
    b = bytearray(chunk)
    if k < 0.35:
        for _ in range(rnd.randrange(1, 4)):
            if b:
                b[rnd.randrange(len(b))] = rnd.randrange(256)
    elif k < 0.5:
        b = b[: rnd.randrange(len(b) + 1)]
    elif k < 0.6:
        pos = rnd.randrange(len(b) + 1)
        b[pos:pos] = os.urandom(rnd.randrange(1, 64))
    elif k < 0.7:
        b = b + b
    elif k < 0.8 and len(b) > 8:  # an integer field set to an extreme
        pos = rnd.randrange(len(b) - 4)
        b[pos:pos + 4] = rnd.choice([b"\xff\xff\xff\xff", b"\x00\x00\x00\x00", b"\x7f\xff\xff\xff", b"\x80\x00\x00\x00"])
    else:
        b = bytearray(os.urandom(len(b)))
    return bytes(b)


def pump(src, dst, rnd, corrupt, stop):
    try:
        while not stop.is_set():
            data = src.recv(65536)
            if not data:
                break
            if corrupt:
                k = rnd.random()
                if k < 0.12:
                    data = mutate(rnd, data)
                elif k < 0.14:
                    break  # hang up
                elif k < 0.16:
                    time.sleep(rnd.choice([0.5, 2.0]))
                elif k < 0.22:  # split into small pieces (valid, tests reassembly)
                    for i in range(0, len(data), 5):
                        dst.sendall(data[i:i + 5])
                    continue
            dst.sendall(data)
    except OSError:
        pass
    finally:
        stop.set()
        for s in (src, dst):
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass


def serve_proxy(c, target, seed):
    rnd = random.Random(seed)
    try:
        u = socket.create_connection(("127.0.0.1", target), timeout=3)
    except OSError:
        c.close()
        return
    u.settimeout(None)
    c.settimeout(None)
    stop = threading.Event()
    t = threading.Thread(target=pump, args=(c, u, random.Random(seed + 1), False, stop), daemon=True)
    t.start()
    pump(u, c, rnd, True, stop)
    t.join(5)
    c.close()
    u.close()


def main():
    port = int(sys.argv[2])
    end = time.time() + float(sys.argv[-1])
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(16)
    srv.settimeout(1)
    n = 0
    while time.time() < end:
        try:
            c, _ = srv.accept()
        except socket.timeout:
            continue
        n += 1
        if MODE == "s7":
            threading.Thread(target=serve_s7, args=(c, end, n), daemon=True).start()
        else:
            threading.Thread(target=serve_proxy, args=(c, int(sys.argv[3]), n), daemon=True).start()
    print(f"s7_chaos {MODE}: {n} connections")


main()
