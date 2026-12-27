"""Misbehaving Mitsubishi PLCs for the chaos run (ci/chaos.sh). Python standard library only.

usage: melsec_chaos.py proxy <port> <target port> <seconds>
       melsec_chaos.py garbage <port> <seconds>

proxy    sits between the connector and the MELSEC emulator (server/connectors/melsec/tests/melsec_emulator.py)
         and corrupts what the PLC answers (MC protocol 3E and 4E frames over TCP): data lengths that
         lie (huge, zero, off by a few), other subheaders (a 4E answer to a 3E request, ASCII, junk),
         foreign serial numbers, end codes with and without error information, data longer or
         shorter than asked for, truncated, duplicated and split frames, stalls and resets. Each
         connection corrupts a share of the frames of its own (none to 40 %).
garbage  a "PLC" on TCP and UDP <port>: answers every request with a random response (sometimes
         with the right subheader, serial and length), random bytes, or nothing.
"""

import random
import socket
import struct
import sys
import threading
import time

EXTREME16 = [0, 1, 2, 3, 0xFFFF, 0x8000, 0x1002, 0x1003, 4098]


def head_len(sub):
    return 13 if sub == 0xD4 else 9


def recv_frame(sock, buf):
    """One MC response from sock (after buf), or None when the peer is gone."""
    while True:
        if len(buf) >= 2:
            if buf[0] not in (0xD0, 0xD4):
                return None, b""
            h = head_len(buf[0])
            if len(buf) >= h:
                n = struct.unpack_from("<H", buf, h - 2)[0]
                if len(buf) >= h + n:
                    return buf[:h + n], buf[h + n:]
        d = sock.recv(65536)
        if not d:
            return None, b""
        buf += d


def mutate(frame, rnd, rate):
    """A list of byte strings to send instead of frame, and whether to close afterwards."""
    b = bytearray(frame)
    if rnd.random() >= rate:
        return [bytes(b)], False
    h = head_len(b[0])
    r = rnd.random()
    if r < 0.10:                                  # the data length lies
        struct.pack_into("<H", b, h - 2, rnd.choice(EXTREME16 + [len(b) - h + rnd.randint(-4, 4)]) & 0xFFFF)
        return [bytes(b)], True
    if r < 0.18:                                  # another subheader
        b[0] = rnd.choice([0xD4 if b[0] == 0xD0 else 0xD0, 0x50, 0x44, 0x00, 0xFF])
        if rnd.random() < 0.3:
            b[1] = rnd.randint(1, 255)
        return [bytes(b)], rnd.random() < 0.5
    if r < 0.28 and h == 13:                      # a foreign serial number: a late reply
        b[2] ^= rnd.randint(1, 255)
        return [bytes(b), bytes(frame)] if rnd.random() < 0.5 else [bytes(b)], False
    if r < 0.40:                                  # an end code, with or without error information
        b[h:h + 2] = struct.pack("<H", rnd.choice([0xC051, 0xC056, 0xC059, 0xC05B, 0x4031, 0x0055, 0xFFFF]))
        if rnd.random() < 0.5:
            del b[h + 2:]
            b += bytes(rnd.randint(0, 255) for _ in range(rnd.choice([0, 3, 9, 20])))
        struct.pack_into("<H", b, h - 2, len(b) - h)
        return [bytes(b)], False
    if r < 0.52:                                  # data longer or shorter than asked for, length consistent
        if rnd.random() < 0.5 and len(b) > h + 2:
            del b[rnd.randrange(h + 2, len(b)):]
        else:
            b += bytes(rnd.randint(0, 255) for _ in range(rnd.randint(1, 40)))
        struct.pack_into("<H", b, h - 2, len(b) - h)
        return [bytes(b)], False
    if r < 0.62:                                  # truncated, then closed
        return [bytes(b[:rnd.randrange(1, len(b))])], True
    if r < 0.72:                                  # duplicated
        return [bytes(b), bytes(b)], False
    if r < 0.82:                                  # split into small pieces
        cuts = sorted(rnd.sample(range(1, len(b)), min(len(b) - 1, rnd.randint(1, 5))))
        parts, last = [], 0
        for c in cuts:
            parts.append(bytes(b[last:c]))
            last = c
        parts.append(bytes(b[last:]))
        return parts, False
    if r < 0.90:                                  # stall
        time.sleep(rnd.choice([0.2, 0.6, 1.5]))
        return [bytes(b)], False
    if r < 0.95:                                  # an ASCII-code answer
        return [b"D00000FF03FF00" + bytes(rnd.randint(0x30, 0x46) for _ in range(rnd.randint(4, 30)))], True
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
    four = request is not None and len(request) >= 4 and request[0] == 0x54
    if rnd.random() < 0.2:
        four = not four
    sub = bytes([0xD4 if four else 0xD0, 0 if rnd.random() < 0.9 else rnd.randint(0, 255)])
    serial = b""
    if four:
        serial = (request[2:4] if request is not None and len(request) >= 4 and rnd.random() < 0.6
                  else bytes([rnd.randint(0, 255), rnd.randint(0, 255)])) + b"\x00\x00"
    route = bytes([0, 0xFF, 0xFF, 0x03, 0])
    end = struct.pack("<H", rnd.choice([0, 0, 0, 0xC056, 0xC059, 0x4031]))
    data = bytes(rnd.randint(0, 255) for _ in range(rnd.choice([0, 1, 2, 3, 4, 18, 40, 200, 4100])))
    n = len(end) + len(data) if rnd.random() < 0.8 else rnd.choice(EXTREME16)
    return sub + serial + route + struct.pack("<H", n & 0xFFFF) + end + data


def garbage_tcp(conn, seed):
    rnd = random.Random(seed)
    conn.settimeout(2)
    try:
        while True:
            d = conn.recv(4096)
            if not d:
                return
            k = rnd.random()
            if k < 0.6:
                conn.sendall(random_response(rnd, d))
            elif k < 0.8:
                conn.sendall(bytes(rnd.randint(0, 255) for _ in range(rnd.randint(1, 64))))
            elif k < 0.9:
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
            d, peer = sock.recvfrom(8192)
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
