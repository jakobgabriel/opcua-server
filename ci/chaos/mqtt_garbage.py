#!/usr/bin/env python3
"""Publishes malformed payloads (raw MQTT 3.1.1, QoS 0) to the topics the gateway's connectors subscribe to.

An optional third argument names a file with an old, correctly signed edge config message: it is replayed to the
edge's config topic now and then, next to unsigned, forged and broken configs."""
import os, random, socket, struct, sys, time

PORT = int(sys.argv[1]); END = time.time() + float(sys.argv[2])
REPLAY = b""
if len(sys.argv) > 3:
    try:
        REPLAY = open(sys.argv[3], "rb").read()
    except OSError:
        pass
rnd = random.Random(7)

def rl(n):
    out = b""
    while True:
        b = n & 0x7F; n >>= 7
        out += bytes([b | 0x80 if n else b])
        if not n: return out

def s(x): return struct.pack(">H", len(x)) + x

def connect():
    c = socket.create_connection(("127.0.0.1", PORT), timeout=2)
    body = s(b"MQTT") + b"\x04\x02\x00\x3c" + s(b"garbage%d" % rnd.randrange(1 << 30))
    c.sendall(b"\x10" + rl(len(body)) + body); c.recv(4)
    return c

def pub(c, topic, payload, retain=False):
    body = s(topic.encode()) + payload
    c.sendall(bytes([0x30 | (1 if retain else 0)]) + rl(len(body)) + body)

def forged_sig():
    """The signature metric of a write command (gw_cmd_auth.h), in form, but not by the registry's key."""
    now = int(time.time() * 1000) + rnd.choice([0, 0, 0, -10**6, 10**6])
    text = b"v1:%013d:%s:%s==" % (now, os.urandom(16).hex().encode(), bytes(rnd.choices(b"ABCDwxyz0189+/", k=86)))
    if rnd.random() < 0.2: text = bytes(rnd.choices(range(256), k=len(text)))
    return b"\x12\x99\x01\x0a\x08$cmd_sig\x20\x0c\x7a\x8a\x01" + text

def sp_payload():
    # protobuf-ish: mostly valid field tags with random/oversized lengths and values
    out = b""
    for _ in range(rnd.randint(0, 12)):
        f = rnd.choice([1, 2, 3, 4, 5, 15])
        wt = rnd.choice([0, 1, 2, 5])
        out += bytes([(f << 3) | wt])
        if wt == 0: out += rl(rnd.choice([0, 1, 2**31, 2**63, rnd.randrange(1 << 40)]))
        elif wt == 1: out += os.urandom(8)
        elif wt == 5: out += os.urandom(4)
        else:
            inner = os.urandom(rnd.randint(0, 60)) if rnd.random() < 0.5 else sp_payload()
            out += rl(len(inner) + rnd.choice([0, 0, 0, 5, -1 if inner else 0])) + inner
    return out

TOPICS = [lambda: f"spBv1.0/G1/{rnd.choice(['NBIRTH','DBIRTH','NDATA','DDATA','NDEATH','DDEATH','NCMD','DCMD'])}/N{rnd.randrange(3)}" + rnd.choice(["", "/D1", "/D2"]),
          lambda: f"spBv1.0/GE/{rnd.choice(['NCMD','DCMD'])}/E1" + rnd.choice(["", "/Line1"]),
          lambda: "spBv1.0/G1/" + rnd.choice(["NCMD/chaos-edge", "DCMD/chaos-edge/PLC", "DCMD/chaos-edge/PLC"]),
          lambda: "spBv1.0/STATE/" + rnd.choice(["H1", "x", ""]),
          lambda: "factory/line2/" + "/".join(rnd.choice(["a", "b", "", "+", "x" * 300]) for _ in range(rnd.randint(1, 6))),
          lambda: "factory/cmd/line2/reset/ack",
          lambda: "uns/$edge/" + rnd.choice(["chaos-edge", "chaos-edge", "other", "+", ""]) + "/" + rnd.choice(["config", "status"])]
SIG = "ed25519:" + "A" * 86 + "=="
CONFIGS = [b'{"config":"{\\"edge_id\\":\\"chaos-edge\\",\\"version\\":999999}","signature":"' + SIG.encode() + b'"}',
           b'{"config":"{}"}', b'{"config":5,"signature":[]}', b'{"signature":"ed25519:"}',
           b'{"config":"' + b"[" * 5000 + b'","signature":"' + SIG.encode() + b'"}',
           b'{"state":"running","applied":1e308,"errors":[1,{}]}', b'{"state":"' + b"x" * 70000 + b'"}']
JSONS = [b'{"value":1e400}', b'{"value":"x","quality":"nope"}', b'{"value":1,"timestamp":-99999999999999999999}',
         b'[[[[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]]]]', b'', b'\x00\x01', b'{"value":{"a":[1,{"b":null}]}}', b'null',
         b'{"ok":"maybe","error":5}', b'"' + b"\\u0000" * 100 + b'"', b'{"value":' + b"9" * 400 + b"}"]
sent = 0
while time.time() < END:
    try:
        c = connect()
        for _ in range(200):
            t = rnd.choice(TOPICS)()
            if t.startswith("uns/"):
                p = REPLAY if REPLAY and rnd.random() < 0.2 else rnd.choice(CONFIGS + JSONS)
            else:
                p = sp_payload() if t.startswith("spBv1.0") and rnd.random() < 0.8 else rnd.choice(JSONS + [os.urandom(rnd.randint(0, 500))])
            if "CMD/" in t and rnd.random() < 0.5: p += forged_sig()
            pub(c, t, p, retain=rnd.random() < 0.05); sent += 1
        c.close()
    except OSError:
        time.sleep(0.5)
    time.sleep(0.05)
print("published", sent)
