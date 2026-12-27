"""Misbehaving Keyence KV PLCs for the chaos run (ci/chaos.sh). Python standard library only.

usage: keyence_chaos.py proxy <port> <target port> <seconds>
       keyence_chaos.py garbage <port> <seconds>

proxy    sits between the connector and the KV emulator (server/connectors/keyence/tests/keyence_emulator.py)
         and corrupts what the PLC answers in Host Link over TCP: too few and too many values,
         numbers out of range, with signs, letters or many digits, error replies, other line ends
         and none, binary bytes, lines without an end, truncated, duplicated and split replies,
         stalls and resets. Each connection corrupts a share of the replies of its own (none to 40 %).
garbage  a "PLC" on TCP and UDP <port>: answers every command with a random reply (sometimes with
         the right number of values), random bytes, or nothing.
"""

import random
import re
import socket
import sys
import threading
import time


def mutate(line, rnd, rate):
    """What to send instead of a reply line (without its end), and whether to close afterwards."""
    if rnd.random() >= rate:
        return [line + b"\r\n"], False
    words = line.split(b" ")
    i = rnd.randrange(len(words))
    r = rnd.random()
    if r < 0.12:                                  # too few or too many values
        words = words[:i] if rnd.random() < 0.5 else words + [b"00001"] * rnd.randint(1, 30)
    elif r < 0.30:                                # one value that is none
        words[i] = rnd.choice([b"65536", b"99999999999", b"4294967296", b"-1", b"+00001", b"0x1F", b"FFFF", b"", b"1.5", b"0" * 300])
    elif r < 0.40:                                # an error reply
        words = [rnd.choice([b"E0", b"E1", b"E2", b"E4", b"E5", b"E6", b"E9", b"E", b"E10"])]
    elif r < 0.46:                                # OK, or an answer to something else
        words = [rnd.choice([b"OK", b"57", b"0", b"NG"])]
    out = b" ".join(words)
    if r < 0.46:
        return [out + b"\r\n"], False
    if r < 0.56:                                  # another line end
        return [out + rnd.choice([b"\r", b"\n", b"\n\r", b"\r\n\r\n\r\n", b"\0\r\n"])], False
    if r < 0.62:                                  # binary bytes in it
        k = rnd.randrange(len(out) + 1)
        return [out[:k] + bytes(rnd.randint(0, 255) for _ in range(rnd.randint(1, 8))) + out[k:] + b"\r\n"], False
    if r < 0.66:                                  # a line that does not end
        return [b"00001 " * rnd.choice([10, 1000, 3000])], rnd.random() < 0.5
    if r < 0.74:                                  # cut off, then closed
        return [out[:rnd.randrange(len(out) + 1)]], True
    if r < 0.82:                                  # twice
        return [out + b"\r\n"] * 2, False
    if r < 0.90:                                  # in pieces
        out += b"\r\n"
        cuts = [0, *sorted(rnd.randrange(len(out) + 1) for _ in range(4)), len(out)]
        return [out[a:b] for a, b in zip(cuts, cuts[1:])], False
    if r < 0.96:                                  # late
        time.sleep(rnd.choice([0.2, 0.6, 1.5]))
        return [out + b"\r\n"], False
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
            while b"\r\n" in buf and not close:
                line, buf = buf.split(b"\r\n", 1)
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
    if r < 0.6:
        m = re.search(rb"RDS (\w+)\.\w (\d+)", request)
        n = int(m[2]) if m and rnd.random() < 0.8 else rnd.choice([0, 1, 2, 3, 100, 1100])
        if m and m[1][:1] in b"TC" and m[1][1:2].isdigit():
            n *= 3
        top = rnd.choice([1, 0xFFFF, 0xFFFF, 0xFFFFFFFF, 10 ** 12])
        return b" ".join(b"%05d" % rnd.randint(0, top) for _ in range(n)) + b"\r\n"
    if r < 0.75:
        return rnd.choice([b"OK", b"E0", b"E1", b"E5", b"0", b"1", b"57", b"000", b"012"]) + b"\r\n"
    return bytes(rnd.randint(0, 255) for _ in range(rnd.choice([1, 5, 60, 9000]))) + rnd.choice([b"", b"\r\n"])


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
