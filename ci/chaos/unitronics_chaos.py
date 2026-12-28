"""Misbehaving Unitronics PLCs for the chaos run (ci/chaos.sh). Python standard library only.

usage: unitronics_chaos.py proxy <port> <target port> <seconds>
       unitronics_chaos.py garbage <port> <seconds>

proxy    sits between the connector and the PLC emulator
         (server/connectors/unitronics/tests/unitronics_emulator.py) and corrupts what the PLC answers in
         PCOM over TCP: too few and too many data and no hexadecimal digits (with right checksums),
         other message ids, modes, units and commands, wrong lengths and checksums, truncated,
         duplicated and split replies, stalls and resets. Each connection corrupts a share of the
         replies of its own (none to 40 %).
garbage  a "PLC" on TCP <port>: answers every request with a random reply (often a valid message with
         the right number of values), random bytes, or nothing.
"""

import random
import socket
import struct
import sys
import threading
import time


def message(head, payload):
    """head: message id and mode."""
    return head[:3] + b"\0" + struct.pack("<H", len(payload) & 0xFFFF) + payload


def ascii_reply(head, body):
    return message(head, b"/A" + body + b"%02X\r" % (sum(body) & 0xFF))


def binary_reply(head, start, data):
    """start: the first 20 bytes of the binary header."""
    h = start + struct.pack("<H", len(data) & 0xFFFF)
    return message(head, h + struct.pack("<H", -sum(h) & 0xFFFF) + data + struct.pack("<H", -sum(data) & 0xFFFF) + b"\\")


def rand_bytes(rnd, n):
    return bytes(rnd.getrandbits(8) for _ in range(n))


def mutate(b, rnd, rate):
    """What to send instead of a reply, and whether to close afterwards."""
    if rnd.random() >= rate or len(b) < 15:
        return [b], False
    text = b[2] == 101
    first, data = (b[8:12], b[12:-3]) if text else (b[6:26], b[30:-3])
    make = lambda h, f, d: ascii_reply(h, f + d) if text else binary_reply(h, f, d)
    r = rnd.random()
    if r < 0.12:                                  # too few or too many data, with right checksums
        data = data[:rnd.randrange(len(data) + 1)] if rnd.random() < 0.5 else data + b"0001" * rnd.randint(1, 100)
        return [make(b, first, data)], False
    if r < 0.24:                                  # no hexadecimal digits
        k = rnd.randrange(len(data) + 1)
        return [make(b, first, data[:k] + rnd.choice([b"G", b" ", b"-1", b"\0", b"\xff"]) + data[k + 1:])], False
    if r < 0.34:                                  # the reply to something else
        return [make(struct.pack("<H", rnd.randrange(65536)) + b[2:3], first, data)], False
    if r < 0.40:                                  # another unit or command
        k = rnd.randrange(len(first))
        return [make(b, first[:k] + rnd.choice([b"0", b"7", b"R", b"\xfe"]) + first[k + 1:], data)], False
    if r < 0.46:                                  # another mode, or no PCOM header
        return [b[:2] + rnd.choice([b"\x65\0", b"\x66\0", b"\0\0", b"\x65\1"]) + b[4:]], False
    if r < 0.52:                                  # a wrong length in the TCP header
        return [b[:4] + struct.pack("<H", rnd.choice([0, 1, len(b) - 7, len(b) - 5, 1024, 1025, 65535])) + b[6:]], rnd.random() < 0.5
    if r < 0.62:                                  # flipped bits
        k = rnd.randrange(6, len(b))
        return [b[:k] + bytes([b[k] ^ 1 << rnd.randrange(8)]) + b[k + 1:]], False
    if r < 0.70:                                  # cut off, then closed
        return [b[:rnd.randrange(len(b) + 1)]], True
    if r < 0.78:                                  # twice
        return [b, b], False
    if r < 0.87:                                  # in pieces
        cuts = [0, *sorted(rnd.randrange(len(b) + 1) for _ in range(4)), len(b)]
        return [b[x:y] for x, y in zip(cuts, cuts[1:])], False
    if r < 0.95:                                  # late
        time.sleep(rnd.choice([0.2, 0.6, 1.5]))
        return [b], False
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
            while len(buf) >= 6 and len(buf) >= 6 + buf[4] + 256 * buf[5] and not close:
                n = 6 + buf[4] + 256 * buf[5]
                one, buf = buf[:n], buf[n:]
                parts, close = mutate(one, rnd, rate)
                for p in parts:
                    client.sendall(p)
                    if len(parts) > 2:
                        time.sleep(0.01)
    except OSError:
        pass
    for s in (client, plc):
        s.close()


def random_reply(rnd, q):
    if rnd.random() > 0.8 or len(q) < 14:
        return rand_bytes(rnd, rnd.choice([1, 5, 6, 60, 9000]))
    exact = rnd.random() < 0.8                    # as much as was asked for
    if q[2] == 102:
        count, code = struct.unpack("<HB", q[30:33])
        n = count * (2 if code & 0x7F in (0x12, 0x13) else 4) if exact else rnd.choice([0, 1, 4, 300])
        return binary_reply(q, b"/_OPLC" + bytes([0xFE, q[12], 1, 0, 0, 0, 77 | 0x80, 0]) + bytes(6), rand_bytes(rnd, n))
    code, body = q[9:12], q[7:11]
    digits = 8 if code[:2] == b"RN" else 4 if code[:2] in (b"RW", b"GF") else 1
    count = int(q[-5:-3], 16) if code[:1] in b"RG" and exact else rnd.choice([0, 0, 1, 3, 200])
    return ascii_reply(q, body + bytes(rnd.choice(b"01" if digits == 1 else b"0123456789ABCDEF") for _ in range(digits * count)))


def garbage(conn, seed):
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
    except (OSError, ValueError):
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
    if sys.argv[1] == "proxy":
        port, target, seconds = int(sys.argv[2]), int(sys.argv[3]), float(sys.argv[4])
        serve(port, seconds, lambda c, n: proxy_conn(c, target, n))
    elif sys.argv[1] == "garbage":
        serve(int(sys.argv[2]), float(sys.argv[3]), garbage)
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
