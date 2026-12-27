"""Misbehaving BACnet devices for the chaos run (ci/chaos.sh). Python standard library only.

usage: bacnet_chaos.py proxy <port> <target port> <seconds>
       bacnet_chaos.py garbage <port> <seconds>

proxy    sits between the connector and the BACnet emulator (server/connectors/bacnet/tests/bacnet_emulator.py)
         on UDP and corrupts what the device answers: BVLC lengths and functions that lie, NPDU
         control bits and router addresses (SNET/SADR, DNET) that run past the end, network layer
         messages, foreign invoke IDs (late answers) and services, segmented ACKs, Error, Reject and
         Abort in place of an answer, tag lengths that claim up to 4 GiB, truncated, duplicated,
         delayed and dropped datagrams, and unsolicited I-Am and garbage datagrams. Each client
         address corrupts a share of the answers of its own (none to 40 %).
garbage  a "device" on UDP <port>: answers every request with a random APDU (sometimes with the
         right invoke ID and service), random bytes, or nothing.
"""

import random
import socket
import struct
import sys
import threading
import time

LENGTHS = [0, 1, 2, 3, 4, 5, 6, 0xFFFF, 0x8000, 1476, 1500]


def frame(apdu, npdu=b"\x01\x00", func=0x0A, length=None):
    body = npdu + apdu
    n = 4 + len(body) if length is None else length
    return bytes([0x81, func]) + struct.pack(">H", n & 0xFFFF) + body


def split(d):
    """(npdu, apdu) of a plain BACnet/IP datagram, or None"""
    if len(d) < 6 or d[0] != 0x81 or d[4] != 1:
        return None
    ctl, pos = d[5], 6
    if ctl & 0x20:
        pos += 3 + (d[pos + 2] if pos + 2 < len(d) else 0)
    if ctl & 0x08:
        pos += 3 + (d[pos + 2] if pos + 2 < len(d) else 0)
    if ctl & 0x20:
        pos += 1
    return (d[4:pos], d[pos:]) if pos < len(d) else None


def huge_tag(apdu, rnd):
    """an application or context tag whose length claims far more than is there"""
    b = bytearray(apdu)
    if len(b) < 5:
        return bytes(b)
    i = rnd.randrange(3, len(b))
    ext = rnd.choice([b"\xfe\xff\xff", b"\xff\xff\xff\xff\xff", b"\xfd", b"\xfe\x00\x05"])
    b[i:i + 1] = bytes([(b[i] & 0xF8) | 5]) + ext
    return bytes(b)


def mutate(d, rnd, rate):
    """the datagrams to send instead of d"""
    if rnd.random() >= rate:
        return [d]
    parts = split(d)
    npdu, apdu = parts if parts else (b"\x01\x00", d[6:])
    r = rnd.random()
    if r < 0.08:                                   # the BVLC length lies
        return [frame(apdu, npdu, length=rnd.choice(LENGTHS + [len(d) + rnd.randint(-3, 3)]))]
    if r < 0.14:                                   # another BVLC function
        f = rnd.choice([0x00, 0x04, 0x0B, 0x05, 0xFF])
        return [frame(apdu, npdu, func=f)]
    if r < 0.22:                                   # NPDU control bits and router addresses
        ctl = rnd.choice([0x08, 0x20, 0x28, 0x80, 0x88, 0xFF])
        extra = bytes([0, 5, rnd.choice([0, 1, 6, 8, 255])]) + bytes(rnd.randint(0, 255) for _ in range(rnd.randint(0, 6)))
        return [frame(apdu, bytes([1, ctl]) + extra)]
    if r < 0.32 and len(apdu) >= 3:                # a foreign invoke ID: a late answer, maybe then the right one
        b = bytearray(apdu)
        b[1] ^= rnd.randint(1, 255)
        out = [frame(bytes(b), npdu)]
        return out + [d] if rnd.random() < 0.5 else out
    if r < 0.40 and len(apdu) >= 3:                # another service, or a segmented ACK
        b = bytearray(apdu)
        if rnd.random() < 0.5:
            b[2] = rnd.choice([0, 12, 14, 15, 255])
        else:
            b = bytearray([0x38 | (b[0] & 0x07), b[1], 0, 1]) + b[2:]
        return [frame(bytes(b), npdu)]
    if r < 0.50 and len(apdu) >= 3:                # Error, Reject or Abort in place of the answer
        inv, svc = apdu[1], apdu[2] if len(apdu) > 2 else 12
        k = rnd.choice(["error", "error_bad", "reject", "abort"])
        if k == "error":
            a = bytes([0x50, inv, svc, 0x91, rnd.randint(0, 9), 0x91, rnd.choice([31, 32, 40, 255])])
        elif k == "error_bad":
            a = bytes([0x50, inv, svc]) + bytes(rnd.randint(0, 255) for _ in range(rnd.randint(0, 5)))
        elif k == "reject":
            a = bytes([0x60, inv, rnd.choice([0, 4, 9, 255])])
        else:
            a = bytes([0x71, inv, rnd.choice([1, 4, 11, 255])])
        return [frame(a, npdu)]
    if r < 0.60:                                   # tag lengths that claim too much
        return [frame(huge_tag(apdu, rnd), npdu)]
    if r < 0.70:                                   # truncated (the BVLC length then lies too)
        cut = rnd.randrange(1, len(d)) if len(d) > 1 else 1
        return [d[:cut]]
    if r < 0.76:                                   # duplicated
        return [d, d]
    if r < 0.82:                                   # delayed past the connector's timeout
        time.sleep(rnd.choice([0.1, 0.4, 1.0]))
        return [d]
    if r < 0.88:                                   # an unsolicited I-Am first
        iam = b"\x10\x00\xc4\x02\x00\x04\xd2\x22\x05\xc4\x91\x03\x22\x03\xe7"
        return [frame(iam), d]
    if r < 0.94:                                   # garbage first
        return [bytes(rnd.randint(0, 255) for _ in range(rnd.randint(1, 80))), d]
    return []                                      # dropped


def proxy(port, target, seconds):
    deadline = time.time() + seconds
    srv = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    srv.bind(("127.0.0.1", port))
    srv.settimeout(0.5)
    ups, lock = {}, threading.Lock()

    def pump(peer, up, rnd, rate):
        up.settimeout(0.5)
        while time.time() < deadline:
            try:
                d = up.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                return
            for out in mutate(d, rnd, rate):
                try:
                    srv.sendto(out, peer)
                except OSError:
                    pass

    while time.time() < deadline:
        try:
            d, peer = srv.recvfrom(4096)
        except socket.timeout:
            continue
        with lock:
            up = ups.get(peer)
            if up is None:
                up = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                up.connect(("127.0.0.1", target))
                rnd = random.Random(hash(peer) ^ int(time.time()))
                ups[peer] = up
                threading.Thread(target=pump, args=(peer, up, rnd, rnd.choice([0.0, 0.05, 0.15, 0.4])),
                                 daemon=True).start()
        try:
            up.send(d)
        except OSError:
            pass


def tag_soup(rnd):
    out = b""
    for _ in range(rnd.randint(0, 12)):
        k = rnd.random()
        if k < 0.3:
            out += bytes([rnd.choice([0x0E, 0x1E, 0x3E, 0x4E, 0x5E, 0x0F, 0x1F, 0x3F, 0x4F, 0x5F])])
        elif k < 0.6:
            n = rnd.choice([0, 1, 2, 4, 5])
            out += bytes([rnd.randint(0, 15) << 4 | rnd.choice([0, 8]) | n]) + bytes(rnd.randint(0, 255) for _ in range(n))
        elif k < 0.8:
            out += bytes([rnd.randint(0, 15) << 4 | 5, rnd.choice([0, 3, 200, 253, 254, 255])])
        else:
            out += bytes(rnd.randint(0, 255) for _ in range(rnd.randint(1, 8)))
    return out


def random_answer(rnd, request):
    parts = split(request)
    apdu = parts[1] if parts else b""
    inv = apdu[2] if len(apdu) > 2 and rnd.random() < 0.7 else rnd.randint(0, 255)
    svc = apdu[3] if len(apdu) > 3 and rnd.random() < 0.7 else rnd.choice([0, 12, 14, 15])
    k = rnd.random()
    if k < 0.5:
        a = bytes([0x30, inv, svc]) + tag_soup(rnd)
    elif k < 0.6:
        a = bytes([0x20, inv, svc])
    elif k < 0.7:
        a = bytes([0x50, inv, svc]) + tag_soup(rnd)
    elif k < 0.8:
        a = bytes([rnd.choice([0x60, 0x70, 0x71]), inv, rnd.randint(0, 255)])
    elif k < 0.9:
        a = b"\x10\x00" + tag_soup(rnd)
    else:
        a = bytes(rnd.randint(0, 255) for _ in range(rnd.randint(0, 3)))
    npdu = b"\x01\x00" if rnd.random() < 0.8 else bytes([1, rnd.randint(0, 255)]) + tag_soup(rnd)[:6]
    return frame(a, npdu, length=None if rnd.random() < 0.85 else rnd.choice(LENGTHS))


def garbage(port, seconds):
    deadline = time.time() + seconds
    rnd = random.Random(port)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1", port))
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
            if k < 0.7:
                for _ in range(rnd.choice([1, 1, 1, 2, 3])):
                    sock.sendto(random_answer(rnd, d), peer)
            elif k < 0.85:
                sock.sendto(bytes(rnd.randint(0, 255) for _ in range(rnd.randint(1, 200))), peer)
            # else: no answer
        except OSError:
            pass


def main():
    a = sys.argv[1:]
    if len(a) >= 4 and a[0] == "proxy":
        proxy(int(a[1]), int(a[2]), float(a[3]))
    elif len(a) >= 3 and a[0] == "garbage":
        garbage(int(a[1]), float(a[2]))
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
