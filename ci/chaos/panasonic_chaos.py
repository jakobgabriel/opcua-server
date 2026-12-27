"""Misbehaving Panasonic FP PLCs for the chaos run (ci/chaos.sh). Python standard library only.

usage: panasonic_chaos.py proxy <port> <target port> <seconds>
       panasonic_chaos.py garbage <port> <seconds>

proxy    sits between the connector and the FP emulator (server/connectors/panasonic/tests/panasonic_emulator.py)
         and corrupts what the PLC answers in MEWTOCOL-COM over TCP: too few and too many data and no
         hexadecimal digits (with a right checksum), wrong checksums, error replies, other headers,
         stations and commands, multi-frame marks, lines without an end, truncated, duplicated and
         split replies, stalls and resets. Each connection corrupts a share of the replies of its
         own (none to 40 %).
garbage  a "PLC" on TCP and UDP <port>: answers every command with a random reply (often a valid
         frame with the right number of words), random bytes, or nothing.
"""

import random
import re
import socket
import sys
import threading
import time


def bcc(data):
    x = 0
    for c in data:
        x ^= c
    return b"%02X" % x


def mutate(line, rnd, rate):
    """What to send instead of a reply line (without its CR), and whether to close afterwards."""
    if rnd.random() >= rate or len(line) < 8:
        return [line + b"\r"], False
    body = line[:-2]
    head, data = body[:6], body[6:]
    r = rnd.random()
    if r < 0.12:                                  # too few or too many data, with a right checksum
        data = data[:rnd.randrange(len(data) + 1)] if rnd.random() < 0.5 else data + b"0100" * rnd.randint(1, 30)
    elif r < 0.24:                                # no hexadecimal digits
        k = rnd.randrange(len(data) + 1)
        data = data[:k] + rnd.choice([b"G", b" ", b"-1", b"\0", b"$", b"\xff"]) + data[k + 1:]
    elif r < 0.34:                                # an error reply
        head, data = body[:3] + b"!", rnd.choice([b"61", b"60", b"42", b"65", b"53", b"00", b"99", b"6", b"6x", b"611"])
    elif r < 0.44:                                # another header, station or command
        head = rnd.choice([b"%02$RD", b"%EE$RD", b"%01$RC", b"%01#RD", b"<01$RT", b"$01$RD", b"%01$WD"])
    out = head + data
    if r < 0.44:
        return [out + bcc(out) + b"\r"], False
    if r < 0.52:                                  # a wrong checksum
        return [out + rnd.choice([b"00", b"ZZ", b"", b"FFF"]) + b"\r"], False
    if r < 0.58:                                  # announced as one of several frames, or another line end
        return [line + rnd.choice([b"&\r", b"\r\n", b"\r\r\r", b"\n"])], False
    if r < 0.62:                                  # a line that does not end
        return [b"%01$RD" + b"0100" * rnd.choice([10, 600, 3000])], rnd.random() < 0.5
    if r < 0.72:                                  # cut off, then closed
        return [line[:rnd.randrange(len(line) + 1)]], True
    if r < 0.80:                                  # twice
        return [line + b"\r"] * 2, False
    if r < 0.88:                                  # in pieces
        out = line + b"\r"
        cuts = [0, *sorted(rnd.randrange(len(out) + 1) for _ in range(4)), len(out)]
        return [out[a:b] for a, b in zip(cuts, cuts[1:])], False
    if r < 0.95:                                  # late
        time.sleep(rnd.choice([0.2, 0.6, 1.5]))
        return [line + b"\r"], False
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
    buf, close = b"", False
    try:
        while not close:
            d = plc.recv(65536)
            if not d:
                break
            buf += d
            while b"\r" in buf and not close:
                line, buf = buf.split(b"\r", 1)
                parts, close = mutate(line, rnd, rate)
                for p in parts:
                    client.sendall(p)
                    if len(parts) > 2:
                        time.sleep(0.01)
    except OSError:
        pass
    for s in (client, plc):
        s.close()


def random_reply(rnd, request):
    r = rnd.random()
    if r < 0.75:
        m = re.search(rb"#(R[A-Z])[A-Z]?(\d+)", request)
        n = rnd.choice([0, 1, 2, 27, 100, 505])
        if m and rnd.random() < 0.8:              # as many words as asked for
            d = m[2][:-2]
            half = len(d) // 2
            n = max(0, min(505, int(d[half:] or 0) - int(d[:half] or 0) + 1))
        data = b"".join(b"%02X%02X" % (rnd.randint(0, 255), rnd.randint(0, 255)) for _ in range(n))
        if b"#RT" in request:
            data = bytes(rnd.choice(b"0123456789ABCDEF") for _ in range(rnd.choice([16, 16, 16, 15, 4])))
        if b"#RCP" in request or b"#RCS" in request:
            data = bytes(rnd.choice(b"01") for _ in range(rnd.randint(0, 9)))
        out = request[:3] + rnd.choice([b"$", b"$", b"$", b"!"]) + request[4:6] + data
        return out + (bcc(out) if rnd.random() < 0.9 else b"**") + b"\r"
    return bytes(rnd.randint(0, 255) for _ in range(rnd.choice([1, 5, 60, 9000]))) + rnd.choice([b"", b"\r"])


def garbage_tcp(conn, seed):
    rnd = random.Random(seed)
    conn.settimeout(2)
    try:
        while True:
            d = conn.recv(4096)
            if not d:
                return
            k = rnd.random()
            if k < 0.85:
                conn.sendall(random_reply(rnd, d))
            elif k < 0.95:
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
            if rnd.random() < 0.85:
                sock.sendto(random_reply(rnd, d), peer)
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
    if sys.argv[1] == "proxy":
        port, target, seconds = int(sys.argv[2]), int(sys.argv[3]), float(sys.argv[4])
        serve(port, seconds, lambda c, n: proxy_conn(c, target, n))
    elif sys.argv[1] == "garbage":
        port, seconds = int(sys.argv[2]), float(sys.argv[3])
        udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        udp.bind(("127.0.0.1", port))
        threading.Thread(target=garbage_udp, args=(udp, 7, time.time() + seconds), daemon=True).start()
        serve(port, seconds, garbage_tcp)
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
