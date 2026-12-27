"""Misbehaving EtherNet/IP controllers for the chaos run (ci/chaos.sh). Python standard library only.

usage: cip_chaos.py proxy <port> <target port> <seconds>
       cip_chaos.py garbage <port> <seconds>

proxy    sits between the connector and the Logix emulator (server/connectors/cip/tests/cip_emulator.py)
         and corrupts what the controller answers: encapsulation lengths that lie, other commands,
         sessions and status codes, foreign sender contexts (late replies), SendRRData item counts
         and lengths that do not add up, CIP replies without the reply bit, general and extended
         status codes, Multiple Service Packet offsets outside the reply, type codes and handles,
         data that is longer or shorter than asked for, truncated, duplicated and split frames,
         stalls and resets. Each connection corrupts a share of the frames of its own (none to 40 %).
garbage  a "controller" on TCP <port>: registers sessions now and then and answers every request
         with a random encapsulation frame, a random CIP reply or random bytes.
"""

import random
import socket
import struct
import sys
import threading
import time

HDR = 24
EXTREME16 = [0, 1, 2, 7, 8, 0x7FFF, 0x8000, 0xFFFF, 4064, 4065]


def recv_frame(sock, buf):
    """One encapsulation frame from sock (after buf), or None when the peer is gone."""
    while True:
        if len(buf) >= HDR:
            n = struct.unpack_from("<H", buf, 2)[0]
            if len(buf) >= HDR + n:
                return buf[:HDR + n], buf[HDR + n:]
        d = sock.recv(65536)
        if not d:
            return None, b""
        buf += d


def cip_offset(b):
    """The offset of the CIP message in a SendRRData frame, or None."""
    if len(b) < HDR + 16 or struct.unpack_from("<H", b, 0)[0] != 0x6F:
        return None
    return HDR + 16


def mutate(frame, rnd, rate):
    """A list of byte strings to send instead of frame, and whether to close afterwards."""
    b = bytearray(frame)
    if rnd.random() >= rate:
        return [bytes(b)], False
    m = cip_offset(b)
    r = rnd.random()
    if r < 0.08:                                  # encapsulation length lies
        struct.pack_into("<H", b, 2, rnd.choice(EXTREME16 + [max(0, len(b) - HDR + rnd.randint(-6, 6))]))
        return [bytes(b)], True
    if r < 0.14:                                  # another command, session or status
        k = rnd.choice([0, 4, 8])
        if k == 0:
            struct.pack_into("<H", b, 0, rnd.choice([0x65, 0x66, 0x70, 0x04, 0xFFFF]))
        elif k == 4:
            struct.pack_into("<I", b, 4, rnd.randint(0, 0xFFFFFFFF))
        else:
            struct.pack_into("<I", b, 8, rnd.choice([1, 2, 3, 0x64, 0x65, 0x69, 0xFFFFFFFF]))
        return [bytes(b)], False
    if r < 0.22:                                  # a foreign sender context: a late reply
        b[12 + rnd.randrange(8)] ^= rnd.randint(1, 255)
        return ([bytes(b), bytes(frame)] if rnd.random() < 0.5 else [bytes(b)]), False
    if r < 0.30 and m:                            # item count or item lengths that do not add up
        k = rnd.choice([HDR + 6, HDR + 10, HDR + 14])
        struct.pack_into("<H", b, k, rnd.choice(EXTREME16))
        return [bytes(b)], False
    if r < 0.38 and m and len(b) > m + 3:         # not a reply, or another general/extended status
        if rnd.random() < 0.3:
            b[m] &= 0x7F
        else:
            b[m + 2] = rnd.choice([0x01, 0x04, 0x05, 0x06, 0x08, 0x13, 0x1E, 0xFF])
            b[m + 3] = rnd.choice([0, 0, 1, 2, 200])
        return [bytes(b)], False
    if r < 0.48 and m and len(b) > m + 8:         # MSP offsets, type codes, handles, counts
        k = rnd.randrange(m + 4, min(len(b) - 1, m + 40))
        struct.pack_into("<H", b, k, rnd.choice(EXTREME16 + [0x02A0, 0x0FCE, 0xC4, 0xCA, 0xC1]))
        return [bytes(b)], False
    if r < 0.58 and m:                            # CIP data longer or shorter, lengths consistent
        if rnd.random() < 0.5 and len(b) > m + 4:
            del b[rnd.randrange(m + 4, len(b)):]
        else:
            b += bytes(rnd.randint(0, 255) for _ in range(rnd.randint(1, 60)))
        struct.pack_into("<H", b, 2, len(b) - HDR)
        struct.pack_into("<H", b, HDR + 14, len(b) - m)
        return [bytes(b)], False
    if r < 0.68:                                  # truncated, then closed
        return [bytes(b[:rnd.randrange(1, len(b))])], True
    if r < 0.76:                                  # duplicated
        return [bytes(b), bytes(b)], False
    if r < 0.86:                                  # split into small pieces
        cuts = sorted(rnd.sample(range(1, len(b)), min(len(b) - 1, rnd.randint(1, 5))))
        parts, last = [], 0
        for c in cuts:
            parts.append(bytes(b[last:c]))
            last = c
        parts.append(bytes(b[last:]))
        return parts, False
    if r < 0.93:                                  # stall
        time.sleep(rnd.choice([0.2, 0.6, 1.5]))
        return [bytes(b)], False
    return [], True                               # reset


def proxy_conn(client, target_port, seed):
    rnd = random.Random(seed)
    rate = rnd.choice([0.0, 0.05, 0.15, 0.4])
    try:
        plc = socket.create_connection(("127.0.0.1", target_port), timeout=5)
    except OSError:
        client.close()
        return
    plc.settimeout(None)

    def upstream():
        try:
            while True:
                d = client.recv(65536)
                if not d:
                    break
                plc.sendall(d)
        except OSError:
            pass
        for s in (plc, client):
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    threading.Thread(target=upstream, daemon=True).start()
    buf = b""
    try:
        while True:
            frame, buf = recv_frame(plc, buf)
            if frame is None:
                break
            parts, close = mutate(frame, rnd, rate)
            for p in parts:
                client.sendall(p)
                if len(parts) > 2:
                    time.sleep(0.01)
            if close:
                break
    except OSError:
        pass
    for s in (client, plc):
        try:
            s.close()
        except OSError:
            pass


def random_cip(rnd, service):
    svc = (service if service is not None and rnd.random() < 0.7 else rnd.randint(0, 255)) | (0x80 if rnd.random() < 0.9 else 0)
    ext = rnd.choice([0, 0, 1, 2, 255])
    head = bytes([svc, 0, rnd.choice([0, 0, 0x06, 0x1E, 0x05, 0xFF]), ext]) + bytes(rnd.randint(0, 255) for _ in range(2 * ext))
    body = bytes(rnd.randint(0, 255) for _ in range(rnd.choice([0, 1, 2, 4, 6, 10, 40, 500, 3000])))
    if rnd.random() < 0.4:
        body = struct.pack("<H", rnd.choice([0xC1, 0xC4, 0xCA, 0xCB, 0x02A0, 0x1234])) + body
    return head + body


def garbage(conn, seed):
    rnd = random.Random(seed)
    conn.settimeout(2)
    buf = b""
    try:
        while True:
            frame, buf = recv_frame(conn, buf)
            if frame is None:
                return
            cmd, _, session = struct.unpack_from("<HHI", frame)
            ctx = frame[12:20] if rnd.random() < 0.8 else bytes(rnd.randint(0, 255) for _ in range(8))
            k = rnd.random()
            if cmd == 0x65 and k < 0.7:
                conn.sendall(struct.pack("<HHII8sI", 0x65, 4, rnd.randint(1, 0xFFFFFFFF), 0, ctx, 0) + b"\x01\x00\x00\x00")
            elif k < 0.55:
                svc = frame[HDR + 16] if len(frame) > HDR + 16 else None
                msg = random_cip(rnd, svc)
                items = struct.pack("<IHHHHHH", 0, 0, rnd.choice([2, 2, 1, 3, 0xFFFF]), 0, 0, 0xB2,
                                    len(msg) if rnd.random() < 0.85 else rnd.choice(EXTREME16)) + msg
                n = len(items) if rnd.random() < 0.85 else rnd.choice(EXTREME16)
                conn.sendall(struct.pack("<HHII8sI", rnd.choice([0x6F, 0x6F, 0x65, 0x70]), n & 0xFFFF, session,
                                         rnd.choice([0, 0, 0x64, 0x65, 3]), ctx, 0) + items)
            elif k < 0.75:
                conn.sendall(bytes(rnd.randint(0, 255) for _ in range(rnd.randint(1, 80))))
            elif k < 0.9:
                time.sleep(rnd.choice([0.1, 0.5, 1.5]))
            else:
                return
    except OSError:
        pass
    finally:
        conn.close()


def serve(port, seconds, handler):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(16)
    srv.settimeout(0.5)
    deadline = time.time() + seconds
    n = 0
    while time.time() < deadline:
        try:
            conn, _ = srv.accept()
        except socket.timeout:
            continue
        n += 1
        threading.Thread(target=handler, args=(conn, n), daemon=True).start()
    srv.close()


def main():
    mode = sys.argv[1]
    if mode == "proxy":
        port, target, seconds = int(sys.argv[2]), int(sys.argv[3]), float(sys.argv[4])
        serve(port, seconds, lambda c, n: proxy_conn(c, target, n))
    elif mode == "garbage":
        port, seconds = int(sys.argv[2]), float(sys.argv[3])
        serve(port, seconds, garbage)
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
