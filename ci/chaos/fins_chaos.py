"""Misbehaving Omron PLCs for the chaos run (ci/chaos.sh). Python standard library only.

usage: fins_chaos.py proxy <port> <target port> <seconds>
       fins_chaos.py garbage <port> <seconds>

proxy    sits between the connector and the FINS emulator (server/connectors/fins/tests/fins_emulator.py)
         and corrupts what the PLC answers over FINS/TCP: lengths that lie (huge, too small, off by
         a few), other FINS/TCP commands and error codes, responses without the response bit,
         foreign service ids, other command codes, end codes, data that is longer or shorter than
         asked for, truncated, duplicated and split frames, stalls and resets. Each connection
         corrupts a share of the frames of its own (none to 40 %).
garbage  a "PLC" on TCP and UDP <port>: TCP answers the handshake and then every frame with a
         random FINS/TCP frame or random bytes; UDP answers every datagram with a random
         response (sometimes with the right service id), random bytes or nothing.
"""

import random
import socket
import struct
import sys
import threading
import time

TCP_HDR = 16
EXTREME32 = [0, 1, 7, 8, 9, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x10000, 2056, 2057]


def recv_frame(sock, buf):
    """One FINS/TCP frame from sock (after buf), or None when the peer is gone."""
    while True:
        if len(buf) >= TCP_HDR:
            n = struct.unpack_from(">I", buf, 4)[0]
            if n < 8 or n > 1 << 20:
                return None, b""
            if len(buf) >= 8 + n:
                return buf[:8 + n], buf[8 + n:]
        d = sock.recv(65536)
        if not d:
            return None, b""
        buf += d


def mutate(frame, rnd, rate):
    """A list of byte strings to send instead of frame, and whether to close afterwards."""
    b = bytearray(frame)
    if rnd.random() >= rate:
        return [bytes(b)], False
    body = TCP_HDR
    r = rnd.random()
    if r < 0.10:                                  # FINS/TCP length lies
        struct.pack_into(">I", b, 4, rnd.choice(EXTREME32 + [len(b) - 8 + rnd.randint(-6, 6)]) & 0xFFFFFFFF)
        return [bytes(b)], True
    if r < 0.18:                                  # another FINS/TCP command or an error code
        struct.pack_into(">I", b, 8 + rnd.choice([0, 4]), rnd.choice([0, 1, 3, 5, 0x20, 0x25, 0xFFFFFFFF]))
        return [bytes(b)], False
    if r < 0.26 and len(b) > body:                # not a response
        b[body] &= ~0x40
        return [bytes(b)], False
    if r < 0.36 and len(b) > body + 9:            # a foreign service id: a late reply
        b[body + 9] ^= rnd.randint(1, 255)
        return [bytes(b), bytes(frame)] if rnd.random() < 0.5 else [bytes(b)], False
    if r < 0.44 and len(b) > body + 11:           # another command code
        b[body + 10:body + 12] = bytes([rnd.randint(0, 255), rnd.randint(0, 255)])
        return [bytes(b)], False
    if r < 0.54 and len(b) > body + 13:           # an end code
        b[body + 12:body + 14] = bytes([rnd.choice([0x01, 0x02, 0x11, 0x20, 0x22, 0x80, 0xFF]), rnd.randint(0, 255)])
        return [bytes(b)], False
    if r < 0.64:                                  # data longer or shorter than asked for, length consistent
        if rnd.random() < 0.5 and len(b) > body + 14:
            del b[rnd.randrange(body + 14, len(b)):]
        else:
            b += bytes(rnd.randint(0, 255) for _ in range(rnd.randint(1, 40)))
        struct.pack_into(">I", b, 4, len(b) - 8)
        return [bytes(b)], False
    if r < 0.72:                                  # truncated, then closed
        return [bytes(b[:rnd.randrange(1, len(b))])], True
    if r < 0.80:                                  # duplicated
        return [bytes(b), bytes(b)], False
    if r < 0.88:                                  # split into small pieces
        cuts = sorted(rnd.sample(range(1, len(b)), min(len(b) - 1, rnd.randint(1, 5))))
        parts, last = [], 0
        for c in cuts:
            parts.append(bytes(b[last:c]))
            last = c
        parts.append(bytes(b[last:]))
        return parts, False
    if r < 0.94:                                  # stall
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


def random_response(rnd, request=None):
    sid = request[9] if request and len(request) >= 10 and rnd.random() < 0.6 else rnd.randint(0, 255)
    cmd = request[10:12] if request and len(request) >= 12 and rnd.random() < 0.7 else bytes([rnd.randint(0, 255)] * 2)
    head = bytes([rnd.choice([0xC0, 0xC1, 0x40, 0x80, 0xFF]), 0, 2, 0, 0, 0, 0, 1, 0, sid])
    end = bytes([rnd.choice([0, 0, 0x11, 0x80]), rnd.choice([0, 0x40, 0x03])])
    return head + cmd + end + bytes(rnd.randint(0, 255) for _ in range(rnd.choice([0, 1, 2, 3, 4, 40, 200, 2100])))


def garbage_tcp(conn, seed):
    rnd = random.Random(seed)
    conn.settimeout(2)
    try:
        while True:
            d = conn.recv(4096)
            if not d:
                return
            if len(d) >= 16 and d[:4] == b"FINS" and struct.unpack_from(">I", d, 8)[0] == 0 and rnd.random() < 0.7:
                conn.sendall(b"FINS" + struct.pack(">III", 16, 1, 0) + struct.pack(">II", 239, 1))
                continue
            k = rnd.random()
            if k < 0.4:
                body = random_response(rnd, d[16:] if len(d) > 16 else None)
                n = len(body) + 8 if rnd.random() < 0.8 else rnd.choice(EXTREME32)
                conn.sendall(b"FINS" + struct.pack(">III", n & 0xFFFFFFFF, rnd.choice([2, 2, 3, 1, 9]),
                                                   rnd.choice([0, 0, 1, 0x20])) + body)
            elif k < 0.7:
                conn.sendall(bytes(rnd.randint(0, 255) for _ in range(rnd.randint(1, 64))))
            elif k < 0.85:
                time.sleep(rnd.choice([0.1, 0.5, 1.5]))
            else:
                return
    except OSError:
        pass
    finally:
        conn.close()


def garbage_udp(sock, seed, deadline):
    rnd = random.Random(seed)
    sock.settimeout(0.5)
    while time.time() < deadline:
        try:
            d, peer = sock.recvfrom(4096)
        except socket.timeout:
            continue
        except OSError:
            return
        k = rnd.random()
        try:
            if k < 0.6:
                sock.sendto(random_response(rnd, d), peer)
            elif k < 0.8:
                sock.sendto(bytes(rnd.randint(0, 255) for _ in range(rnd.randint(0, 30))), peer)
            # else: no answer
        except OSError:
            pass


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
        udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        udp.bind(("127.0.0.1", port))
        threading.Thread(target=garbage_udp, args=(udp, 7, time.time() + seconds), daemon=True).start()
        serve(port, seconds, garbage_tcp)
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
