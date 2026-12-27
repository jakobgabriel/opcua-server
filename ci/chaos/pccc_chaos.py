"""Misbehaving SLC 500 / MicroLogix processors for the chaos run (ci/chaos.sh). Python standard library only.

usage: pccc_chaos.py proxy <port> <target port> <seconds>
       pccc_chaos.py garbage <port> <seconds>

proxy    sits between the connector and the PCCC emulator (server/connectors/pccc/tests/pccc_emulator.py) and
         corrupts what the processor answers (EtherNet/IP encapsulation, the common packet format, CIP and
         PCCC): encapsulation lengths that lie (huge, zero, off by a few), other commands, sessions, sender
         contexts and statuses, item counts, types and lengths that lie, other connection ids and sequence
         counts, CIP general statuses, PCCC STS/EXT STS and foreign TNS, data longer or shorter than asked
         for, truncated, duplicated and split packets, stalls and resets. Each connection corrupts a share
         of the packets of its own (none to 40 %).
garbage  a "processor" on TCP <port>: answers every request with a random encapsulation packet (sometimes
         with the right command, session and context), random bytes, or nothing.
"""

import random
import socket
import struct
import sys
import threading
import time

EXTREME16 = [0, 1, 2, 3, 4, 6, 0xFFFF, 0x8000, 0x1000, 0x1001, 4097]
EXTREME32 = [0, 1, 0xFFFFFFFF, 0x80000000, 0x10000]


def recv_packet(sock, buf):
    """One encapsulation packet from sock (after buf), or None when the peer is gone."""
    while True:
        if len(buf) >= 24:
            n = struct.unpack_from("<H", buf, 2)[0]
            if len(buf) >= 24 + n:
                return buf[:24 + n], buf[24 + n:]
        d = sock.recv(65536)
        if not d:
            return None, b""
        buf += d


def fix_len(b):
    struct.pack_into("<H", b, 2, (len(b) - 24) & 0xFFFF)


def data_item(b):
    """The offset of the last item's length field and of its data (the CIP message), or None."""
    o = 24 + 6
    if len(b) < o + 2:
        return None
    count = struct.unpack_from("<H", b, o)[0]
    o += 2
    last = None
    for _ in range(min(count, 4)):
        if len(b) < o + 4:
            return None
        n = struct.unpack_from("<H", b, o + 2)[0]
        last = (o + 2, o + 4)
        o += 4 + n
    return last


def mutate(packet, rnd, rate):
    """A list of byte strings to send instead of packet, and whether to close afterwards."""
    b = bytearray(packet)
    if rnd.random() >= rate:
        return [bytes(b)], False
    r = rnd.random()
    item = data_item(b)
    if r < 0.08:                                  # the encapsulation length lies
        struct.pack_into("<H", b, 2, rnd.choice(EXTREME16 + [len(b) - 24 + rnd.randint(-4, 4)]) & 0xFFFF)
        return [bytes(b)], True
    if r < 0.14:                                  # another command, session or status
        k = rnd.randrange(3)
        if k == 0:
            struct.pack_into("<H", b, 0, rnd.choice([0x65, 0x66, 0x6F, 0x70, 0x04, 0x63, 0xFFFF]))
        elif k == 1:
            struct.pack_into("<I", b, 4, rnd.choice(EXTREME32))
        else:
            struct.pack_into("<I", b, 8, rnd.choice([1, 2, 3, 0x64, 0x65, 0x69, 0xFFFFFFFF]))
        return [bytes(b)], rnd.random() < 0.3
    if r < 0.22:                                  # a late reply: another sender context, sequence count or TNS
        k = rnd.randrange(3)
        if k == 0:
            b[12] ^= rnd.randint(1, 255)
        elif item and len(b) >= item[1] + 2 and b[0] == 0x70:
            b[item[1]] ^= rnd.randint(1, 255)
        elif item and len(b) >= item[1] + 4 + 15:
            b[-3 if len(b) > item[1] + 18 else -1] ^= rnd.randint(1, 255)
        return [bytes(b), bytes(packet)] if rnd.random() < 0.5 else [bytes(b)], False
    if r < 0.32 and item:                         # item counts, types and lengths that lie
        k = rnd.randrange(3)
        if k == 0:
            struct.pack_into("<H", b, 30, rnd.choice([0, 1, 3, 0xFFFF]))
        elif k == 1:
            struct.pack_into("<H", b, item[0] - 2, rnd.choice([0x00, 0xA1, 0xB1, 0xB2, 0x0C, 0x8000]))
        else:
            struct.pack_into("<H", b, item[0], rnd.choice(EXTREME16) & 0xFFFF)
        return [bytes(b)], False
    if r < 0.42 and item and len(b) >= item[1] + 4:   # a CIP general status, PCCC STS or EXT STS
        c = item[1] + (2 if b[0] == 0x70 else 0)
        k = rnd.randrange(3)
        if k == 0 and len(b) > c + 3:
            b[c + 2] = rnd.choice([1, 4, 5, 8, 0x13, 0x15, 0x1E, 0xFF])
            b[c + 3] = rnd.choice([0, 1, 2, 0xFF])
            del b[c + 4 + 2 * b[c + 3] + rnd.randint(0, 2):]
        elif len(b) > c + 13:
            b[c + 12] = rnd.choice([0x10, 0x20, 0x30, 0x50, 0x60, 0xF0, 0x01, 0x07])
            if b[c + 12] == 0xF0 and rnd.random() < 0.5:
                del b[c + 15:]
        fix_len(b)
        if item:
            struct.pack_into("<H", b, item[0], max(0, len(b) - item[1]) & 0xFFFF)
        return [bytes(b)], False
    if r < 0.52:                                  # data longer or shorter than asked for, lengths consistent
        if rnd.random() < 0.5 and item and len(b) > item[1] + 2:
            del b[rnd.randrange(item[1] + 2, len(b)):]
        else:
            b += bytes(rnd.randint(0, 255) for _ in range(rnd.randint(1, 40)))
        fix_len(b)
        if item:
            struct.pack_into("<H", b, item[0], max(0, len(b) - item[1]) & 0xFFFF)
        return [bytes(b)], False
    if r < 0.62:                                  # truncated, then closed
        return [bytes(b[:rnd.randrange(1, len(b))])], True
    if r < 0.72:                                  # duplicated
        return [bytes(b), bytes(b)], False
    if r < 0.84:                                  # split into small pieces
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
            packet, buf = recv_packet(plc, buf)
            if packet is None:
                break
            parts, close = mutate(packet, rnd, rate)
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
    status = rnd.choice([0, 0, 0, 1, 8, 0x1E])
    head = bytes([service | 0x80 if rnd.random() < 0.8 else rnd.randint(0, 255), 0, status, 0])
    if service == 0x4B and rnd.random() < 0.7:
        rid = bytes([7, 0xFE, 0xFF]) + bytes(rnd.randint(0, 255) for _ in range(4))
        sts = rnd.choice([0, 0, 0x10, 0xF0])
        pccc = bytes([0x4F, sts, rnd.randint(0, 255), rnd.randint(0, 255)]) + (b"\x06" if sts == 0xF0 else b"")
        return head + rid + pccc + bytes(rnd.randint(0, 255) for _ in range(rnd.choice([0, 1, 2, 4, 84, 236, 300])))
    return head + bytes(rnd.randint(0, 255) for _ in range(rnd.choice([0, 2, 26, 30, 60])))


def random_response(rnd, request):
    cmd, session, ctx = 0x6F, rnd.randint(0, 0xFFFFFFFF), bytes(8)
    service = 0x4B
    if len(request) >= 24:
        cmd, _, session = struct.unpack_from("<HHI", request, 0)
        ctx = request[12:20]
        if len(request) > 40:
            service = request[40] if cmd == 0x6F else request[46] if len(request) > 46 else 0x4B
    if rnd.random() < 0.2:
        session = rnd.choice(EXTREME32)
    if cmd == 0x65:
        body = b"\x01\x00\x00\x00"
    else:
        msg = random_cip(rnd, service)
        if cmd == 0x70:
            body = struct.pack("<IHHHHIHHH", 0, 0, 2, 0xA1, 4, rnd.randint(0, 0xFFFFFFFF), 0xB1, len(msg) + 2,
                               rnd.randint(0, 0xFFFF)) + msg
        else:
            body = struct.pack("<IHHHHHH", 0, 0, 2, 0, 0, 0xB2, len(msg)) + msg
    status = rnd.choice([0, 0, 0, 0, 1, 0x64, 0x65])
    n = len(body) if rnd.random() < 0.85 else rnd.choice(EXTREME16)
    return struct.pack("<HHII8sI", cmd, n & 0xFFFF, session, status, ctx, 0) + body


def garbage_tcp(conn, seed):
    rnd = random.Random(seed)
    conn.settimeout(2)
    try:
        while True:
            d = conn.recv(4096)
            if not d:
                return
            k = rnd.random()
            if k < 0.65:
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
    mode = sys.argv[1] if len(sys.argv) > 1 else ""
    if mode == "proxy":
        port, target, seconds = int(sys.argv[2]), int(sys.argv[3]), float(sys.argv[4])
        serve(port, seconds, lambda c, n: proxy_conn(c, target, n))
    elif mode == "garbage":
        port, seconds = int(sys.argv[2]), float(sys.argv[3])
        serve(port, seconds, garbage_tcp)
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
