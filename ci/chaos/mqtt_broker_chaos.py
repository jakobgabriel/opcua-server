"""Misbehaving MQTT brokers for the chaos run (ci/chaos.sh), against the server's own MQTT client.
Python standard library only.

usage: mqtt_broker_chaos.py proxy <port> <broker port> <seconds>
       mqtt_broker_chaos.py garbage <port> <seconds>

proxy    sits between the client and Mosquitto and corrupts what the broker sends, packet by packet:
         remaining lengths that lie (huge, 5 bytes, too small), other packet types and flags, QoS 3,
         topics with wildcards, NUL or invalid UTF-8, bad property lists, flipped bytes, duplicated,
         truncated and split packets, stalls and resets. Each connection corrupts a share of the
         packets of its own (none to 30 %). What the client sends passes unchanged.
garbage  a "broker" on <port>: answers CONNECT with a CONNACK (accepted, refused, malformed or
         none), then sends a stream of random, mutated and valid-looking packets (PUBLISH at every
         QoS, PUBREL and acknowledgements for unknown ids, DISCONNECT), sometimes one byte at a time.
"""

import random
import socket
import sys
import threading
import time


def varint(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        out.append(b | (0x80 if n else 0))
        if not n:
            return bytes(out)


def read_packet(sock, buf):
    """One MQTT packet (header, varint, body) from sock after buf, or None when the peer is gone."""
    while True:
        if len(buf) >= 2:
            n, mult, i = 0, 1, 1
            while i < len(buf) and i <= 4:
                n += (buf[i] & 0x7F) * mult
                mult *= 128
                if not buf[i] & 0x80:
                    break
                i += 1
            if i < len(buf) and not buf[i] & 0x80 and len(buf) >= i + 1 + n:
                pkt = bytes(buf[: i + 1 + n])
                del buf[: i + 1 + n]
                return pkt
            if i > 4:
                pkt = bytes(buf)
                buf.clear()
                return pkt
        data = sock.recv(65536)
        if not data:
            return None
        buf += data


def random_packet(rnd):
    kind = rnd.randrange(12)
    topic = rnd.choice([b"a/b", b"factory/line2/x", b"", b"a/+", b"a\x00b", b"\xff\xfe", b"x" * 300])
    pid = rnd.choice([0, 1, 2, 9, 0xFFFF, rnd.randrange(1, 65536)])
    props = rnd.choice([b"\x00", b"\x03\x23\x00\x01", b"\x05\x26\x00\x01k", b"\x7f", b"\x02\x7f\x00", b""])
    if kind <= 3:  # PUBLISH, any QoS (3 is invalid), sometimes DUP or retain
        qos = rnd.choice([0, 1, 2, 3])
        flags = qos << 1 | rnd.choice([0, 1]) | rnd.choice([0, 0, 8])
        body = len(topic).to_bytes(2, "big") + topic + (pid.to_bytes(2, "big") if qos else b"")
        body += props if rnd.random() < 0.5 else b""
        body += rnd.randbytes(rnd.choice([0, 1, 10, 1000]))
        return bytes([0x30 | flags]) + varint(len(body)) + body
    if kind <= 6:  # acknowledgements and PUBREL for ids the client may not know
        t = rnd.choice([0x40, 0x50, 0x62, 0x70, 0x90, 0xB0])
        body = pid.to_bytes(2, "big") + rnd.choice([b"", b"\x00", b"\x80", b"\x10\x00", props])
        return bytes([t]) + varint(len(body)) + body
    if kind == 7:
        return rnd.choice([b"\xd0\x00", b"\xd0\x01\x00", b"\xe0\x00", b"\xe0\x02\x8e\x00", b"\x20\x02\x00\x00"])
    if kind == 8:  # a remaining length that lies
        return bytes([rnd.choice([0x30, 0x40, 0x90])]) + rnd.choice(
            [b"\xff\xff\xff\x7f", b"\xff\xff\xff\xff\x01", b"\x80\x80\x80\x80", b"\x7f"]
        )
    if kind == 9:  # packets a broker may not send
        return bytes([rnd.choice([0x10, 0x80, 0xA2, 0xC0, 0xF0, 0x00])]) + b"\x00"
    return rnd.randbytes(rnd.randrange(1, 64))


def mutate(pkt, rnd):
    choice = rnd.randrange(8)
    if choice == 0 and len(pkt) > 1:
        b = bytearray(pkt)
        b[rnd.randrange(len(b))] ^= 1 << rnd.randrange(8)
        return bytes(b)
    if choice == 1:
        return pkt[: rnd.randrange(len(pkt))]
    if choice == 2:
        return pkt + pkt
    if choice == 3:  # another type or flags in the first byte
        return bytes([rnd.randrange(256)]) + pkt[1:]
    if choice == 4:  # a remaining length that lies
        return pkt[:1] + rnd.choice([b"\xff\xff\xff\x7f", b"\x00", b"\x01", b"\xff\xff\xff\xff\x01"]) + pkt[2:]
    return random_packet(rnd)


def send(sock, data, rnd):
    if rnd.random() < 0.1:  # split, a byte at a time now and then
        for i in range(len(data)):
            sock.sendall(data[i : i + 1])
            if rnd.random() < 0.05:
                time.sleep(0.01)
    else:
        sock.sendall(data)


def proxy_conn(client, port, rnd, end):
    share = rnd.choice([0, 0.02, 0.1, 0.3])
    try:
        broker = socket.create_connection(("127.0.0.1", port), timeout=5)
    except OSError:
        client.close()
        return
    broker.settimeout(None)

    def upstream():
        try:
            while True:
                data = client.recv(65536)
                if not data:
                    break
                broker.sendall(data)
        except OSError:
            pass
        for s in (client, broker):
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    threading.Thread(target=upstream, daemon=True).start()
    buf = bytearray()
    try:
        while time.time() < end:
            pkt = read_packet(broker, buf)
            if pkt is None:
                break
            if rnd.random() < share:
                r = rnd.random()
                if r < 0.05:
                    break  # reset
                if r < 0.1:
                    time.sleep(rnd.uniform(0.5, 3))  # stall
                pkt = mutate(pkt, rnd)
            send(client, pkt, rnd)
    except OSError:
        pass
    for s in (client, broker):
        try:
            s.close()
        except OSError:
            pass


def garbage_conn(sock, rnd, end):
    buf = bytearray()
    try:
        sock.settimeout(5)
        if read_packet(sock, buf) is None:
            return
        connack = rnd.choice(
            [b"\x20\x02\x00\x00", b"\x20\x03\x00\x00\x00", b"\x20\x02\x00\x05", b"\x20\x02\x00\x87",
             b"\x20\x02\x02\x00", b"\x20\x09\x00\x00\x06\x21\x00\x01\x24\x00", b"", rnd.randbytes(4)]
        )
        if connack:
            send(sock, connack, rnd)
        sock.settimeout(0.05)
        for _ in range(rnd.randrange(1, 200)):
            if time.time() > end:
                break
            send(sock, random_packet(rnd), rnd)
            try:
                if not sock.recv(65536):
                    break
            except socket.timeout:
                pass
            if rnd.random() < 0.02:
                time.sleep(rnd.uniform(0.5, 2))
    except OSError:
        pass
    finally:
        sock.close()


def main():
    mode = sys.argv[1]
    port = int(sys.argv[2])
    seconds = float(sys.argv[-1])
    end = time.time() + seconds
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(64)
    srv.settimeout(1)
    seed = random.randrange(1 << 30)
    print(f"mqtt_broker_chaos {mode} on {port}, seed {seed}", flush=True)
    rnd = random.Random(seed)
    while time.time() < end:
        try:
            c, _ = srv.accept()
        except socket.timeout:
            continue
        r = random.Random(rnd.randrange(1 << 30))
        if mode == "proxy":
            t = threading.Thread(target=proxy_conn, args=(c, int(sys.argv[3]), r, end), daemon=True)
        else:
            t = threading.Thread(target=garbage_conn, args=(c, r, end), daemon=True)
        t.start()


if __name__ == "__main__":
    main()
